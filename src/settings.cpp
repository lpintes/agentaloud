#include "settings.h"

#include "arguments.h"
#include "i18n/i18n.h"
#include "model/utf.h"

namespace app {

namespace {

std::wstring Wide(std::string_view text) { return model::Utf16FromUtf8(text); }

std::string_view Trim(std::string_view text) {
  const auto space = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r'; };
  while (!text.empty() && space(text.front())) text.remove_prefix(1);
  while (!text.empty() && space(text.back())) text.remove_suffix(1);
  return text;
}

std::wstring Joined(const std::vector<std::string>& words) {
  std::wstring out;
  for (const std::string& word : words) {
    if (!out.empty()) out += L", ";
    out += Wide(word);
  }
  return out;
}

std::string AsciiLower(std::string text) {
  for (char& ch : text) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
  return text;
}

// "C:\x", "C:/x", "\\server\x" and "\x" are not relative; "x" and "..\x" are.
// So is "C:x" -- relative to the current directory of C:, which no file
// written by hand means, and which the application folder serves better.
bool IsRelative(const std::wstring& path) {
  if (!path.empty() && (path[0] == L'\\' || path[0] == L'/')) return false;
  return !(path.size() >= 3 && path[1] == L':' &&
           (path[2] == L'\\' || path[2] == L'/'));
}

}  // namespace

void Settings::Complain(int line, const std::wstring& text) {
  if (error_.empty()) {
    error_ = i18n::Format(i18n::Str::kSettingsLine,
                          {std::to_wstring(line), text});
  }
}

Settings Settings::Parse(std::string_view text) {
  Settings settings;
  constexpr std::string_view kBom = "\xef\xbb\xbf";
  if (text.substr(0, kBom.size()) == kBom) {
    text.remove_prefix(kBom.size());
    settings.bom_ = true;
  }
  settings.finalNewline_ = text.empty() || text.back() == '\n';
  int number = 0;
  while (!text.empty()) {
    ++number;
    const size_t end = text.find('\n');
    const std::string_view raw = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    settings.lines_.emplace_back(raw);
    const std::string_view line = Trim(raw);
    if (line.empty() || line.front() == '#') continue;
    if (line.front() == '[' && line.back() == ']') {
      settings.sections_.push_back(
          {Wide(Trim(line.substr(1, line.size() - 2))), number, {}});
      continue;
    }
    std::map<std::string, Entry>& entries =
        settings.sections_.empty() ? settings.entries_
                                   : settings.sections_.back().entries;
    const size_t equals = line.find('=');
    const std::string key(Trim(line.substr(0, equals == std::string_view::npos
                                                   ? line.size()
                                                   : equals)));
    if (equals == std::string_view::npos || key.empty()) {
      settings.Complain(
          number, i18n::Format(i18n::Str::kSettingsNotKeyValue, {Wide(line)}));
      continue;
    }
    // Twice is refused rather than "the last one wins": a reader who adds a
    // line at the end and does not see the old one further up would get
    // whichever one this rule happens to prefer, and not know there was a
    // choice.
    const auto known = entries.find(key);
    if (known != entries.end()) {
      settings.Complain(
          number, i18n::Format(i18n::Str::kSettingsDuplicate,
                               {Wide(key), std::to_wstring(known->second.line)}));
      continue;
    }
    entries[key] = {std::string(Trim(line.substr(equals + 1))), number};
  }
  return settings;
}

std::string Settings::Get(const std::string& key) const {
  for (const auto* layer : {&projectOverlay_, &project_, &overlay_}) {
    const auto found = layer->find(key);
    if (found != layer->end() && !found->second.value.empty()) {
      return found->second.value;
    }
  }
  const auto found = entries_.find(key);
  return found == entries_.end() ? std::string() : found->second.value;
}

std::vector<std::string> Settings::Keys() const {
  std::vector<std::string> keys;
  for (const auto& [key, entry] : overlay_) keys.push_back(key);
  for (const auto& [key, entry] : entries_) {
    if (overlay_.count(key) != 0) continue;
    bool shadowed = false;
    if (key.find(std::string(".") + kEnvPrefix) != std::string::npos) {
      for (const auto& [other, otherEntry] : overlay_) {
        if (!otherEntry.value.empty() && AsciiLower(other) == AsciiLower(key)) {
          shadowed = true;
        }
      }
    }
    if (!shadowed) keys.push_back(key);
  }
  return keys;
}

void Settings::Overlay(const Settings& profile) {
  overlay_ = profile.entries_;
  overlaySections_ = profile.sections_;
}

const Settings::Section* Settings::FindSection(
    const std::vector<Section>& sections, const std::wstring& folder,
    FolderKeyFn folderKey) {
  const std::wstring wanted = folderKey ? folderKey(folder) : folder;
  for (const Section& section : sections) {
    if ((folderKey ? folderKey(section.folder) : section.folder) == wanted) {
      return &section;
    }
  }
  return nullptr;
}

Settings Settings::ForProject(const std::wstring& folder,
                              FolderKeyFn folderKey) const {
  Settings settings = *this;
  settings.project_.clear();
  settings.projectOverlay_.clear();
  // No folder yet -- the dialog's field is empty -- is no project.
  if (folder.empty()) return settings;
  if (const Section* own = FindSection(sections_, folder, folderKey)) {
    settings.project_ = own->entries;
  }
  if (const Section* profile = FindSection(overlaySections_, folder, folderKey)) {
    settings.projectOverlay_ = profile->entries;
  }
  return settings;
}

void Settings::Set(const std::string& key, const std::string& value) {
  // A file that ends its lines in CRLF gets a CRLF line; Notepad would cope
  // either way, but a file of mixed endings is one nobody wrote.
  const bool crlf = !lines_.empty() && !lines_.front().empty() &&
                    lines_.front().back() == '\r';
  std::string line = key + "=" + value + (crlf ? "\r" : "");
  const auto found = entries_.find(key);
  if (found != entries_.end()) {
    lines_[static_cast<size_t>(found->second.line - 1)] = std::move(line);
    found->second.value = value;
    return;
  }
  if (sections_.empty()) {
    // The last line had no newline; it gets one now, or the new line would
    // be glued onto it.
    finalNewline_ = true;
    lines_.push_back(std::move(line));
    entries_[key] = {value, static_cast<int>(lines_.size())};
    return;
  }
  // Before the blank lines that part the top of the file from the first
  // section, so they keep parting it.  Every line below moves one down.
  size_t at = static_cast<size_t>(sections_.front().line - 1);
  while (at > 0 && Trim(lines_[at - 1]).empty()) --at;
  const int moved = static_cast<int>(at) + 1;
  for (Section& section : sections_) {
    if (section.line >= moved) ++section.line;
    for (auto& [name, entry] : section.entries) {
      if (entry.line >= moved) ++entry.line;
    }
  }
  lines_.insert(lines_.begin() + static_cast<std::ptrdiff_t>(at),
                std::move(line));
  entries_[key] = {value, moved};
}

std::string Settings::Serialize() const {
  std::string text = bom_ ? "\xef\xbb\xbf" : "";
  for (size_t i = 0; i < lines_.size(); ++i) {
    text += lines_[i];
    if (i + 1 < lines_.size() || finalNewline_) text += '\n';
  }
  return text;
}

bool Settings::CheckUpdates() const { return Get(kCheckUpdatesKey) != "0"; }

bool Settings::Sounds() const { return Get(kSoundsKey) != "0"; }

bool Settings::HeadingMarks() const { return Get(kHeadingMarksKey) != "0"; }

bool Settings::ConfirmInterrupt() const {
  return Get(kConfirmInterruptKey) != "0";
}

void Settings::Check(const std::map<std::string, agent::Capabilities>& backends,
                     FolderKeyFn folderKey) {
  std::vector<std::string> names;
  for (const auto& [name, capabilities] : backends) names.push_back(name);
  const auto checkMode = [this](const Entry& entry,
                                const agent::Capabilities& capabilities) {
    if (entry.value.empty() || agent::FindMode(capabilities, entry.value)) {
      return;
    }
    std::vector<std::string> valid;
    for (const agent::Mode& mode : capabilities.modes) valid.push_back(mode.id);
    Complain(entry.line,
             i18n::Format(i18n::Str::kUnknownMode,
                          {Wide(entry.value), Wide(capabilities.agentName),
                           Joined(valid)}));
  };
  // "codex.model" is the codex backend and its key "model"; end() when the
  // part before the dot is no backend.
  const auto split = [&backends](const std::string& key, std::string* name) {
    const size_t dot = key.find('.');
    *name = dot == std::string::npos ? "" : key.substr(dot + 1);
    return dot == std::string::npos ? backends.end()
                                    : backends.find(key.substr(0, dot));
  };
  for (const auto& [key, entry] : entries_) {
    // An empty value is a template line (see Get) and has nothing to check --
    // but its key does: a misspelt key left empty is still a misspelt key, and
    // would stay one the day a value is typed after it.
    const bool empty = entry.value.empty();
    if (key == kBackendKey) {
      if (!empty && backends.count(entry.value) == 0) {
        Complain(entry.line, i18n::Format(i18n::Str::kUnknownBackend,
                                          {Wide(entry.value), Joined(names)}));
      }
      continue;
    }
    if (key == kCheckUpdatesKey || key == kSoundsKey ||
        key == kHeadingMarksKey || key == kConfirmInterruptKey) {
      if (!empty && entry.value != "0" && entry.value != "1") {
        Complain(entry.line, i18n::Format(i18n::Str::kSettingsOnOff,
                                          {Wide(key), Wide(entry.value)}));
      }
      continue;
    }
    if (key == kLanguageKey) {
      i18n::Lang lang;
      if (!empty && !i18n::ParseLanguage(entry.value, &lang)) {
        std::vector<std::string> codes;
        for (const i18n::Lang known : i18n::Languages()) {
          codes.push_back(i18n::LanguageCode(known));
        }
        Complain(entry.line, i18n::Format(i18n::Str::kUnknownLanguage,
                                          {Wide(entry.value), Joined(codes)}));
      }
      continue;
    }
    // Written by the application and read by update::, which treats anything
    // it cannot use as nothing -- no shape to check here.
    if (key == kLastUpdateCheckKey || key == kSkippedVersionKey) continue;
    // Not checked for being there: a root on a drive that is not plugged in
    // today is still a root.  A relative one is refused -- relative to what
    // would be anybody's guess, and a root that matches nothing looks exactly
    // like a profile with no projects in it yet.
    if (key == kProjectsKey) {
      for (const std::wstring& root : ProjectRoots(*this)) {
        if (IsRelative(root)) {
          Complain(entry.line,
                   i18n::Format(i18n::Str::kSettingsRelativeRoot, {root}));
        }
      }
      continue;
    }
    std::string name;
    const auto backend = split(key, &name);
    const bool env = name.starts_with(kEnvPrefix) &&
                     name.size() > std::string_view(kEnvPrefix).size();
    if (backend == backends.end() ||
        (name != kPermissionModeKey && name != kModelKey &&
         name != kExecutableKey && !env)) {
      Complain(entry.line, i18n::Format(i18n::Str::kUnknownKey, {Wide(key)}));
      continue;
    }
    // Windows does not tell CODEX_HOME from codex_home, and of two lines that
    // differ only in case one would win by an order nobody sees -- the same
    // trap as a key given twice, so the same complaint.
    if (env) {
      for (const auto& [other, otherEntry] : entries_) {
        if (other != key && otherEntry.line < entry.line &&
            AsciiLower(other) == AsciiLower(key)) {
          Complain(entry.line,
                   i18n::Format(i18n::Str::kSettingsDuplicate,
                                {Wide(other), std::to_wstring(otherEntry.line)}));
        }
      }
      continue;
    }
    // Not checked for being there: that is said when the session starts, with
    // the path in full (invariant 25), and a missing CLI must not keep the
    // other backend from starting.
    if (name == kExecutableKey) continue;
    // The model is not checked, for the reason --model is not: the list is
    // the CLI's and changes with every release.
    if (name == kPermissionModeKey) checkMode(entry, backend->second);
  }
  for (const Section& section : sections_) {
    // Relative to what, nobody could say -- and a section that matches no
    // folder looks exactly like a project with nothing set.
    if (IsRelative(section.folder)) {
      Complain(section.line, i18n::Format(i18n::Str::kSettingsSectionFolder,
                                          {section.folder}));
      continue;
    }
    // Twice is refused for the reason a key twice is: which of the two
    // applies would be this rule's choice, made where nobody sees it.
    const Section* first = FindSection(sections_, section.folder, folderKey);
    if (first != &section) {
      Complain(section.line,
               i18n::Format(i18n::Str::kSettingsSectionDuplicate,
                            {section.folder, std::to_wstring(first->line)}));
      continue;
    }
    for (const auto& [key, entry] : section.entries) {
      std::string name;
      const auto backend = split(key, &name);
      if (backend == backends.end() ||
          (name != kPermissionModeKey && name != kModelKey)) {
        Complain(entry.line,
                 i18n::Format(i18n::Str::kSettingsNotInSection, {Wide(key)}));
        continue;
      }
      if (name == kPermissionModeKey) checkMode(entry, backend->second);
    }
  }
}

void Settings::CheckProfile() {
  for (const auto& [key, entry] : entries_) {
    if (key == kLanguageKey || key == kLastUpdateCheckKey ||
        key == kSkippedVersionKey) {
      Complain(entry.line,
               i18n::Format(i18n::Str::kSettingsNotInProfile, {Wide(key)}));
    }
  }
}

std::vector<std::wstring> ProjectRoots(const Settings& settings) {
  std::vector<std::wstring> roots;
  const std::string value = settings.Get(kProjectsKey);
  std::string_view rest = value;
  while (true) {
    const size_t semicolon = rest.find(';');
    const std::string_view root = Trim(rest.substr(0, semicolon));
    if (!root.empty()) roots.push_back(Wide(root));
    if (semicolon == std::string_view::npos) break;
    rest.remove_prefix(semicolon + 1);
  }
  return roots;
}

void ApplySettings(Arguments* arguments, const Settings& settings) {
  if (arguments->backend.empty()) arguments->backend = settings.Get(kBackendKey);
  const std::string backend =
      arguments->backend.empty() ? kDefaultBackend : arguments->backend;
  if (arguments->permissionMode.empty()) {
    arguments->permissionMode =
        Wide(settings.Get(backend + "." + kPermissionModeKey));
  }
  if (arguments->model.empty()) {
    arguments->model = Wide(settings.Get(backend + "." + kModelKey));
  }
}

agent::Program ProgramFor(const Settings& settings, const std::string& backend,
                          const std::wstring& typedExecutable,
                          const std::wstring& appDirectory) {
  agent::Program program;
  program.path = typedExecutable;
  if (program.path.empty()) {
    program.path = Wide(settings.Get(backend + "." + kExecutableKey));
    if (!program.path.empty() && IsRelative(program.path)) {
      program.path = appDirectory + L"\\" + program.path;
    }
  }
  const std::string prefix = backend + "." + kEnvPrefix;
  for (const std::string& key : settings.Keys()) {
    // Empty is a template line, as everywhere in the file -- not a request to
    // set the variable to nothing.
    const std::string value = settings.Get(key);
    if (!key.starts_with(prefix) || key.size() == prefix.size() ||
        value.empty()) {
      continue;
    }
    program.environment.emplace_back(Wide(key.substr(prefix.size())),
                                     Wide(value));
  }
  return program;
}

}  // namespace app
