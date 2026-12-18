// AgentAloud.  See CLAUDE.md for the shape of the thing; this file only
// starts it.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "app_name.h"
#include "arguments.h"
#include "i18n/i18n.h"
#include "model/utf.h"
#include "settings.h"
#include "update.h"
#include "updater.h"
#include "version.h"
// Generated from git describe into build/ -- see the Makefile.
#include "app_version.h"
#include "proto/claude/claude_backend.h"
#include "proto/codex/codex_backend.h"
#include "ui/main_window.h"
#include "ui/new_session_dialog.h"
#include "ui/resource.h"
#include "ui/session_pane.h"
#include "ui/signals.h"
#include "win/console.h"
#include "win/dialog.h"
#include "win/paths.h"

namespace {

// The CLIs there is an adapter for, in the order --help names them.  This
// file is the one place that knows them: everything else holds an
// agent::Backend and asks it what it can do (claude-gui-lkk.44).
const std::vector<std::string> kBackends = {"claude", "codex"};

// From the git tag, so no copy of it can go stale (Makefile).  ASCII.
const wchar_t kVersion[] = L"" APP_VERSION;

// Without `program` for its capabilities only; whatever starts the CLI or
// reads its conversations gets the one the settings say (ProgramFor).
std::unique_ptr<agent::Backend> MakeBackend(const std::string& name,
                                            agent::Program program = {}) {
  if (name == "claude") {
    return std::make_unique<proto::ClaudeBackend>(std::move(program));
  }
  if (name == "codex") {
    return std::make_unique<proto::codex::CodexBackend>(std::move(program));
  }
  return nullptr;
}

using ProgramSource = std::function<agent::Program(const std::string& backend)>;

// "." is a perfectly good thing to type and a useless thing to read back: the
// title bar answers "which checkout is this", and the status bar wants the
// folder's name, and neither can be had from a relative path.  Expanded here
// rather than in the window, because the working directory of THIS process is
// what the dot means, and by the time the pane sees the string that context is
// gone.  A path that cannot be expanded is passed through untouched -- the CLI
// will complain about it better than a second check here would.
std::wstring Expand(const std::wstring& path) {
  if (path.empty()) return path;
  const DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
  if (needed == 0) return path;
  std::wstring full(needed, L'\0');
  const DWORD written =
      GetFullPathNameW(path.c_str(), needed, full.data(), nullptr);
  if (written == 0 || written >= needed) return path;
  full.resize(written);
  return full;
}

// A `config` folder beside the .exe when there is one, %APPDATA%\AgentAloud
// otherwise.  A folder and not a file, because portable mode has to be a
// deliberate act: an unpacked archive can leave a stray file behind, and a
// mode that switches itself on unnoticed is exactly the silent state this
// project keeps getting caught by.  Never created here, for the same reason --
// and nothing writes into it yet, so there is nothing to create it for.
// Empty when the shell will not say where roaming data goes.
std::wstring SettingsFile() {
  const std::wstring portable = win::ExecutableDirectory() + L"\\config";
  const DWORD attributes = GetFileAttributesW(portable.c_str());
  if (attributes != INVALID_FILE_ATTRIBUTES &&
      (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
    return portable + L"\\settings.txt";
  }
  const std::wstring roaming = win::RoamingAppData();
  if (roaming.empty()) return {};
  return roaming + L"\\" APP_NAME L"\\settings.txt";
}

// A file that is not there is no settings at all, which is how every first
// run starts: empty.
std::string ReadSettingsBytes(const std::wstring& file) {
  std::string bytes;
  if (file.empty() || !win::ReadFileBytes(file, &bytes)) return {};
  return bytes;
}

// The language, chosen before any text is made -- and text is made early: the
// complaints about the command line and about the settings file are both
// built while they are read.  So the one key is taken out of the bytes ahead
// of everything, and it is taken even from a file that is wrong elsewhere:
// the complaint about that file is the first thing the reader hears, and it
// should be in the reader's language.  A language the file gets wrong falls
// back to Windows' and is complained about there.
//
// Without the key, the language of Windows when there is a catalog for it --
// the locale name up to its dash, "sk-SK" is "sk" -- and English otherwise
// (claude-gui-lkk.52).
i18n::Lang ChooseLanguage(const std::string& settingsBytes) {
  i18n::Lang lang;
  if (i18n::ParseLanguage(
          app::Settings::Parse(settingsBytes).Get(app::kLanguageKey), &lang)) {
    return lang;
  }
  wchar_t locale[LOCALE_NAME_MAX_LENGTH] = {};
  if (LCIDToLocaleName(MAKELCID(GetUserDefaultUILanguage(), SORT_DEFAULT),
                       locale, LOCALE_NAME_MAX_LENGTH, 0) > 0) {
    std::wstring_view name = locale;
    name = name.substr(0, name.find(L'-'));
    if (i18n::ParseLanguage(model::Utf8FromUtf16(name), &lang)) return lang;
  }
  return i18n::Lang::kEnglish;
}

// Checked against every backend, not only the one that will run.
app::Settings ReadSettings(const std::string& bytes) {
  app::Settings settings = app::Settings::Parse(bytes);
  std::map<std::string, agent::Capabilities> backends;
  for (const std::string& name : kBackends) {
    backends[name] = MakeBackend(name)->capabilities();
  }
  settings.Check(backends, win::FolderKey);
  return settings;
}

// A failed save is not said: the check runs before anything else on every
// start, and a complaint about a file at that moment would be about something
// the reader did not do.  What it costs is a check again tomorrow -- or a
// skipped version offered once more.
void SaveSettings(const std::wstring& file, const app::Settings& settings) {
  std::wstring error;
  if (!file.empty()) win::WriteFileBytes(file, settings.Serialize(), &error);
}

// "v2026.10.2" is a tag; the reader and the settings say a version.
std::wstring Bare(const std::wstring& tag) {
  return tag.starts_with(L'v') ? tag.substr(1) : tag;
}

// The dialog with Aktualizovať, Neskôr and Preskočiť, and what each answer
// does.  True means the new version has been started and this process should
// leave -- which only `restart` can lead to.
bool OfferUpdate(HWND owner, app::Settings& settings, const std::wstring& file,
                 const std::wstring& tag, bool restart) {
  switch (updater::AskToUpdate(owner, tag, restart)) {
    case updater::Choice::kSkip:
      settings.Set(app::kSkippedVersionKey, model::Utf8FromUtf16(Bare(tag)));
      SaveSettings(file, settings);
      return false;
    case updater::Choice::kLater:
      return false;
    case updater::Choice::kUpdate:
      // A failure has been said by the updater; the start then goes on with
      // the version there is.
      switch (updater::DownloadAndInstall(owner, tag, restart)) {
        case updater::Installed::kRestarted:
          return true;
        case updater::Installed::kInstalled:
          // Said here and not by the updater: with `restart` it has said
          // already why the new version did not start.
          if (!restart) {
            MessageBoxW(owner,
                        i18n::Format(i18n::Str::kInstalledNextStart,
                                     {Bare(tag), L"" APP_NAME})
                            .c_str(),
                        L"" APP_NAME, MB_OK | MB_ICONINFORMATION);
          }
          return false;
        case updater::Installed::kCancelled:
        case updater::Installed::kFailed:
          return false;
      }
      return false;
  }
  return false;
}

// The automatic update check (claude-gui-lkk.53).  Before the folder picker
// and before the session, so taking an update is only swapping files and
// starting again: no CLI runs yet, and the reader is not asked for a folder
// twice.  True means the new version has been started and this process
// should leave.
//
// The answer is remembered only when there was one.  A network that is down
// or slow tries again at the next start rather than tomorrow -- the cap of
// three seconds is what keeps that cheap.
bool UpdateBeforeStart(app::Settings& settings, const std::wstring& file) {
  if (!settings.CheckUpdates()) return false;
  const std::wstring today = updater::Today();
  const std::wstring last =
      model::Utf16FromUtf8(settings.Get(app::kLastUpdateCheckKey));
  if (!update::CheckDue(last, today)) return false;

  const updater::Latest latest = updater::FetchLatestWithin(3000);
  if (latest.kind == updater::Latest::Kind::kFailed) return false;
  settings.Set(app::kLastUpdateCheckKey, model::Utf8FromUtf16(today));
  SaveSettings(file, settings);

  if (latest.kind != updater::Latest::Kind::kFound) return false;
  const std::wstring skipped =
      model::Utf16FromUtf8(settings.Get(app::kSkippedVersionKey));
  if (!update::ShouldOffer(version::Parse(version::Current()), latest.tag,
                           skipped)) {
    return false;
  }
  return OfferUpdate(nullptr, settings, file, latest.tag, true);
}

// The check the reader asked for: --check-updates, and the Help menu.  It
// answers every time -- an asked question met with silence sounds like a key
// that did nothing (invariant 6) -- and it neither reads nor writes the day of
// the last check: that day is the automatic check's, and asking is exactly how
// one gets past it.  With `restart` it behaves like the startup check; without
// it the new version waits for the next start, because sessions are running.
bool CheckForUpdatesAsked(HWND owner, app::Settings& settings,
                          const std::wstring& file, bool restart) {
  const updater::Latest latest = updater::FetchLatestAsked(owner);
  std::wstring said;
  UINT icon = MB_ICONINFORMATION;
  switch (latest.kind) {
    case updater::Latest::Kind::kCancelled:
      return false;
    case updater::Latest::Kind::kFailed:
      said = i18n::Format(i18n::Str::kCheckFailed, {latest.error});
      icon = MB_ICONWARNING;
      break;
    case updater::Latest::Kind::kNoRelease:
      said = i18n::Text(i18n::Str::kNoReleaseYet);
      break;
    case updater::Latest::Kind::kFound:
      switch (update::AnswerAsked(version::Parse(version::Current()),
                                  latest.tag)) {
        case update::AskedAnswer::kOffer:
          return OfferUpdate(owner, settings, file, latest.tag, restart);
        case update::AskedAnswer::kNewest:
          said = i18n::Format(i18n::Str::kNewestVersion,
                              {std::wstring(version::Current())});
          break;
        case update::AskedAnswer::kDevelopment:
          said = i18n::Format(i18n::Str::kDevelopmentBuild,
                              {std::wstring(version::Current()),
                               Bare(latest.tag)});
          break;
        case update::AskedAnswer::kUnreadable:
          said = i18n::Text(i18n::Str::kNoReleaseYet);
          break;
      }
      break;
  }
  MessageBoxW(owner, said.c_str(), L"" APP_NAME, MB_OK | icon);
  return false;
}

// The dialog Nová session, at startup when the line names no folder and from
// the menu afterwards.  Fills in the backend, the model and the folder; false
// when it was cancelled, which is an answer.
//
// The file is read again for the backend chosen, and then the model
// overwritten with the field: an emptied field means the CLI's default, and
// ApplySettings would fill it back in.
//
// A conversation chosen in the list is carried on by id, like --resume.
// One that `open` already has is not started at all: *switchTo is its index
// there then, and the arguments are left alone.
bool AskNewSession(HWND owner, const app::Arguments& typed,
                   const app::Settings& settings, const ProgramSource& programFor,
                   const std::vector<ui::OpenConversation>& open,
                   bool focusConversations, app::Arguments* arguments,
                   int* switchTo) {
  ui::NewSession choice;
  choice.backend = arguments->backend;
  choice.backendTyped = !typed.backend.empty();
  choice.project = arguments->project;
  choice.open = open;
  choice.focusConversations = focusConversations;
  for (const std::string& name : kBackends) {
    ui::NewSessionBackend entry;
    entry.name = name;
    const agent::Capabilities capabilities = MakeBackend(name)->capabilities();
    entry.agentName = model::Utf16FromUtf8(capabilities.agentName);
    entry.models = capabilities.models;
    // The folder's section may say another model (claude-gui-lkk.56), and the
    // folder changes while the dialog is open.  Called on its thread, while
    // `settings` is still here.
    entry.modelFor = [&typed, &settings, name](const std::wstring& project) {
      if (!typed.model.empty()) return typed.model;
      return model::Utf16FromUtf8(
          settings.ForProject(Expand(project), win::FolderKey)
              .Get(name + "." + app::kModelKey));
    };
    // A backend of its own for every asking: the dialog asks from a thread
    // of its own, and may ask again before the last answer came.
    // With its program, because where the conversations are is its
    // environment's to say (CODEX_HOME, CLAUDE_CONFIG_DIR).
    if (capabilities.resume) {
      entry.list = [name, program = programFor(name)](
                       const std::wstring& projectDir,
                       std::vector<agent::Conversation>* out) {
        return MakeBackend(name, program)->ListConversations(projectDir, out);
      };
    }
    entry.listModels = [name, program = programFor(name)](
                           std::vector<agent::ModelChoice>* out) {
      return MakeBackend(name, program)->ListModels(out);
    };
    choice.backends.push_back(std::move(entry));
  }
  // One after the other: Codex's process dominates the wait, and a backend
  // that cannot say just leaves its folders out.
  std::vector<agent::Program> programs;
  for (const std::string& name : kBackends) programs.push_back(programFor(name));
  // A profile's projects= (claude-gui-lkk.90) limits the list and nothing
  // else: a folder outside the roots can still be typed into the field.
  std::vector<std::wstring> rootKeys;
  for (const std::wstring& root : app::ProjectRoots(settings)) {
    rootKeys.push_back(win::FolderKey(root));
  }
  choice.folders = [programs, rootKeys] {
    std::vector<app::FolderReport> reports;
    for (size_t i = 0; i < kBackends.size(); ++i) {
      std::vector<agent::Project> projects;
      (void)MakeBackend(kBackends[i], programs[i])->ListProjects(&projects);
      for (const agent::Project& project : projects) {
        std::wstring key = win::FolderKey(project.path);
        if (!app::UnderAnyRoot(key, rootKeys)) continue;
        reports.push_back({std::move(key), project.path, project.lastActive,
                           static_cast<int>(i)});
      }
    }
    return app::MergeRecentFolders(reports);
  };
  ui::NewSessionDialog dialog(&choice);
  if (dialog.ShowModal(owner, IDD_NEW_SESSION) != IDOK) return false;
  *switchTo = choice.switchTo;
  if (choice.switchTo >= 0) return true;
  arguments->backend = choice.backend;
  arguments->permissionMode = typed.permissionMode;
  app::ApplySettings(arguments,
                     settings.ForProject(Expand(choice.project), win::FolderKey));
  arguments->model = choice.model;
  arguments->project = choice.project;
  // "Nový rozhovor" is where the list starts, not an answer to what the
  // line said: a typed -c or --resume stands unless a row was chosen.
  if (!choice.resumeId.empty()) {
    arguments->resume = true;
    arguments->resumeId = choice.resumeId;
  }
  return true;
}

agent::StartOptions OptionsFrom(const app::Arguments& arguments) {
  agent::StartOptions options;
  // Expanded, because the folder is also what the list of conversations is
  // keyed by for -c, and "." is not a key.
  options.projectDir = Expand(arguments.project);
  // The CLI's own word, which is ASCII: a copy, not a conversion.
  options.mode.assign(arguments.permissionMode.begin(),
                      arguments.permissionMode.end());
  options.model = arguments.model;
  // `-c --resume <id>` is not a contradiction to argue about: the one that
  // names a conversation wins, because it was typed by someone who knew which
  // one they wanted.
  if (arguments.resume) {
    options.resume = agent::StartOptions::Resume::ById;
    options.resumeId = arguments.resumeId;
  } else if (arguments.continueLatest) {
    options.resume = agent::StartOptions::Resume::Latest;
  }
  options.extraArgs = arguments.cliArgs;
  return options;
}

std::vector<std::wstring> CommandLineWords() {
  std::vector<std::wstring> words;
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv) return words;
  // Without argv[0]: the program's own name is not a word of the command.
  for (int i = 1; i < argc; ++i) words.emplace_back(argv[i]);
  LocalFree(argv);
  return words;
}

}  // namespace

// wWinMain, not wmain, and linked with -mwindows.  A console-subsystem
// executable is given a console by Windows whether it wants one or not, so
// the first version put a black window on screen beside the application --
// which is precisely the thing this program exists to get away from.
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  // Per-monitor DPI awareness, and the reason is not sharp text.  A
  // DPI-unaware process is scaled by Windows, and the coordinates another
  // process reads back are then rounded: the status bar's rectangle says it
  // reaches the last row of the client area while a hit test on that very row
  // lands on the frame window instead.  NVDA finds a status bar by asking
  // what object sits at the bottom left of the client area
  // (api.getStatusBar), so that rounding is the whole difference between
  // NVDA+End reading the bar and NVDA+End reading whatever text is on screen.
  // Measured at 150%: unaware fails, aware finds the bar.  Must be the first
  // thing done, before any window exists.
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

  // Required by the shell folder picker, and by anything else that later
  // wants the shell.
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

  INITCOMMONCONTROLSEX controls = {};
  controls.dwSize = sizeof(controls);
  controls.dwICC = ICC_STANDARD_CLASSES;
  InitCommonControlsEx(&controls);

  const std::wstring settingsFile = SettingsFile();
  const std::string settingsBytes = ReadSettingsBytes(settingsFile);
  i18n::SetLanguage(ChooseLanguage(settingsBytes));

  // Read before anything is loaded and long before anything is shown, because
  // --help must end without a window ever existing -- and Msftedit.dll below
  // is the first thing that would put one on screen if it failed.
  app::Arguments arguments = app::Parse(CommandLineWords());
  app::ResolveResume(&arguments, [](const std::wstring& word) {
    const DWORD attributes = GetFileAttributesW(Expand(word).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  });
  // Kept as typed: Nová session may choose another backend, and then the
  // file's mode and model have to be read again for that one, under what the
  // line said and not under what the file said for the first.
  const app::Arguments typed = arguments;
  // Between Parse and the checks: what the file says fills in only what the
  // line left out, and then goes through the same checks as if it had been
  // typed.  A file with a bad line is not applied at all -- half a file is a
  // setting nobody wrote.
  app::Settings settings = ReadSettings(settingsBytes);
  // The profile (claude-gui-lkk.90), laid over the file and under the line.
  // A file named on the line that is not there is refused like a bad option:
  // a shortcut pointing at a renamed file would otherwise start the session
  // with nothing of the profile and nothing said.
  std::wstring profileFile;
  app::Settings profile;
  if (!arguments.settings.empty()) {
    profileFile = Expand(arguments.settings);
    std::string bytes;
    if (win::ReadFileBytes(profileFile, &bytes)) {
      profile = ReadSettings(bytes);
      profile.CheckProfile();
    } else if (arguments.error.empty()) {
      arguments.error =
          i18n::Format(i18n::Str::kSettingsProfileMissing, {profileFile});
    }
  }
  if (settings.error().empty() && profile.error().empty()) {
    settings.Overlay(profile);
    // With the folder's section (claude-gui-lkk.56) when the line named the
    // folder; one asked for in Nová session is applied there.
    app::ApplySettings(&arguments,
                       arguments.project.empty()
                           ? settings
                           : settings.ForProject(Expand(arguments.project),
                                                 win::FolderKey));
    ui::signals::SetEnabled(settings.Sounds());
    ui::SetHeadingMarks(settings.HeadingMarks());
    ui::SetConfirmInterrupt(settings.ConfirmInterrupt());
  }
  app::CheckBackend(&arguments, kBackends);
  // --executable is the CLI of the backend this start chose, whoever chose it;
  // a backend chosen later in Nová session gets the one the file says.
  const std::string startBackend = arguments.backend;
  const std::wstring typedExecutable = Expand(arguments.executable);
  const std::wstring appDirectory = win::ExecutableDirectory();
  const ProgramSource programFor = [&settings, startBackend, typedExecutable,
                                    appDirectory](const std::string& name) {
    return app::ProgramFor(settings, name,
                           name == startBackend ? typedExecutable
                                                : std::wstring(),
                           appDirectory);
  };
  // Made now, before the folder picker: its capabilities are what the mode is
  // checked against, and a refused mode must not be answered with "which
  // folder?".  Making it starts nothing -- the process comes with Start.
  const std::string firstBackend =
      arguments.backend.empty() ? app::kDefaultBackend : arguments.backend;
  std::unique_ptr<agent::Backend> backend =
      MakeBackend(firstBackend, programFor(firstBackend));
  if (backend) app::CheckMode(&arguments, backend->capabilities());
  if (arguments.help) {
    // The dialog is the wrong answer here and it is the fallback anyway: it is
    // reached only when there is no console up the tree and no redirection,
    // which means Explorer or a shortcut.  AllocConsole would be worse -- the
    // window it makes dies with the process, so the text would appear and
    // vanish, which is the same as not printing it.
    const std::wstring help =
        app::HelpText(kVersion, kBackends,
                      MakeBackend(app::kDefaultBackend)->capabilities(),
                      settingsFile);
    if (!win::WriteToParentConsole(help)) {
      const std::wstring title = std::wstring(L"" APP_NAME L" — ") +
                                 i18n::Text(i18n::Str::kHelpTitle);
      MessageBoxW(nullptr, help.c_str(), title.c_str(),
                  MB_OK | MB_ICONINFORMATION);
    }
    CoUninitialize();
    return 0;
  }
  if (arguments.version) {
    const std::wstring text = std::wstring(L"" APP_NAME L" ") + kVersion + L"\n";
    if (!win::WriteToParentConsole(text)) {
      MessageBoxW(nullptr, text.c_str(), L"" APP_NAME, MB_OK | MB_ICONINFORMATION);
    }
    CoUninitialize();
    return 0;
  }
  if (!arguments.error.empty()) {
    // Out the same way as the help, and for the same reason: whoever typed the
    // option typed it at a prompt.  The whole text of the help is not repeated
    // here -- a complaint that scrolls the offending line off the screen is a
    // complaint nobody reads -- but where to get it is.
    const std::wstring text =
        L"" APP_NAME L": " + arguments.error + L".\n" +
        i18n::Format(i18n::Str::kSeeHelp, {L"" APP_NAME}) + L"\n";
    if (!win::WriteToParentConsole(text)) {
      MessageBoxW(nullptr, text.c_str(), L"" APP_NAME, MB_OK | MB_ICONERROR);
    }
    CoUninitialize();
    return 2;
  }
  // Refused, not skipped, and out the same way as a bad option: the file was
  // written by hand for a reason, and a session started without it would be
  // the wrong mode with nothing said about why.  The file is named in full --
  // the reader has to open it, and %APPDATA% is not a place anyone finds by
  // guessing.  The main file first, then the profile: each names its own.
  const bool mainBad = !settings.error().empty();
  if (mainBad || !profile.error().empty()) {
    const std::wstring text =
        L"" APP_NAME L": " +
        i18n::Format(i18n::Str::kSettingsFileError,
                     {mainBad ? settingsFile : profileFile,
                      mainBad ? settings.error() : profile.error()}) +
        L".\n";
    if (!win::WriteToParentConsole(text)) {
      MessageBoxW(nullptr, text.c_str(), L"" APP_NAME, MB_OK | MB_ICONERROR);
    }
    CoUninitialize();
    return 2;
  }
  // A folder that is not there is refused like a bad option and for the same
  // reason: it was typed at a prompt.  Left to the process start, it came
  // back as "the directory name is invalid" about a directory nobody named.
  // The dialog checks its own answer; this is only the typed one.
  const bool typedProject = !arguments.project.empty();
  if (typedProject) {
    const std::wstring folder = Expand(arguments.project);
    const DWORD attributes = GetFileAttributesW(folder.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
      const std::wstring text =
          L"" APP_NAME L": " +
          i18n::Format(i18n::Str::kNewFolderMissing, {folder}) + L"\n";
      if (!win::WriteToParentConsole(text)) {
        MessageBoxW(nullptr, text.c_str(), L"" APP_NAME, MB_OK | MB_ICONERROR);
      }
      CoUninitialize();
      return 2;
    }
  }
  // A previous update's folders go first, so they are gone whether or not this
  // start checks; then the check, which may end this process.
  updater::RemoveLeftover();
  const bool restarted =
      arguments.checkUpdates
          ? CheckForUpdatesAsked(nullptr, settings, settingsFile, true)
          : UpdateBeforeStart(settings, settingsFile);
  if (restarted) {
    CoUninitialize();
    return 0;
  }
  // After the checks, or --help typed on its own -- or a refused option --
  // would be answered with a dialog asking which project.
  //
  // A bare --resume is a question too, about which conversation, and goes
  // there even with a folder on the line.  It does not stand after the
  // dialog: "Nový rozhovor" chosen there is a new one, not a --resume to
  // pass on bare.
  const bool pickConversation = arguments.resume && arguments.resumeId.empty();
  if (pickConversation) arguments.resume = false;
  if (arguments.project.empty() || pickConversation) {
    // In full in the field: "." read out is no answer to which folder.
    arguments.project = Expand(arguments.project);
    int none = -1;  // nothing is open yet to switch to
    if (!AskNewSession(nullptr, typed, settings, programFor, {},
                       pickConversation, &arguments, &none)) {
      CoUninitialize();
      return 0;  // cancelled, which is an answer
    }
    backend = MakeBackend(arguments.backend, programFor(arguments.backend));
    app::CheckMode(&arguments, backend->capabilities());
    // Only a mode typed for one backend and refused by the other gets here.
    // A dialog, because the console this was started from -- if any -- has
    // been left behind by a dialog in between.
    if (!arguments.error.empty()) {
      const std::wstring text = L"" APP_NAME L": " + arguments.error + L".";
      MessageBoxW(nullptr, text.c_str(), L"" APP_NAME, MB_OK | MB_ICONERROR);
      CoUninitialize();
      return 2;
    }
  }
  arguments.project = Expand(arguments.project);

  // RichEdit 4.1 comes from this library and the window class does not exist
  // until it is loaded.  Deliberately not freed: the class must outlive every
  // window that uses it, and that is the whole run.
  if (!LoadLibraryW(L"Msftedit.dll")) {
    MessageBoxW(nullptr, i18n::Text(i18n::Str::kNoRichEdit), L"" APP_NAME,
                MB_OK | MB_ICONERROR);
    return 1;
  }

  // A session from the menu starts from the line as typed, but without what
  // names a conversation: the first session is in it already, and the CLI
  // refuses a session id that is in use (invariant 14).  Without the words
  // after -- too, which may name one as well.  Which conversation, the list
  // in the dialog says.  The backend and the folder are the active
  // session's, the one the reader is in; with none open, the ones chosen
  // last.
  app::Arguments last = arguments;
  ui::NewSessionFactory factory = [&](HWND owner,
                                      const ui::NewSessionContext& context,
                                      ui::NewSessionMade* made) {
    app::Arguments next = typed;
    next.resume = false;
    next.resumeId.clear();
    next.continueLatest = false;
    next.cliArgs.clear();
    next.backend = last.backend;
    next.project = last.project;
    if (context.active >= 0) {
      next.backend = context.open[context.active].backend;
      next.project = context.open[context.active].project;
    }
    if (!AskNewSession(owner, typed, settings, programFor, context.open, false,
                       &next, &made->switchTo)) {
      return false;
    }
    if (made->switchTo >= 0) return true;
    std::unique_ptr<agent::Backend> chosen =
        MakeBackend(next.backend, programFor(next.backend));
    app::CheckMode(&next, chosen->capabilities());
    // A mode typed for one backend and refused by the other, as at startup.
    if (!next.error.empty()) {
      const std::wstring text = L"" APP_NAME L": " + next.error + L".";
      MessageBoxW(owner, text.c_str(), L"" APP_NAME, MB_OK | MB_ICONERROR);
      return false;
    }
    next.project = Expand(next.project);
    last = next;
    made->backend = std::move(chosen);
    made->backendName = next.backend;
    made->options = OptionsFrom(next);
    return true;
  };

  ui::MainWindow window;
  std::wstring failure;
  // Never restarting from here: sessions are running, and a restart would
  // end every one of them.  The new version waits for the next start.
  ui::UpdateCheck checkForUpdates = [&](HWND owner) {
    CheckForUpdatesAsked(owner, settings, settingsFile, false);
  };
  const std::string backendName =
      arguments.backend.empty() ? app::kDefaultBackend : arguments.backend;
  // Beside the settings, so that a portable installation carries its marks
  // along with them.  The settings folder may not be there yet; the pane
  // makes it with the first mark it writes, and never the portable one,
  // whose being there is what chose this path.
  if (const size_t slash = settingsFile.find_last_of(L'\\');
      slash != std::wstring::npos) {
    window.SetBookmarksRoot(settingsFile.substr(0, slash) + L"\\bookmarks");
  }
  if (!window.Open(instance, std::move(backend), backendName,
                   OptionsFrom(arguments), std::move(factory),
                   std::move(checkForUpdates), &failure)) {
    std::wstring text = i18n::Text(i18n::Str::kSessionStartFailed);
    if (!failure.empty()) text += L"\n" + failure;
    // To the console only when nothing came between it and this: after the
    // dialog that asked for the folder, whoever started us is looking at
    // windows, not at the prompt.
    if (!typedProject ||
        !win::WriteToParentConsole(L"" APP_NAME L": " + text + L"\n")) {
      MessageBoxW(nullptr, text.c_str(), L"" APP_NAME, MB_OK | MB_ICONERROR);
    }
    CoUninitialize();
    return 1;
  }

  const int code =
      win::RunMdiMessageLoop(window.handle(), window.accelerators());
  CoUninitialize();
  return code;
}
