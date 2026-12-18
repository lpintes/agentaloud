#include "ui/session_pane.h"

#include <commctrl.h>
#include <mmsystem.h>
#include <richedit.h>

#include <algorithm>
#include <ctime>

#include "app_name.h"
#include "i18n/i18n.h"
#include "model/background.h"
#include "model/code.h"
#include "model/file_refs.h"
#include "model/history.h"
#include "model/links.h"
#include "model/headings.h"
#include "model/lists.h"
#include "model/utf.h"
#include "ui/ask_dialog.h"
#include "ui/form_dialog.h"
#include "ui/command_dialog.h"
#include "ui/find_dialog.h"
#include "ui/keys_dialog.h"
#include "ui/links_dialog.h"
#include "ui/model_dialog.h"
#include "ui/permission_dialog.h"
#include "ui/plan_dialog.h"
#include "ui/resource.h"
#include "ui/sign_in_dialog.h"
#include "ui/signals.h"
#include "ui/tasks_dialog.h"
#include "ui/yes_no_dialog.h"
#include "win/clipboard.h"
#include "win/file_dialog.h"
#include "win/paths.h"

namespace ui {

using i18n::Str;

namespace {

bool gHeadingMarks = true;
bool gConfirmInterrupt = true;

constexpr int kIdTranscriptLabel = 1001;
constexpr int kIdTranscript = 1002;
constexpr int kIdPromptLabel = 1003;
constexpr int kIdPrompt = 1004;

constexpr int kMargin = 8;
constexpr int kLabelHeight = 18;
constexpr int kPromptLines = 5;

// What the reader thread hands across for a decision.  Lives on that thread's
// stack for the duration of the SendMessage, which is safe precisely because
// SendMessage does not return until we are done with it.
struct PendingPermission {
  const agent::PermissionRequest* request;
  agent::PermissionAnswer answer;
};

struct PendingQuestion {
  const agent::QuestionRequest* request;
  agent::QuestionAnswer answer;
};

struct PendingForm {
  const agent::FormRequest* request;
  agent::FormAnswer answer;
};

int TextLength(HWND edit) {
  GETTEXTLENGTHEX request = {};
  request.flags = GTL_NUMCHARS | GTL_PRECISE;
  request.codepage = 1200;  // UTF-16, so this counts what our map counts
  return static_cast<int>(
      SendMessageW(edit, EM_GETTEXTLENGTHEX,
                   reinterpret_cast<WPARAM>(&request), 0));
}

// Where an offset ends up after an edit.  Everything after the replaced range
// slides by the difference; everything before it stays.  An offset inside the
// replaced range has nowhere to be, so it goes to the start of it.
LONG MoveOffset(LONG offset, size_t start, size_t removed, size_t inserted) {
  const LONG from = static_cast<LONG>(start);
  const LONG to = static_cast<LONG>(start + removed);
  if (offset <= from) return offset;
  if (offset < to) return from;
  return offset + static_cast<LONG>(inserted) - static_cast<LONG>(removed);
}

// Replace a range without disturbing the reader.
//
// This is invariant 3 from CLAUDE.md and the reason the model hands back a
// minimal Edit rather than the whole text.  Three things move if left alone
// and all three are put back here: the caret, the selection, and the first
// visible line.  Redrawing is off across the change so none of it is seen.
//
// "Put back" is not the same as "restored to the number it had".  An edit that
// lands ABOVE the reader -- which is what inserting a tool result behind its
// call does -- pushes their line down, and holding the old offset would leave
// them staring at different text.  So every position is carried through
// MoveOffset, and the first visible line is carried as the character it starts
// at rather than as a line number, since the lines above it have just changed
// in number.
void ApplyEdit(HWND edit, size_t start, size_t removed,
               const std::wstring& inserted) {
  CHARRANGE saved = {};
  SendMessageW(edit, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&saved));
  const LRESULT firstVisible = SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
  const LRESULT firstVisibleChar =
      SendMessageW(edit, EM_LINEINDEX, static_cast<WPARAM>(firstVisible), 0);

  SendMessageW(edit, WM_SETREDRAW, FALSE, 0);
  CHARRANGE target = {static_cast<LONG>(start),
                      static_cast<LONG>(start + removed)};
  SendMessageW(edit, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&target));
  SendMessageW(edit, EM_REPLACESEL, FALSE,
               reinterpret_cast<LPARAM>(inserted.c_str()));

  CHARRANGE moved = {
      MoveOffset(saved.cpMin, start, removed, inserted.size()),
      MoveOffset(saved.cpMax, start, removed, inserted.size())};
  SendMessageW(edit, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&moved));

  if (firstVisibleChar >= 0) {
    const LONG wanted = MoveOffset(static_cast<LONG>(firstVisibleChar), start,
                                   removed, inserted.size());
    const LRESULT wantedLine =
        SendMessageW(edit, EM_EXLINEFROMCHAR, 0, static_cast<LPARAM>(wanted));
    const LRESULT nowVisible = SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
    if (nowVisible != wantedLine) {
      SendMessageW(edit, EM_LINESCROLL, 0,
                   static_cast<LPARAM>(wantedLine - nowVisible));
    }
  }
  SendMessageW(edit, WM_SETREDRAW, TRUE, 0);
  InvalidateRect(edit, nullptr, TRUE);
}

size_t CaretOffset(HWND edit) {
  CHARRANGE range = {};
  SendMessageW(edit, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&range));
  return range.cpMin < 0 ? 0 : static_cast<size_t>(range.cpMin);
}

// A selection means somebody is working with the text, whatever else it looks
// like, and nothing here may move it.
bool HasSelection(HWND edit) {
  CHARRANGE range = {};
  SendMessageW(edit, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&range));
  return range.cpMin != range.cpMax;
}

void PutCaret(HWND edit, size_t offset) {
  CHARRANGE at = {static_cast<LONG>(offset), static_cast<LONG>(offset)};
  SendMessageW(edit, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&at));
  SendMessageW(edit, EM_SCROLLCARET, 0, 0);
}

void PutCaretAtEnd(HWND edit) {
  const int length = TextLength(edit);
  CHARRANGE end = {length, length};
  SendMessageW(edit, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&end));
  SendMessageW(edit, EM_SCROLLCARET, 0, 0);
}

std::wstring GetText(HWND edit) {
  const int length = GetWindowTextLengthW(edit);
  if (length <= 0) return {};
  std::wstring text(static_cast<size_t>(length) + 1, L'\0');
  const int copied = GetWindowTextW(edit, text.data(), length + 1);
  text.resize(copied < 0 ? 0 : static_cast<size_t>(copied));
  return text;
}

bool IsBlank(const std::wstring& text) {
  for (wchar_t character : text) {
    if (character != L' ' && character != L'\t' && character != L'\r' &&
        character != L'\n') {
      return false;
    }
  }
  return true;
}

// Ctrl+Shift+<letter> reaches the same jump from the prompt box, so that going
// to look at what the last tool did does not cost the prompt being typed.  It
// has to be read as a key and not as a character: Ctrl with a letter arrives
// in WM_CHAR as a control code, with nothing left to switch on.  The VK codes
// for these letters sit where the US layout puts them on the Slovak one too --
// QWERTZ moves only Y and Z.
//
// Not K, the jump to a link (claude-gui-lkk.101): a link is reached to be
// opened with Alt+Enter, which works in the transcript only, and from the
// prompt the agent can be asked to open it.  Not T, the table, or L and I,
// the list, either: their keys -- cells, comma -- work in the transcript only.
bool IsJumpChord(WPARAM key) {
  if (GetKeyState(VK_CONTROL) >= 0 || GetKeyState(VK_SHIFT) >= 0) return false;
  return key == 'O' || key == 'R' || key == 'P' || key == 'A' || key == 'M' ||
         key == 'E' || key == 'B';
}

// Ctrl+Alt with an arrow, Home/End or PageUp/PageDown: NVDA's table keys.
std::optional<model::TableMove> TableMoveFor(WPARAM key) {
  switch (key) {
    case VK_LEFT: return model::TableMove::Left;
    case VK_RIGHT: return model::TableMove::Right;
    case VK_UP: return model::TableMove::Up;
    case VK_DOWN: return model::TableMove::Down;
    case VK_HOME: return model::TableMove::FirstColumn;
    case VK_END: return model::TableMove::LastColumn;
    case VK_PRIOR: return model::TableMove::FirstRow;
    case VK_NEXT: return model::TableMove::LastRow;
    default: return std::nullopt;
  }
}

// Ctrl+Shift+C, read as a key for the same reason as the jump chords: with
// Ctrl down there is no character left in WM_CHAR to switch on.  Not plain
// Ctrl+C -- in the transcript that is RichEdit's own "copy the selection", and
// taking it would be taking away the obvious way to quote what is on screen.
bool IsCopyCodeChord(WPARAM key) {
  if (GetKeyState(VK_CONTROL) >= 0 || GetKeyState(VK_SHIFT) >= 0) return false;
  return key == 'C';
}

// Ctrl+F, without Shift: Ctrl+Shift+F is free for something else later, and
// taking it here as well would be taking it for nothing.
bool IsFindChord(WPARAM key) {
  return key == 'F' && GetKeyState(VK_CONTROL) < 0 &&
         GetKeyState(VK_SHIFT) >= 0;
}

// Ctrl+B, the terminal's key for sending work to the background.
bool IsBackgroundChord(WPARAM key) {
  return key == 'B' && GetKeyState(VK_CONTROL) < 0 &&
         GetKeyState(VK_SHIFT) >= 0;
}

// Ctrl+T, the terminal's task list.  Without Shift: Ctrl+Shift+T was the jump
// to the next tool call until T went to tables, and is left unclaimed.
bool IsTasksChord(WPARAM key) {
  return key == 'T' && GetKeyState(VK_CONTROL) < 0 &&
         GetKeyState(VK_SHIFT) >= 0;
}

// Ctrl+Space cycles the permission mode.  Not the terminal's Shift+Tab: in a
// window Shift+Tab is the reverse of Tab, and a reader moving back between
// the two fields would change the mode without meaning to.
bool IsModeChord(WPARAM key) {
  return key == VK_SPACE && GetKeyState(VK_CONTROL) < 0 &&
         GetKeyState(VK_SHIFT) >= 0 && GetKeyState(VK_MENU) >= 0;
}

// Case-blind in the reader's language.  CharLowerBuffW keeps the length,
// which Transcript::Find needs: its offsets are into the unfolded text.
std::wstring FoldCase(const std::wstring& text) {
  std::wstring folded = text;
  if (!folded.empty()) {
    CharLowerBuffW(folded.data(), static_cast<DWORD>(folded.size()));
  }
  return folded;
}

// Ctrl+<digit> and Ctrl+Shift+<digit>, read as keys for the same reason -- and
// with more force here, because the Slovak top row does not produce digits at
// all without Shift.  VK_0..VK_9 are positional and do.
//
// The numeric keypad is deliberately not accepted: NVDA's desktop layout owns
// it, and a bookmark that works or not depending on the screen reader's layout
// is worse than one key too few.
constexpr size_t kNoSlot = static_cast<size_t>(-1);

size_t BookmarkSlot(WPARAM key) {
  if (GetKeyState(VK_CONTROL) >= 0) return kNoSlot;
  if (key < '0' || key > '9') return kNoSlot;
  return static_cast<size_t>(key - '0');
}

// 1 to 6 and Shift+1 to Shift+6 (claude-gui-lkk.107), NVDA's heading levels,
// read as keys for the reason bookmarks are.  Ctrl leaves them to the
// bookmarks, and Alt -- AltGr types "~" and "^" there on the Slovak layout.
size_t HeadingLevel(WPARAM key) {
  if (GetKeyState(VK_CONTROL) < 0 || GetKeyState(VK_MENU) < 0) return 0;
  if (key < '1' || key > '6') return 0;
  return static_cast<size_t>(key - '0');
}

// A program missing from PATH is the likely case and gets a sentence that says
// what to do -- or, when the path was set, a sentence that points at the
// setting rather than at the installation; anything else is the system's own words, with the number to
// search for.  The folder is not among the likely ones -- the command line
// and the dialog both check it before a session is started.
std::wstring StartFailureText(const agent::StartFailure& failure) {
  if (failure.systemError == ERROR_FILE_NOT_FOUND ||
      failure.systemError == ERROR_PATH_NOT_FOUND) {
    return i18n::Format(failure.configured ? Str::kProgramPathNotFound
                                           : Str::kProgramNotFound,
                        {failure.program});
  }
  wchar_t* buffer = nullptr;
  const DWORD length = FormatMessageW(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, failure.systemError, 0, reinterpret_cast<wchar_t*>(&buffer), 0,
      nullptr);
  std::wstring reason(buffer, length);
  LocalFree(buffer);
  while (!reason.empty() && iswspace(reason.back())) reason.pop_back();
  return i18n::Format(Str::kProgramNotStarted,
                      {failure.program, std::to_wstring(failure.systemError),
                       reason});
}

}  // namespace

void SetHeadingMarks(bool on) { gHeadingMarks = on; }

void SetConfirmInterrupt(bool on) { gConfirmInterrupt = on; }

bool SessionPane::Create(HWND host, HINSTANCE instance) {
  host_ = host;

  // A static label immediately before an edit is what gives the edit its
  // accessible name; without one a screen reader announces only "edit".
  transcriptLabel_ = CreateWindowExW(
      0, L"STATIC", i18n::Text(Str::kLabelTranscript), WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 0, 0,
      host, reinterpret_cast<HMENU>(kIdTranscriptLabel), instance, nullptr);

  transcript_ = CreateWindowExW(
      WS_EX_CLIENTEDGE, MSFTEDIT_CLASS, L"",
      WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | ES_MULTILINE |
          ES_READONLY | ES_AUTOVSCROLL | ES_NOHIDESEL,
      0, 0, 0, 0, host, reinterpret_cast<HMENU>(kIdTranscript), instance,
      nullptr);

  promptLabel_ = CreateWindowExW(
      0, L"STATIC", i18n::Text(Str::kLabelPrompt),
      WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 0, 0, host,
      reinterpret_cast<HMENU>(kIdPromptLabel), instance, nullptr);

  prompt_ = CreateWindowExW(
      WS_EX_CLIENTEDGE, L"EDIT", L"",
      WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | ES_MULTILINE |
          ES_AUTOVSCROLL | ES_WANTRETURN | ES_NOHIDESEL,
      0, 0, 0, 0, host, reinterpret_cast<HMENU>(kIdPrompt), instance, nullptr);

  if (!transcript_ || !prompt_) return false;

  ApplyFont();
  // No limit.  The default 32k would silently truncate a long session, and
  // silent truncation of a transcript is the worst failure this can have.
  SendMessageW(transcript_, EM_EXLIMITTEXT, 0, 0x7FFFFFFF);

  speech_.Open();

  SetWindowSubclass(prompt_, PromptProc, kIdPrompt,
                    reinterpret_cast<DWORD_PTR>(this));
  SetWindowSubclass(transcript_, TranscriptProc, kIdTranscript,
                    reinterpret_cast<DWORD_PTR>(this));
  return true;
}

// The shell font, so the controls match every other window and follow the
// user's size.  A screen reader does not care, but a magnifier user does.
//
// Asked for THIS window's dpi rather than the system's: the process is
// per-monitor aware, so the same window can be at 96 on one screen and 144 on
// the next, and SystemParametersInfoW would answer for neither.
void SessionPane::ApplyFont() {
  NONCLIENTMETRICSW metrics = {};
  metrics.cbSize = sizeof(metrics);
  SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics),
                             &metrics, 0, Dpi());
  const HFONT wanted = CreateFontIndirectW(&metrics.lfMessageFont);
  if (!wanted) return;

  for (HWND control : {transcriptLabel_, transcript_, promptLabel_, prompt_}) {
    if (control) {
      SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(wanted), TRUE);
    }
  }
  // Only after nothing is drawing with it any more.
  if (font_) DeleteObject(font_);
  font_ = wanted;
}

UINT SessionPane::Dpi() const {
  const UINT dpi = host_ ? GetDpiForWindow(host_) : 0;
  return dpi != 0 ? dpi : 96;
}

void SessionPane::OnDpiChanged() {
  ApplyFont();
  // The layout follows from the host's WM_SIZE, which the move that comes
  // with WM_DPICHANGED sends anyway.
}

void SessionPane::Layout(int width, int height) {
  // The constants are in 96-DPI units; nothing scales them for us, because a
  // DPI-aware process is not scaled by Windows.  Without this the margins and
  // the label strip stay at their 96-DPI size while the font grows into them,
  // and the labels come out clipped.
  const UINT dpi = Dpi();
  const int margin = MulDiv(kMargin, dpi, 96);
  const int labelHeight = MulDiv(kLabelHeight, dpi, 96);

  const int promptHeight = labelHeight * kPromptLines;
  const int promptTop = height - margin - promptHeight;
  const int labelTop = promptTop - labelHeight;
  const int transcriptTop = margin + labelHeight;
  const int transcriptHeight = labelTop - transcriptTop - margin;
  const int usable = width - 2 * margin;

  MoveWindow(transcriptLabel_, margin, margin, usable, labelHeight, TRUE);
  MoveWindow(transcript_, margin, transcriptTop, usable,
             transcriptHeight > 0 ? transcriptHeight : 0, TRUE);
  MoveWindow(promptLabel_, margin, labelTop, usable, labelHeight, TRUE);
  MoveWindow(prompt_, margin, promptTop, usable, promptHeight, TRUE);
}

void SessionPane::Apply(const model::Edit& edit) {
  if (edit.empty()) return;
  // "The caret is at the end" is true only until the next append, and the
  // append is exactly what we are here for.  AppendBlocks starts its edit at
  // the old end, and MoveOffset leaves everything at or before the start
  // alone -- so a caret standing there ends up ABOVE the text that just
  // arrived and matches neither test in Following() any more.  A reader who
  // pressed Ctrl+End to catch up was therefore heard once and then went
  // silent for the rest of the session, and the next prompt no longer moved
  // their caret either.  So the moment is taken here, while it is still true,
  // and turned into the anchor, which the line below then carries along like
  // any other offset.
  //
  // The model has already applied this edit -- Append() returns what it did --
  // so the end to compare against is the one before it.
  const size_t before =
      model_.Text().size() + edit.removed - edit.inserted.size();
  if (transcript_ != nullptr && !HasSelection(transcript_) &&
      CaretOffset(transcript_) >= before) {
    anchor_ = CaretOffset(transcript_);
  }
  ApplyEdit(transcript_, edit.start, edit.removed, edit.inserted);
  // The anchor is an offset like any other, and an edit above it moves it.
  // Left behind, it would make the next prompt compare the caret against a
  // stale number, decide the reader had moved it, and stop following.
  anchor_ = static_cast<size_t>(MoveOffset(static_cast<LONG>(anchor_),
                                           edit.start, edit.removed,
                                           edit.inserted.size()));

  // The one invariant that cannot be unit tested: that the widget agrees with
  // the map.  If RichEdit ever counts a character differently -- a line break
  // it normalises, a character it substitutes -- navigation would land in the
  // wrong place and nothing else would say so.  Loud, in the title, because a
  // quiet log is a thing nobody reads.
  if (!unrecoverable_ &&
      TextLength(transcript_) != static_cast<int>(model_.Text().size())) {
    // The session's own title, which the frame shows beside its name: the
    // mismatch is this session's, and the folder says which one that is.
    mismatch_ = true;
    ShowName();
    // The model is right and the widget is not, so the widget is written
    // again from it.  The caret and selection were offsets into the wrong
    // text and cannot be carried over; the end is the one place that still
    // means something.  Every mismatch gets this, not only the first: what
    // caused it (a NUL that cut EM_REPLACESEL short) can come again.
    SendMessageW(transcript_, WM_SETREDRAW, FALSE, 0);
    SetWindowTextW(transcript_, model_.Text().c_str());
    SendMessageW(transcript_, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(transcript_, nullptr, TRUE);
    PutCaretAtEnd(transcript_);
    anchor_ = model_.Text().size();
    // A widget that disagrees with the text it was just given counts some
    // character differently, and rewriting after every edit would only lose
    // the caret every time.  The title stays; the checking stops.
    unrecoverable_ =
        TextLength(transcript_) != static_cast<int>(model_.Text().size());
    // Said, because the caret has just moved under the reader -- but later,
    // see kMsgRedrawn.
    PostMessageW(host_, kMsgRedrawn, unrecoverable_ ? 1 : 0, 0);
  }
}

void SessionPane::OnRedrawn(bool unrecoverable) {
  // Not an answer to a key, so it does not cut off what is being said
  // (invariant 7).
  if (!speech_.available()) return;
  speech_.Say(i18n::Text(unrecoverable ? Str::kSayRangeMismatchStuck
                                       : Str::kSayRangeMismatchRedrawn),
              false);
}

void SessionPane::SetOrdinal(int ordinal) {
  if (ordinal == ordinal_) return;
  ordinal_ = ordinal;
  ShowName();
}

void SessionPane::ShowName() {
  const auto numbered = [this](const std::wstring& name) {
    return ordinal_ == 0 ? name
                         : i18n::Format(Str::kSessionOrdinal,
                                        {name, std::to_wstring(ordinal_)});
  };
  SetField(StatusBar::kProject,
           i18n::Format(Str::kStatusProject, {numbered(project_)}));
  // The path alone, numbered: the frame puts its own name in front of the
  // active session's title, and the window list in the menu names sessions
  // by it.
  std::wstring title = numbered(path_);
  if (mismatch_) {
    title += L" — ";
    title += i18n::Text(Str::kTitleRangeMismatch);
  }
  SetWindowTextW(host_, title.c_str());
}

bool SessionPane::Start(std::unique_ptr<agent::Backend> backend,
                        const agent::StartOptions& options,
                        std::wstring* failure) {
  backend_ = std::move(backend);
  // Before anything can make a block, a restored history included: the name
  // is part of every answer's rendered text.
  model_.SetAgentName(
      model::Utf16FromUtf8(backend_->capabilities().agentName));
  model_.SetHeadingMarks(gHeadingMarks);
  model_.SetConfigHome(backend_->capabilities().configHome);
  // The folder name in the bar, the whole path in the title.  The bar is read
  // out in one breath along with three other fields, and a path of eight
  // components there buries everything after it; the title is announced when
  // the window takes focus and nowhere else, which is exactly the right place
  // for the answer to "which checkout is this".
  std::wstring path = options.projectDir;
  while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
    path.pop_back();
  }
  const size_t slash = path.find_last_of(L"\\/");
  project_ = slash == std::wstring::npos ? path : path.substr(slash + 1);
  // The dialog gets the whole path, for the same reason the title does: it is
  // read on request and not in one breath with three other fields.
  details_.project = path;
  details_.permissionMode = model::Utf16FromUtf8(options.mode);
  // What was asked for, until the stream says what it actually got.  An alias
  // ("sonnet") is not the id the usage records are keyed by, but it is only
  // ever read by a human here; which model's usage to read is the backend's
  // question, and it answers it with the real id.
  details_.model = options.model;
  details_.requestedModel = options.model;
  path_ = path;
  ShowName();

  agent::Backend::Callbacks callbacks;
  callbacks.onEvents = [this](std::vector<agent::Event> batch) {
    // Reader thread.  Queue and wake the window; never touch a control.
    bool wake = false;
    {
      std::lock_guard<std::mutex> lock(queueMutex_);
      queue_.push_back(std::move(batch));
      // One post per burst: a busy turn produces hundreds of records and a
      // message each would be its own kind of stall.
      wake = !drainPosted_;
      drainPosted_ = true;
    }
    if (wake) PostMessageW(host_, kMsgDrain, 0, 0);
  };
  callbacks.onHistory = [this](std::vector<agent::Event> events) {
    // Claude hands it over from inside Start, on this very thread and before
    // there is a process -- then it goes in now, ahead of everything, which
    // is also what keeps the bar below from showing the asked-for model when
    // the history already knows better.  A backend that has to ask its CLI
    // for the history gets it on the reader thread, and then it waits for
    // the window like everything else from there.
    if (GetWindowThreadProcessId(host_, nullptr) == GetCurrentThreadId()) {
      RestoreHistory(events);
      return;
    }
    {
      std::lock_guard<std::mutex> lock(queueMutex_);
      history_ = std::move(events);
    }
    PostMessageW(host_, kMsgHistory, 0, 0);
  };
  callbacks.onPermission = [this](const agent::PermissionRequest& request) {
    PendingPermission pending{&request, {}};
    SendMessageW(host_, kMsgPermission, 0, reinterpret_cast<LPARAM>(&pending));
    return pending.answer;
  };
  callbacks.onQuestion = [this](const agent::QuestionRequest& request) {
    PendingQuestion pending{&request, {}};
    SendMessageW(host_, kMsgQuestion, 0, reinterpret_cast<LPARAM>(&pending));
    return pending.answer;
  };
  callbacks.onForm = [this](const agent::FormRequest& request) {
    PendingForm pending{&request, {}};
    SendMessageW(host_, kMsgForm, 0, reinterpret_cast<LPARAM>(&pending));
    return pending.answer;
  };

  // What is known already goes into the bar now: the first system/init comes
  // only with the first turn, and a bar that says nothing about the mode until
  // then cannot answer "am I in plan mode" when it is asked -- before the first
  // prompt is exactly when it is.  After Start, because a history handed over
  // inside it may have named the model.
  const bool started = backend_->Start(options, std::move(callbacks));
  if (!started) {
    if (failure) *failure = StartFailureText(backend_->startFailure());
    return false;
  }
  // The mode as the backend holds it, which may be spelled differently from
  // the command line ("manual" is Claude's other name for "default").  Taken
  // over without a word -- nothing has changed -- so that the first report of
  // the mode does not read as a change.
  if (const std::string mode = backend_->mode(); !mode.empty()) {
    details_.permissionMode = model::Utf16FromUtf8(mode);
  }
  RefreshModelField();
  return true;
}

void SessionPane::RestoreHistory(const std::vector<agent::Event>& events) {
  // One edit for the lot.  The replay only ever adds after what is already in
  // the buffer -- a tool result is filed behind its own call, and every call it
  // could be filed behind arrived in the same replay -- so the whole of it is
  // one contiguous insertion at the old end.  Applying a few thousand edits one
  // at a time would be a slow way to the same text, and each of them would go
  // through EM_REPLACESEL and the range check.
  const size_t before = model_.Text().size();
  const model::HistoryCounts counts = model::RestoreHistory(events, &model_);
  // The model that answered last before the session was closed is the best
  // thing known until this process says otherwise.
  for (const agent::Event& event : events) {
    if (const auto* changed = std::get_if<agent::ModelChanged>(&event)) {
      details_.model = model::Utf16FromUtf8(changed->model);
    }
  }
  if (model_.Text().size() > before && counts.blocks > 0) {
    model::Edit edit;
    edit.start = before;
    edit.inserted = model_.Text().substr(before);
    Apply(edit);
  }
  // At the end, not at offset zero.  A conversation is resumed in order to
  // carry it on, so the caret belongs where it will be carried on from --
  // otherwise the first thing the reader has to do is walk past everything
  // they have already read to reach what comes next.  What is behind them is
  // not lost: Ctrl+Home leads to the first prompt, which is the answer to
  // "which conversation is this".
  //
  // The anchor goes with it, because "at the end" survives no append on its
  // own (see Apply) and the first turn's running commentary depends on it --
  // invariant 11.
  PutCaretAtEnd(transcript_);
  anchor_ = model_.Text().size();
}

void SessionPane::OnHistoryPosted() {
  std::vector<agent::Event> events;
  {
    std::lock_guard<std::mutex> lock(queueMutex_);
    events.swap(history_);
  }
  RestoreHistory(events);
  RefreshModelField();
}

void SessionPane::OnDrain() {
  std::vector<std::vector<agent::Event>> batches;
  {
    std::lock_guard<std::mutex> lock(queueMutex_);
    batches.swap(queue_);
    drainPosted_ = false;
  }
  // Where the reader is standing at the moment this batch arrives.  Taken
  // before anything is applied, and kept only if the batch really did add
  // something -- a drain that produced no block is not "new arrived", and
  // overwriting slot 0 with it would cost the reader the place they wanted.
  const model::Mark reading = model::MarkAt(model_, CaretOffset(transcript_));
  const size_t blocksBefore = model_.blocks().size();
  // The newest mode the drain carried.  Followed once, after the lot: two
  // changes in one drain are said as where they ended up.
  std::optional<std::string> mode;

  for (const std::vector<agent::Event>& batch : batches) {
    // Taken before the blocks are made, so that what the batch added can be
    // told from what was there.  An id and not a count: a tool result is
    // inserted behind its call, so the new blocks are not the tail.
    const size_t idBefore = model_.nextBlockId();
    for (const model::Edit& edit : model_.Append(batch)) Apply(edit);
    // Before what the batch says, so that the turn is announced ahead of it.
    if (agentTurnEmpty_) {
      const bool own = std::any_of(
          model_.blocks().begin(), model_.blocks().end(),
          [idBefore](const model::Block& block) {
            return block.id >= idBefore && block.speaker.empty();
          });
      if (own) OnAgentTurnContent();
    }
    // Whatever the batch added, in the order it was added: the assistant's
    // text, a tool call, a tool result.  What each kind of block is worth
    // saying is AnnounceProgress's business, and a batch that added nothing
    // has nothing for it to say.
    //
    // The assistant's text gets a tick as well, spoken or not, and ahead of
    // the sentence.  Muted, it is the only sign that the turn is still moving;
    // spoken, it says that what follows is the agent's own word and not a
    // tool's summary.  Tools are left without one: there are too many.
    const bool said = std::any_of(
        model_.blocks().begin(), model_.blocks().end(),
        [idBefore](const model::Block& block) {
          return block.id >= idBefore &&
                 block.kind == model::BlockKind::AssistantText &&
                 !block.body.empty();
        });
    if (said) signals::Progress();
    if (model_.nextBlockId() != idBefore && WantsProgressSpeech()) {
      AnnounceProgress(idBefore);
    }

    for (const agent::Event& event : batch) {
      if (const auto* changed = std::get_if<agent::ModelChanged>(&event)) {
        ShowModel(changed->model);
      } else if (const auto* context = std::get_if<agent::ContextUsed>(&event)) {
        details_.contextTokens = context->tokens;
      } else if (std::holds_alternative<agent::ThinkingTick>(event)) {
        if (agentTurnEmpty_) OnAgentTurnContent();
        if (!thinkingSaid_ && WantsProgressSpeech()) {
          // Once per stretch of thinking, not once per tick -- there are
          // dozens of these per turn.  Cleared by anything else that speaks,
          // so a turn that thinks, calls a tool and thinks again says it
          // twice, which is what is happening.
          thinkingSaid_ = true;
          if (speech_.available()) speech_.Say(i18n::Text(Str::kSayThinking), false);
        }
      } else if (const auto* usage = std::get_if<agent::UsageChanged>(&event)) {
        // Overwritten, not added to: it is the session's running total, so
        // each report is the whole answer.
        details_.usage = usage->usage;
        details_.haveUsage = true;
      } else if (const auto* asked =
                     std::get_if<agent::QuestionByPrompt>(&event)) {
        questionsByPrompt_.push_back(*asked);
      } else if (std::holds_alternative<agent::TurnStarted>(event)) {
        // A first Esc said before a turn is not a question about after it.
        stopArmed_ = false;
        // A turn of our own is already busy_: SendText said all there is.
        if (!busy_ && !ended_) OnTurnStartedByAgent();
      } else if (const auto* ended = std::get_if<agent::TurnEnded>(&event)) {
        stopArmed_ = false;
        if (ended->more) {
          OnTurnHandedOn();
        } else {
          OnTurnEnded();
        }
      } else if (const auto* moved =
                     std::get_if<agent::BackgroundMoved>(&event)) {
        // The second half of Ctrl+B's answer, after "presúvam".  Queued: it
        // follows the key's own sentence rather than cutting it off.
        if (speech_.available()) {
          speech_.Say(i18n::Text(moved->moved ? Str::kBackgroundMoved
                                              : Str::kBackgroundNothingYet),
                      false);
        }
      } else if (const auto* changed =
                     std::get_if<agent::BackgroundTasksChanged>(&event)) {
        tasks_ = changed->tasks;
        if (tasksDialog_) tasksDialog_->SetTasks(tasks_);
        // One stopped from Ctrl+T is said by name when it leaves the list.
        // The reader is in the dialog, whose focus did not move, so the
        // sentence is heard; queued, because it came on its own (invariant 7).
        for (auto it = stoppingTasks_.begin(); it != stoppingTasks_.end();) {
          const bool gone = std::none_of(
              tasks_.begin(), tasks_.end(),
              [&it](const agent::BackgroundTask& task) {
                return task.id == it->first;
              });
          if (!gone) {
            ++it;
            continue;
          }
          // With the dialog in front the frame is not, and InForeground says
          // no -- measured, the sentence went unsaid.
          const bool dialogInFront =
              tasksDialog_ != nullptr &&
              GetForegroundWindow() == tasksDialog_->handle();
          if ((InForeground() || dialogInFront) && speech_.available()) {
            speech_.Say(i18n::Format(Str::kTaskStopped, {it->second}), false);
          }
          it = stoppingTasks_.erase(it);
        }
        // Nothing left for a second Esc to stop.
        if (tasks_.empty()) stopArmed_ = false;
        if (stoppingAll_ && tasks_.empty()) {
          stoppingAll_ = false;
          SetStatus(L"");
          // It arrived on its own, after the key: queued (invariant 7).
          if (InForeground() && speech_.available()) {
            speech_.Say(i18n::Text(Str::kTasksStopped), false);
          } else {
            signals::TurnEnded(Behind());
          }
        } else {
          SetStatus(status_);
        }
      } else if (std::holds_alternative<agent::SignInRequired>(event)) {
        // The sentence itself is the block, said by AnnounceProgress.  In a
        // turn the bar keeps "pracujem" until it ends; outside one -- Codex
        // knows before the first prompt -- it is the bar's answer now.
        signInRequired_ = true;
        if (!busy_ && !ended_) {
          SetStatus(i18n::Text(Str::kStatusSignInRequired));
        }
        // Offered once, and only by an agent that can be signed in from here;
        // the others are left with the sentence and the bar.
        if (backend_->capabilities().signIn && !signInOffered_ && !ended_ &&
            signInDialog_ == nullptr) {
          if (busy_) {
            offerSignInAfterTurn_ = true;
          } else {
            signInOffered_ = true;
            PostMessageW(host_, kMsgOfferSignIn, 0, 0);
          }
        }
      } else if (const auto* prompt = std::get_if<agent::SignInPrompt>(&event)) {
        if (signInDialog_) SaySignInChange(signInDialog_->ShowPrompt(*prompt), false);
      } else if (const auto* done = std::get_if<agent::SignInFinished>(&event)) {
        if (done->signedIn) {
          signInRequired_ = false;
          if (!busy_ && !ended_) SetStatus(L"");
        }
        if (signInDialog_) {
          SaySignInChange(signInDialog_->ShowFinished(*done), true);
        }
      } else if (std::holds_alternative<agent::SessionEnded>(event)) {
        // Nothing of the process outlives it (invariant 10).
        tasks_.clear();
        OnSessionEnded();
      } else if (const auto* limit =
                     std::get_if<agent::RateLimitChanged>(&event)) {
        const std::wstring said = ShowRateLimit(*limit);
        if (limitAsked_) {
          limitAsked_ = false;
          Announce(said.empty() ? i18n::Text(Str::kLimitUnavailable) : said);
        }
      } else if (std::holds_alternative<agent::RateLimitUnavailable>(event)) {
        // The field keeps what it had: a refusal is no news about the limit.
        if (limitAsked_) {
          limitAsked_ = false;
          Announce(i18n::Text(Str::kLimitUnavailable));
        }
      } else if (const auto* changed = std::get_if<agent::ModeChanged>(&event)) {
        mode = changed->id;
      }
    }
  }
  if (mode) FollowPermissionMode(*mode);
  // No event of its own: the port only answers what the stage is now, and
  // Codex also moves it from its thread settings.
  if (backend_->effort() != effortShown_) RefreshModelField();

  if (model_.blocks().size() != blocksBefore) bookmarks_.Set(0, reading);

  // A prompt marked before its echo got its anchor in this drain, or the
  // conversation changed under the pane.  Either is still the consequence of
  // a mark the reader made, so the file follows (claude-gui-lkk.7.12).  Said
  // without interrupting: nobody pressed a key for this.
  FollowConversation();
  std::wstring file;
  if (!SaveBookmarks(&file) && speech_.available()) {
    speech_.Say(i18n::Format(Str::kBookmarksNotSaved, {file}), false);
  }
}

void SessionPane::OnTurnStartedByAgent() {
  // What SendText does for a turn of the reader's, for one nobody here sent:
  // without it Ctrl+Enter went through into the middle of it, Esc said
  // nothing was running, and the bar answered "is it working" with no.
  busy_ = true;
  interrupted_ = false;
  thinkingSaid_ = false;
  spokeThisTurn_ = false;
  signInRequired_ = false;
  SetStatus(i18n::Text(Str::kWorking));
  // Not said yet: the turn may turn out to be empty (agentTurnEmpty_).  The
  // bar says it at once, because that answers "is it working" either way.
  agentTurnEmpty_ = true;
}

void SessionPane::OnAgentTurnContent() {
  agentTurnEmpty_ = false;
  // Said, or the first thing heard is the answer and then "hotovo" -- which,
  // right after an interruption, sounded as if it had not taken.  It came on
  // its own, so it queues (invariant 7) and follows invariant 11 like the
  // rest of the turn.  Spoken counts as spoken: the end is then a word, not
  // a beep that would cut across this one in NVDA's queue.
  if (WantsProgressSpeech() && speech_.available()) {
    speech_.Say(i18n::Text(Str::kSayAgentStarted), false);
    spokeThisTurn_ = true;
  }
}

void SessionPane::OnTurnHandedOn() {
  // Not an end: the reader's next prompt runs now, so "hotovo" and its sound
  // would be a lie, and busy_ stays.  Only an Esc gets its answer, and that
  // answer says why the agent is still working after it.
  if (!interrupted_) return;
  interrupted_ = false;
  if (InForeground() && speech_.available()) {
    speech_.Say(i18n::Text(Str::kSayInterruptedMore), false);
  }
}

void SessionPane::OnTurnEnded() {
  CloseInterruptQuestion();
  busy_ = false;
  // Empty, not "done".  Done says nothing a reader can use -- what was done,
  // and when?  The field is there to answer "is it working right now", and the
  // answer to that, once the turn is over, is nothing.
  //
  // Only here, in SendText and in OnTurnStartedByAgent.  The start of a turn
  // must never clear it: TurnStarted comes for every turn, and clearing the
  // field there once wiped out the "pracujem" that Send had just written, so
  // the bar stayed blank for the whole turn.
  SetStatus(signInRequired_ ? i18n::Text(Str::kStatusSignInRequired) : L"");
  // An empty turn the agent began by itself ends as it began, unheard: its
  // notification was answered in the turn before, which has had its "hotovo".
  // One the reader stopped is not empty to them -- Esc was said, so is this.
  const bool empty = agentTurnEmpty_;
  agentTurnEmpty_ = false;
  if (empty && !interrupted_) return;
  // A turn that ended on a question waiting for the next prompt ends in the
  // dialog for it, and the dialog is what is heard -- its caption and the
  // question.  "hotovo" first would be cut off by the focus moving to it
  // (invariant 6, nothing is said behind a dialog).  A turn the reader
  // stopped does not get one: Esc means they are done with it.
  if (!questionsByPrompt_.empty() && !interrupted_) {
    PostMessageW(host_, kMsgQuestionByPrompt, 0, 0);
    return;
  }
  questionsByPrompt_.clear();
  // The same for a turn that found the agent signed out: the question is
  // heard, and "hotovo" before it would not be.  One the reader stopped loses
  // the offer, and the next report makes it again.
  const bool offer = offerSignInAfterTurn_ && !interrupted_ && !ended_;
  offerSignInAfterTurn_ = false;
  if (offer) {
    signInOffered_ = true;
    PostMessageW(host_, kMsgOfferSignIn, 0, 0);
    return;
  }
  // A turn the reader stopped by hand ends differently from one that
  // finished, and the difference has to be audible: "prerušujem" answers the
  // key, this answers the turn, and without it a turn that stopped sounds like
  // one that never got the request.  It arrived on its own, so it queues
  // rather than cutting in -- invariant 7.
  //
  // Whatever the turn had already said stays said.  It arrived before Esc did,
  // and unsaying it is not on offer anyway -- see invariant 7 on why nothing
  // that came on its own may cut into the queue.
  //
  // Behind the window it is a sound, like any other end of a turn -- see
  // SignalTurnEnd for why speech does not carry across to a background window
  // at all.
  if (interrupted_) {
    interrupted_ = false;
    if (InForeground() && speech_.available()) {
      speech_.Say(i18n::Text(Str::kSayInterrupted), false);
    } else {
      signals::TurnEnded(Behind());
    }
  } else {
    SignalTurnEnd();
  }
}

void SessionPane::OnSessionEnded() {
  CloseInterruptQuestion();
  ended_ = true;
  // A turn the process died in gets no TurnEnded; it is over all the same,
  // and nothing it was waiting for will come.
  busy_ = false;
  interrupted_ = false;
  agentTurnEmpty_ = false;
  questionsByPrompt_.clear();
  // Not cleared like the end of a turn.  An empty field says "nothing is
  // running, ask away", and here the second half is no longer true.
  SetStatus(i18n::Text(Str::kStatusAgentEnded));
  // The first line of the block, queued -- it arrived on its own (invariant
  // 7) -- and in the foreground whatever the caret is doing.  Invariant 11
  // keeps progress quiet for a reader who is reading elsewhere, but this is
  // not progress: it is the one fact that changes what every key does next,
  // and nothing later would say it.  The CLI's own words stay in the block,
  // where they can be read line by line; spoken, a stack trace is noise.
  // Behind the window it is a tone of its own, not the end of a turn: what
  // the reader comes back to is a session that will not answer.
  const std::vector<model::Block>& blocks = model_.blocks();
  if (InForeground() && speech_.available() && !blocks.empty() &&
      blocks.back().kind == model::BlockKind::SessionEnded) {
    speech_.Say(blocks.back().summary, false);
  } else {
    signals::AgentEnded(Behind());
  }
}

void SessionPane::SignalWaiting() const {
  // Nothing to do when the window is in front: the box takes the focus and
  // NVDA reads it, which is the whole of the notification.
  if (InForeground()) return;
  const HWND top = host_ ? GetAncestor(host_, GA_ROOT) : nullptr;
  if (top == nullptr) return;

  // Measured 2026-09-05, and it corrected the assumption this was filed under:
  // Windows does NOT let a background process take the foreground, so the box
  // does not interrupt anyone -- it just stands there.  Nothing said so, and
  // the reader came back on their own a minute later to a stopped turn.  The
  // turn cannot go on without an answer, so being told is not a courtesy here.
  FLASHWINFO flash = {};
  flash.cbSize = sizeof(flash);
  flash.hwnd = top;
  // Until the window comes to the front -- and it can only come to the front
  // to be answered.  A fixed count would stop while the question still stands.
  flash.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
  FlashWindowEx(&flash);

  // The flash is the half a sighted user gets; this is the other half, and for
  // this application it is the important one.  Speech is not on offer -- see
  // invariant 11: on a background window it is cancelled by the reader's next
  // keystroke and never arrives.
  //
  // Our own tone, repeated until the window comes back: Notification.Default
  // was tried first and, reported from use, was neither heard nor told apart
  // from the rest of the system's sounds (claude-gui-lkk.75).
  signals::Waiting(top);
}

LRESULT SessionPane::OnPermission(LPARAM pointer) {
  CloseInterruptQuestion();
  PendingPermission* pending = reinterpret_cast<PendingPermission*>(pointer);

  // Before the box goes up, not after: the call below does not return until
  // there is an answer.
  SignalWaiting();

  // A plan put up for approval asks for a mode and maybe words, not a yes
  // (claude-gui-lkk.43).  The pane knows it only by the modes it comes with.
  if (!pending->request->modesAfter.empty()) {
    AskPlanApproval(host_, *pending->request, backend_->capabilities().modes,
                    &pending->answer);
    signals::StopRepeating();
    // Sent back, the turn ends and what to change is the next prompt
    // (claude-gui-lkk.67), so that is where the reader goes.  Nothing said of
    // our own: behind a dialog just closed NVDA cuts it off (invariant 6), and
    // the field it lands in is the answer.
    if (pending->answer.verdict == agent::Verdict::Deny) FocusPrompt();
    return 0;
  }
  pending->answer.verdict = AskPermission(host_, *pending->request);
  signals::StopRepeating();
  // No message: what the model is told on a denial is the adapter's to say
  // (proto::kDeniedInstruction for Claude).
  return 0;
}

LRESULT SessionPane::OnQuestion(LPARAM pointer) {
  CloseInterruptQuestion();
  PendingQuestion* pending = reinterpret_cast<PendingQuestion*>(pointer);

  // The model asking the reader something, which is not a permission however
  // it travelled -- telling the two apart is the adapter's business
  // (invariant 12).  Until that was done a question with three options was
  // offered with Yes and No and the answer was lost.
  SignalWaiting();

  pending->answer.declined =
      !AskQuestions(host_, pending->request->questions, pending->request->by,
                    &pending->answer.chosen);
  signals::StopRepeating();
  return 0;
}

LRESULT SessionPane::OnForm(LPARAM pointer) {
  CloseInterruptQuestion();
  PendingForm* pending = reinterpret_cast<PendingForm*>(pointer);
  SignalWaiting();
  pending->answer = FillForm(host_, *pending->request);
  signals::StopRepeating();
  return 0;
}

bool SessionPane::Following() const {
  // Is the reader reading, or just listening?
  //
  // "Caret at the end" alone does not decide it.  Once a turn has happened the
  // caret sits where we left it, just before that answer -- never at the end
  // -- so a reader who only listens and never touches the transcript would
  // look like somebody who wandered off.  So the test is: at the end, OR
  // exactly where Send left it last time and therefore untouched.  Anything
  // else means they moved it themselves, and then the place is theirs.
  //
  // anchor_ is carried through every edit (see Apply), so this stays true for
  // the whole of a turn that the reader is only listening to.  It is also
  // where "at the end" is kept alive: standing at the end survives no append
  // on its own, so Apply adopts the caret as the anchor while it is still
  // there.  The end test below is what covers the moment before that -- a
  // Ctrl+End with no edit in between.
  if (transcript_ == nullptr) return true;
  const size_t caret = CaretOffset(transcript_);
  return !HasSelection(transcript_) &&
         (caret >= model_.Text().size() || caret == anchor_);
}

bool SessionPane::InForeground() const {
  // A session behind another one is as much out of sight as a window behind
  // another application.
  if (host_ == nullptr || !active_) return false;
  const HWND top = GetAncestor(host_, GA_ROOT);
  return top != nullptr && GetForegroundWindow() == top;
}

HWND SessionPane::Behind() const {
  if (InForeground() || host_ == nullptr) return nullptr;
  return GetAncestor(host_, GA_ROOT);
}

bool SessionPane::WantsProgressSpeech() const {
  // Three states, and only the third one is spoken to.
  //
  // 1. The window is not in front.  Whatever the reader is doing, it is not
  //    this, and our sentences would land in the middle of it.  Invariant 7
  //    forbids cutting into NVDA's queue; filling that queue with text nobody
  //    asked for is the same offence from the other side.
  // 2. The window is in front, the focus is in the transcript, and the caret
  //    is somewhere the reader put it.  They are reading an older passage,
  //    arrowing line by line, and NVDA is already speaking those lines -- our
  //    running commentary interleaves with them into nonsense.
  // 3. The focus is in the prompt, or the caret is following the end.  Then
  //    the reader is waiting for exactly this.  Unchanged.
  //
  // Nothing is owed for what was not said.  It stands in the transcript and
  // t/r/a/E and Ctrl+0 lead to it -- that is the thing a terminal does not
  // have, and the reason this is not the same case as the interrupt that
  // needed a second sentence because it left nothing behind.
  if (!InForeground()) return false;
  if (GetFocus() != transcript_) return true;
  return Following();
}

void SessionPane::AnnounceProgress(size_t firstNewId) {
  // What the turn is doing, while it does it, in the order it does it.
  //
  // The tool calls alone were not enough, and reading the answer whole at the
  // end was wrong.  A turn that says "first tool", calls Bash, says "second
  // tool" and calls Bash again was heard as two bare "Bash: echo ..." lines
  // with the sentences that explained them arriving afterwards, out of order
  // and detached from what they introduced.  That is precisely what the
  // terminal does better, and it does it by showing each piece where it
  // happened.  Reported from use.
  //
  // So all three speaking kinds go out here, as they arrive: the assistant's
  // text whole -- it is the answer, and between two tools it is one sentence
  // -- the tool call as its summary line ("Bash: git status"), and the tool
  // result as its summary too.  The result's summary is a whole one-line
  // output or else just its size ("výstup (12 riadkov)"), so a tool that
  // printed a thousand lines costs one short sentence, not a thousand.
  //
  // Thinking is still not read: it is dozens of records a turn and it is not
  // addressed to the reader.  "Premýšľam" stands in for the lot.
  //
  // Queued, never interrupting.  This arrived on its own -- invariant 7.
  for (const model::Block& block : model_.blocks()) {
    if (block.id < firstNewId) continue;
    const std::wstring* said = nullptr;
    switch (block.kind) {
      case model::BlockKind::AssistantText:
      case model::BlockKind::SignInRequired: said = &block.body; break;
      case model::BlockKind::ToolUse:
      case model::BlockKind::ToolResult: said = &block.summary; break;
      default: break;
    }
    if (said == nullptr || said->empty()) continue;
    thinkingSaid_ = false;
    spokeThisTurn_ = true;
    // With the speaker's name in front, exactly as the transcript writes it.
    // Read aloud, "Nástroj 1." and "Bash: echo ..." are two sentences in the
    // same voice with nothing to tell them apart; "claude: Nástroj 1." says
    // which of them the model actually said.  Empty for the mechanism kinds --
    // a tool summary already names itself.
    if (speech_.available()) {
      speech_.Say(model_.SpeakerPrefix(block) + *said, false);
    }
  }
}

void SessionPane::SignalTurnEnd() {
  // The answer is not read here any more -- AnnounceProgress already said it,
  // in its place among the tools.  What is left is the one thing the reader
  // still cannot know: that nothing more is coming.
  //
  // It used to be knowable without being said, because the answer arrived only
  // at the end: hearing it meant the turn was over.  Once the text is spoken
  // as it arrives, that sign is gone, and a turn that ends on a sentence
  // sounds exactly like a turn that is about to say another one.
  //
  // Behind another window it is a sound and never a sentence.  Not because
  // the end of a turn does not matter there -- it is precisely what somebody
  // who switched away is waiting for -- but because speech does not survive
  // the trip.  Whoever is writing a mail meanwhile cancels our sentence with
  // the first key they press: NVDA drops its queue when typing starts, and
  // "hotovo" dies in the middle.  A sound is not in that queue and is not
  // cancelled by anything.
  //
  if (!InForeground()) {
    signals::TurnEnded(Behind());
    return;
  }
  // A word and not a beep, when anything was said.  MessageBeep plays at once
  // while the speech it belongs after is still in NVDA's queue, so the "done"
  // would land in the middle of the answer -- and a queued beep is not on
  // offer, NVDA speaks text.  It queues, like everything that arrived on its
  // own -- invariant 7.  And then the tone after all, once NVDA has said it:
  // the word is easy to lose at the tail of a long answer, the tone is the
  // same one heard behind the window (asked for from use, lkk.75).
  if (spokeThisTurn_ && speech_.available()) {
    speech_.SayThen(i18n::Text(Str::kSayDone), [] { signals::TurnEnded(); });
    return;
  }
  // Nothing was said all turn -- it did no tool and produced no text -- or
  // there is no screen reader listening.  A sound is then the only way to know
  // the turn is over without going to look, and nothing is queued for it to
  // cut across.  The same tone as behind the window: it is the same event.
  // The asterisk it used to be is left to Announce, which means by it "the
  // key worked, there is just no voice".
  signals::TurnEnded();
}

bool SessionPane::Navigate(wchar_t key) {
  // A capital letter means backwards.  Reading the case rather than asking for
  // the shift state is what makes this work on any layout: by the time a
  // character arrives, the system has already applied the keyboard.
  const bool backwards = key >= L'A' && key <= L'Z';
  const wchar_t lower =
      backwards ? static_cast<wchar_t>(key - L'A' + L'a') : key;
  // K and L as in NVDA, where K is a link and L a list (claude-gui-lkk.106).
  if (lower == L'k') {
    GoToLink(backwards);
    return true;
  }
  if (lower == L'l') {
    GoToList(backwards);
    return true;
  }
  if (lower == L'i') {
    GoToListItem(backwards);
    return true;
  }
  if (lower == L't') {
    GoToTable(backwards);
    return true;
  }
  // H as in NVDA (claude-gui-lkk.107); the digits come as keys, HeadingLevel.
  if (lower == L'h') {
    GoToHeading(0, backwards);
    return true;
  }

  model::Transcript::BlockPredicate match;
  std::wstring what;
  auto ofKind = [&match, &what](model::BlockKind kind) {
    match = [kind](const model::Block& block) { return block.kind == kind; };
    what = model::KindLabel(kind);
  };
  switch (lower) {
    // O and not T, NVDA's table key, which a reader tries in a table first
    // (claude-gui-lkk.105).  In NVDA O is an embedded object; there are none.
    case L'o': ofKind(model::BlockKind::ToolUse); break;
    case L'r': ofKind(model::BlockKind::ToolResult); break;
    case L'p': ofKind(model::BlockKind::UserPrompt); break;
    case L'a': ofKind(model::BlockKind::AssistantText); break;
    // M for "mind", Slovak "myslenie": K went to links as in NVDA.
    case L'm': ofKind(model::BlockKind::Thinking); break;
    case L'b':
      // Any block: the transcript in the order it arrived, without first
      // having to pick what to look for.
      match = [](const model::Block&) { return true; };
      what = i18n::Text(Str::kBlock);
      break;
    case L'e':
    // '!' stays as a silent alias forwards: it is one case in this switch, it
    // is already in the fingers, and dropping it would gain nothing.  It is
    // not documented any more, because it cannot go backwards -- there is no
    // capital '!' -- and on the Slovak layout it is not on Shift+1 at all.
    // On the US layout Shift+1 is now the previous level-one heading, whose
    // '!' TranscriptProc takes out of the queue (claude-gui-lkk.107).
    case L'!':
      // Not a kind: trouble is either a denied tool or a tool result the CLI
      // marked as an error, and the stream has no one type for the two.
      match = [](const model::Block& block) {
        return block.isError ||
               block.kind == model::BlockKind::PermissionDenied;
      };
      what = i18n::Text(Str::kError);
      break;
    default:
      return false;
  }

  const size_t caret = CaretOffset(transcript_);
  const std::optional<size_t> found = backwards
                                          ? model_.PreviousWhere(caret, match)
                                          : model_.NextWhere(caret, match);
  if (!found.has_value()) {
    Announce(i18n::Format(
        backwards ? Str::kNoPreviousMatch : Str::kNoNextMatch, {what}));
    return true;
  }
  GoToBlock(*found);
  return true;
}

void SessionPane::SetBookmark(size_t slot) {
  if (slot >= model::Bookmarks::kSlots) return;
  if (slot == 0) {
    Announce(i18n::Text(Str::kBookmarkZeroIsAuto));
    return;
  }
  const model::Mark mark = model::MarkAt(model_, CaretOffset(transcript_));
  if (!mark.set) {
    Announce(i18n::Text(Str::kTranscriptEmpty));
    return;
  }
  // Before the mark goes in, so that its block is filed under the
  // conversation it is in.  The slot forgets the file a mark it held came
  // from: this one goes where its block is.
  FollowConversation();
  bookmarks_.Set(slot, mark);
  slotConversation_[slot].clear();
  // A prompt of this session has no anchor until the CLI echoes it, which
  // may be after this key; the drain that brings the echo writes the file
  // then.  Any other block without one never gets it -- SessionEnded,
  // Interrupted, a prompt the adapter carried out itself -- and the reader is
  // told that this mark ends with the window.
  const std::optional<size_t> index = model_.IndexOfId(mark.blockId);
  const bool echoComing =
      index.has_value() &&
      model_.blocks()[*index].kind == model::BlockKind::UserPrompt &&
      !model_.blocks()[*index].neverAnchored;
  const bool kept = !bookmarkFolder_.empty() && backend_ &&
                    backend_->capabilities().resume &&
                    (model::CanPersist(model_, mark) || echoComing);
  std::wstring file;
  const bool saved = SaveBookmarks(&file);
  // The slot number and the line, in that order.  The number alone leaves the
  // reader wondering what they just marked; the line alone leaves them
  // wondering whether the key arrived.
  std::wstring said = i18n::Format(
      kept && saved ? Str::kBookmarkSet : Str::kBookmarkSetUntilClose,
      {std::to_wstring(slot), model_.LineAt(CaretOffset(transcript_))});
  if (!saved) {
    said += L"; " + i18n::Format(Str::kBookmarksNotSaved, {file});
  }
  Announce(said);
}

void SessionPane::GoToBookmark(size_t slot) {
  if (slot >= model::Bookmarks::kSlots) return;
  FollowConversation();
  model::Mark mark = bookmarks_.Get(slot);
  if (!mark.set) {
    // Slot 0 is empty until something arrives while you are reading, which is
    // the only situation it is for -- so it says something different.
    Announce(slot == 0 ? std::wstring(i18n::Text(Str::kNothingNewSince))
                       : i18n::Format(Str::kBookmarkEmpty,
                                      {std::to_wstring(slot)}));
    return;
  }
  // A mark read from disk names its block by anchor, and finds it only now.
  // Kept bound, so that the next jump does not look again.  Not found is said
  // as such: landing somewhere near would be a mark that quietly slid.
  if (!model::Bind(model_, mark)) {
    Announce(i18n::Format(Str::kBookmarkGone, {std::to_wstring(slot)}));
    return;
  }
  bookmarks_.Set(slot, mark);
  // Expanded the way a search expands its hit, and through Apply for the same
  // reason (invariant 3).  The line said is the marked one, and the heading
  // above it says the block is open to anyone who reads up.
  if (const std::optional<size_t> index = model::BlockToExpand(model_, mark)) {
    Apply(model_.SetCollapsed(*index, false));
  }
  const std::optional<size_t> offset = model::OffsetOf(model_, mark);
  if (!offset.has_value()) {
    Announce(i18n::Format(Str::kBookmarkGone, {std::to_wstring(slot)}));
    return;
  }
  // The block is there but reads differently where the mark was: the start
  // of the block is the one place still known to be right, and the reader is
  // told why the caret is there and not on their line.
  if (model::LineChanged(model_, mark, *offset)) {
    const size_t start = model_.blocks()[*model_.IndexOfId(mark.blockId)].start;
    PutCaret(transcript_, start);
    Announce(i18n::Format(Str::kBookmarkLineChanged,
                          {std::to_wstring(slot), model_.LineAt(start)}));
    return;
  }
  GoToOffset(*offset);
}

std::wstring SessionPane::BookmarkFile(const std::string& conversation) const {
  if (bookmarkFolder_.empty() || !backend_ ||
      !backend_->capabilities().resume || conversation.empty()) {
    return {};
  }
  // The id becomes a file name.  Both CLIs make theirs of letters, digits and
  // dashes; anything else is refused rather than escaped, so that no id can
  // reach outside the folder.
  for (const char c : conversation) {
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') || c == '-' || c == '_';
    if (!plain) return {};
  }
  return bookmarkFolder_ + L"\\" + model::Utf16FromUtf8(conversation) +
         L".txt";
}

void SessionPane::FollowConversation() {
  if (!backend_) return;
  const std::string id = backend_->conversationId();
  conversation_ = id;
  // Codex has none before thread/start; what got an anchor until then is
  // filed under the first id that comes.
  if (id.empty()) return;
  for (const model::Block& block : model_.blocks()) {
    if (!block.sourceId.empty()) blockConversation_.emplace(block.id, id);
  }
  if (bookmarksSaved_.count(id) != 0) return;
  bookmarksSaved_[id];
  const std::wstring file = BookmarkFile(id);
  std::string bytes;
  if (file.empty() || !win::ReadFileBytes(file, &bytes)) return;
  // Into the empty slots only: a mark made in this window is newer than
  // anything the file can hold -- one from before /clear, or one made before
  // Codex said the id.
  const model::Bookmarks read = model::ParseBookmarks(bytes);
  for (size_t slot = 1; slot < model::Bookmarks::kSlots; ++slot) {
    if (read.Get(slot).set && !bookmarks_.Get(slot).set) {
      bookmarks_.Set(slot, read.Get(slot));
      slotConversation_[slot] = id;
    }
  }
  bookmarksSaved_[id] = bytes;
}

std::string SessionPane::ConversationOf(size_t slot) const {
  const model::Mark& mark = bookmarks_.Get(slot);
  if (!mark.set) return {};
  if (mark.blockId != model::kUnbound) {
    const auto found = blockConversation_.find(mark.blockId);
    if (found != blockConversation_.end()) return found->second;
  }
  return slotConversation_[slot];
}

bool SessionPane::SaveBookmarks(std::wstring* file) {
  if (bookmarkFolder_.empty() || !backend_ ||
      !backend_->capabilities().resume) {
    return true;
  }
  // Every file this pane has read or written, and every conversation a mark
  // is in now: a slot set again in another conversation leaves the old file
  // with one line too many otherwise.
  std::vector<std::string> conversations;
  for (const auto& [conversation, saved] : bookmarksSaved_) {
    conversations.push_back(conversation);
  }
  for (size_t slot = 1; slot < model::Bookmarks::kSlots; ++slot) {
    const std::string conversation = ConversationOf(slot);
    if (!conversation.empty() && bookmarksSaved_.count(conversation) == 0) {
      conversations.push_back(conversation);
    }
  }
  bool ok = true;
  for (const std::string& conversation : conversations) {
    const std::wstring path = BookmarkFile(conversation);
    if (path.empty()) continue;
    model::Bookmarks own;
    for (size_t slot = 1; slot < model::Bookmarks::kSlots; ++slot) {
      if (ConversationOf(slot) == conversation) {
        own.Set(slot, bookmarks_.Get(slot));
      }
    }
    const std::string text = model::SerializeBookmarks(own, model_);
    std::string& saved = bookmarksSaved_[conversation];
    if (text == saved) continue;
    // Taken as written even when it fails: otherwise every drain after it
    // would try again and say so again.  The next change of a mark tries anew.
    saved = text;
    std::wstring error;
    if (!win::CreateFolders(bookmarkFolder_) ||
        !win::WriteFileBytes(path, text, &error)) {
      *file = path;
      ok = false;
    }
  }
  return ok;
}

void SessionPane::GoToOffset(size_t offset) {
  PutCaret(transcript_, offset);
  Announce(model_.LineAt(offset));
}

void SessionPane::GoToBlock(size_t index) {
  const std::vector<model::Block>& blocks = model_.blocks();
  if (index >= blocks.size()) return;
  // anchor_ is deliberately left alone, here and in GoToOffset.  It records
  // where Send() put the caret, and its whole purpose is to tell "nobody has
  // touched this" from "the reader is reading".  A jump is the reader reading,
  // so from here on the caret is theirs and the next prompt must not drag it
  // to the end.
  GoToOffset(blocks[index].start);
}

void SessionPane::Announce(const std::wstring& text) {
  // Interrupting is right here: the reader pressed a key and wants the answer
  // to that press, not the tail of the previous one.
  if (speech_.available()) {
    speech_.Say(text, true);
    return;
  }
  // MB_ICONASTERISK and not MB_OK.  MB_OK is the Default Beep, which is the
  // sound Windows makes at a key a dialog will not take -- so using it here
  // says the opposite of what happened: the key worked, there was just no
  // voice to say what it did.  Reported from use, and it was the reason a
  // missing DLL read as "this build does not know these keys".
  MessageBeep(MB_ICONASTERISK);
}

void SessionPane::ToggleBlockAtCaret() {
  const std::optional<size_t> index = model_.BlockAt(CaretOffset(transcript_));
  if (!index.has_value()) return;

  if (!model_.blocks()[*index].collapsible) {
    // Nothing behind the summary.  Say the line rather than saying nothing,
    // so a press is never answered with silence.
    Announce(model_.FirstLine(*index));
    return;
  }

  Apply(model_.SetCollapsed(*index, !model_.blocks()[*index].collapsed));

  // To the start of the block, always.  Collapsing can leave the caret past
  // the block's new end, and even when it does not, the line the reader wants
  // after pressing this is the one they acted on.  GoToBlock says which line
  // that now is -- NVDA does not announce a caret it did not move itself,
  // confirmed by trying it, so without that the key answers with silence.
  GoToBlock(*index);
}

void SessionPane::GoToLink(bool backwards) {
  // What is on screen, as for Alt+Enter itself: a collapsed block is not
  // opened to find one (see model/links.h).
  const size_t caret = CaretOffset(transcript_);
  const std::optional<model::Link> link =
      backwards ? model::PreviousLink(model_.Text(), caret)
                : model::NextLink(model_.Text(), caret);
  if (!link.has_value()) {
    Announce(i18n::Format(backwards ? Str::kNoPreviousMatch : Str::kNoNextMatch,
                          {i18n::Text(Str::kLink)}));
    return;
  }
  // anchor_ is left alone, as in GoToBlock: a jump is the reader reading.
  PutCaret(transcript_, link->start);
  // The line and not the address alone: what the model wrote round it is
  // what says which of several pages this one is.
  Announce(model_.LineAt(CaretOffset(transcript_)));
}

void SessionPane::MoveInTable(model::TableMove move) {
  // Found again at every press: the transcript grows under the caret, and a
  // table still streaming gains rows between two presses.
  const std::vector<model::Table> tables = model::FindTables(model_);
  const std::optional<model::CellPosition> from =
      model::CellAt(tables, CaretOffset(transcript_));
  if (!from.has_value()) {
    Announce(i18n::Text(Str::kNotInTable));
    return;
  }
  const std::optional<model::CellPosition> to =
      model::MoveInTable(tables, *from, move);
  if (!to.has_value()) {
    Announce(i18n::Text(Str::kTableEdge));
    return;
  }
  const model::Table& table = tables[to->table];
  const model::TableCell& cell = table.rows[to->row].cells[to->column];
  // anchor_ is left alone, as in GoToBlock: a move is the reader reading.
  PutCaret(transcript_, cell.start);
  const std::wstring content =
      cell.text.empty() ? i18n::Text(Str::kEmptyCell) : cell.text;
  // Numbered from one, the header being the first row, as NVDA counts.
  if (to->column != from->column) {
    const std::wstring& header = table.rows[0].cells[to->column].text;
    const std::wstring number = std::to_wstring(to->column + 1);
    // In the header row the header is the content; said once.
    if (to->row == 0 || header.empty()) {
      Announce(i18n::Format(Str::kTableColumn, {number, content}));
    } else {
      Announce(i18n::Format(Str::kTableColumnHeader, {header, number, content}));
    }
    return;
  }
  Announce(i18n::Format(Str::kTableRow,
                        {std::to_wstring(to->row + 1), content}));
}

void SessionPane::GoToTable(bool backwards) {
  // Found again at every press, as for the cell moves.
  const std::vector<model::Table> tables = model::FindTables(model_);
  const size_t caret = CaretOffset(transcript_);
  const std::optional<size_t> to =
      backwards ? model::PreviousTable(tables, model_.Text(), caret)
                : model::NextTable(tables, caret);
  if (!to.has_value()) {
    Announce(i18n::Format(backwards ? Str::kNoPreviousMatch : Str::kNoNextMatch,
                          {i18n::Text(Str::kTable)}));
    return;
  }
  const model::Table& table = tables[*to];
  // anchor_ is left alone, as in GoToBlock: a jump is the reader reading.
  // Onto the first cell and not the line: that is where Ctrl+Alt+arrows go
  // on from, and the line of a table that opens a body begins with the
  // speaker's name.
  PutCaret(transcript_, table.rows[0].cells[0].start);
  // The header row counts, as NVDA counts it.
  Announce(i18n::Format(
      Str::kTableEntered,
      {i18n::Count(i18n::Plural::kTableRows,
                   static_cast<long long>(table.rows.size())),
       i18n::Count(i18n::Plural::kTableColumns,
                   static_cast<long long>(table.rows[0].cells.size())),
       model_.LineAt(CaretOffset(transcript_))}));
}

void SessionPane::GoToList(bool backwards) {
  // Found again at every press, as for the items.
  const std::vector<model::List> lists = model::FindLists(model_);
  const size_t caret = CaretOffset(transcript_);
  const std::optional<size_t> to =
      backwards ? model::PreviousList(lists, model_.Text(), caret)
                : model::NextList(lists, caret);
  if (!to.has_value()) {
    Announce(i18n::Format(backwards ? Str::kNoPreviousMatch : Str::kNoNextMatch,
                          {i18n::Text(Str::kList)}));
    return;
  }
  // anchor_ is left alone, as in GoToBlock: a jump is the reader reading.
  // Onto the marker, where I puts the caret, so that I goes on from there.
  PutCaret(transcript_, lists[*to].items[0].marker);
  // The size every time, as NVDA says it on coming into a list.
  Announce(i18n::Format(
      Str::kListEntered,
      {i18n::Count(i18n::Plural::kListItems,
                   static_cast<long long>(lists[*to].items.size())),
       model_.LineAt(CaretOffset(transcript_))}));
}

void SessionPane::GoToHeading(size_t level, bool backwards) {
  // Found again at every press, as lists are: an answer still streaming
  // gains headings between two presses.
  const std::vector<model::Heading> headings = model::FindHeadings(model_);
  const size_t caret = CaretOffset(transcript_);
  const std::optional<size_t> to =
      backwards ? model::PreviousHeading(headings, model_.Text(), caret, level)
                : model::NextHeading(headings, caret, level);
  if (!to.has_value()) {
    const std::wstring what =
        level == 0 ? i18n::Text(Str::kHeading)
                   : i18n::Format(Str::kHeadingLevel, {std::to_wstring(level)});
    Announce(i18n::Format(backwards ? Str::kNoPreviousMatch : Str::kNoNextMatch,
                          {what}));
    return;
  }
  // anchor_ is left alone, as in GoToBlock: a jump is the reader reading.
  PutCaret(transcript_, headings[*to].line);
  // The level every time, as NVDA says it: H alone does not tell it.
  Announce(i18n::Format(
      Str::kHeadingEntered,
      {std::to_wstring(headings[*to].level),
       model_.LineAt(CaretOffset(transcript_))}));
}

void SessionPane::GoToListItem(bool backwards) {
  // Found again at every press, as tables are: a list still streaming gains
  // items between two presses.
  const std::vector<model::List> lists = model::FindLists(model_);
  const size_t caret = CaretOffset(transcript_);
  const std::optional<model::ItemPosition> to =
      backwards ? model::PreviousItem(lists, model_.Text(), caret)
                : model::NextItem(lists, caret);
  if (!to.has_value()) {
    Announce(i18n::Format(backwards ? Str::kNoPreviousMatch : Str::kNoNextMatch,
                          {i18n::Text(Str::kListItem)}));
    return;
  }
  const std::optional<size_t> from = model::ListAt(lists, caret);
  // anchor_ is left alone, as in GoToBlock: a jump is the reader reading.
  PutCaret(transcript_, lists[to->list].items[to->item].marker);
  const std::wstring line = model_.LineAt(CaretOffset(transcript_));
  // NVDA says how long a list is when the caret comes into it, and only
  // then; the item's own line already says "-" or "2.".
  if (from != std::optional<size_t>(to->list)) {
    Announce(i18n::Format(
        Str::kListEntered,
        {i18n::Count(i18n::Plural::kListItems,
                     static_cast<long long>(lists[to->list].items.size())),
         line}));
    return;
  }
  Announce(line);
}

void SessionPane::LeaveContainer(bool toStart) {
  const size_t caret = CaretOffset(transcript_);
  const std::vector<model::Table> tables = model::FindTables(model_);
  const std::optional<model::CellPosition> cell = model::CellAt(tables, caret);
  const std::vector<model::List> lists = model::FindLists(model_);
  const std::optional<size_t> list = model::ListAt(lists, caret);
  if (!cell.has_value() && !list.has_value()) {
    Announce(i18n::Text(Str::kNotInContainer));
    return;
  }
  // The innermost of the two: the one that starts later lies inside the
  // other, as a nested list lies inside its parent.
  size_t start = 0;
  size_t end = 0;
  if (cell.has_value()) {
    start = tables[cell->table].start;
    end = tables[cell->table].end;
  }
  if (list.has_value() && (!cell.has_value() || lists[*list].start > start)) {
    start = lists[*list].start;
    end = lists[*list].end;
  }
  // Past the end is the line after the container's last line: every block
  // ends in a newline, so there is one.
  const size_t target = toStart ? start : end + 1;
  PutCaret(transcript_, std::min(target, model_.Text().size()));
  // A container that ends the transcript leaves the caret on its last, empty
  // line, and an empty sentence is silence (invariant 6).
  const std::wstring line = model_.LineAt(CaretOffset(transcript_));
  Announce(line.empty() ? i18n::Text(Str::kBlankLine) : line);
}

void SessionPane::OpenAtCaret() {
  const size_t caret = CaretOffset(transcript_);
  // What is on screen, so a collapsed block offers what its one line shows.
  if (const std::optional<model::Link> link =
          model::LinkAt(model_.Text(), caret)) {
    if (!ui::OpenLink(link->url)) {
      Announce(i18n::Text(Str::kLinkOpenFailed));
    }
    return;
  }
  // Only a file that is there: the model finds "and/or" too, and a word in
  // prose under the caret is the reader asking for the list, not for a file.
  if (const std::optional<model::FileRef> ref =
          model::FileRefAt(model_.Text(), caret)) {
    const std::wstring path = ExistingFile(ref->path);
    if (!path.empty()) {
      const std::wstring failure = ShowFile(path, ref->line);
      if (!failure.empty()) Announce(failure);
      return;
    }
  }
  const std::optional<size_t> index = model_.BlockAt(caret);
  // The list is of the whole block, folded part included: the address worth
  // opening is usually in the tool output a collapsed block hides.
  std::vector<OpenTarget> targets;
  if (index.has_value()) {
    const std::wstring text = model_.ExpandedText(*index);
    for (const model::Link& link : model::DistinctLinks(text)) {
      targets.push_back({LinkRow(link), [url = link.url] {
                           return ui::OpenLink(url)
                                      ? std::wstring()
                                      : std::wstring(
                                            i18n::Text(Str::kLinkOpenFailed));
                         }});
    }
    // After the links, as the key tries them; each file and line once, by
    // where it is and not by how it was written.
    std::vector<std::pair<std::wstring, size_t>> seen;
    for (const model::FileRef& file : model::DistinctFileRefs(text)) {
      const std::wstring path = ExistingFile(file.path);
      if (path.empty()) continue;
      const std::pair<std::wstring, size_t> where{win::FolderKey(path),
                                                  file.line};
      if (std::find(seen.begin(), seen.end(), where) != seen.end()) continue;
      seen.push_back(where);
      targets.push_back(
          {i18n::Format(Str::kFileRow, {model::FileRefLabel(file)}),
           [this, path, line = file.line] { return ShowFile(path, line); }});
    }
  }
  if (targets.empty()) {
    Announce(i18n::Text(Str::kNothingToOpen));
    return;
  }
  ShowLinks(host_, std::move(targets),
            [this](const std::wstring& text) { Announce(text); });
}

std::wstring SessionPane::ExistingFile(const std::wstring& path) const {
  // Relative to the folder the agent works in, which is where it meant.
  const std::wstring full = win::AbsolutePath(details_.project, path);
  return !full.empty() && win::IsFile(full) ? full : std::wstring();
}

std::wstring SessionPane::ShowFile(const std::wstring& path, size_t line) {
  if (!fileOpener_) return i18n::Format(Str::kFileReadFailed, {path});
  return fileOpener_(path, line);
}

void SessionPane::SetStatus(std::wstring text) {
  status_ = std::move(text);
  // Into the bar and not into the title any more.  The title is announced when
  // the window takes focus and never again, so a turn that ends while you are
  // reading would not have been heard there anyway -- and the bar can be asked
  // at any time with NVDA+End.
  SetField(StatusBar::kTurn, model::TurnStatus(status_, tasks_));
}

void SessionPane::SetField(StatusBar::Field field, const std::wstring& text) {
  fields_[field] = text;
  if (statusBar_) statusBar_->Set(field, text);
}

void SessionPane::SetStatusBar(StatusBar* bar) {
  statusBar_ = bar;
  if (!statusBar_) return;
  // Every field, the empty ones too: an empty field here is a fact about this
  // session, and the previous session's text in it would be a false one.
  for (int field = 0; field < StatusBar::kFieldCount; ++field) {
    statusBar_->Set(static_cast<StatusBar::Field>(field), fields_[field]);
  }
}

void SessionPane::ShowModel(const std::string& model) {
  // Into details_ whether or not there is a bar: the details dialog needs it
  // too, and the bar is optional here.
  details_.model = model::Utf16FromUtf8(model);
  RefreshModelField();
}

std::wstring SessionPane::ModeLabel(const std::wstring& id) const {
  const agent::Mode* mode =
      agent::FindMode(backend_->capabilities(), model::Utf8FromUtf16(id));
  return mode != nullptr ? model::Utf16FromUtf8(mode->label) : id;
}

// What is said when the mode changes, whoever changed it: the name first, so
// "did the key work" is answered at once, then what the mode does.  One
// sentence for the key and for a change the CLI made, so the two never sound
// like different things.
std::wstring SessionPane::ModeSentence(const std::wstring& id) const {
  std::wstring said = i18n::Format(Str::kModeNamed, {ModeLabel(id)});
  const agent::Mode* mode =
      agent::FindMode(backend_->capabilities(), model::Utf8FromUtf16(id));
  if (mode != nullptr && !mode->gloss.empty()) {
    said += L" — " + model::Utf16FromUtf8(mode->gloss);
  }
  return said;
}

void SessionPane::FollowPermissionMode(const std::string& reported) {
  const std::wstring live = model::Utf16FromUtf8(reported);
  if (live.empty() || live == details_.permissionMode) return;
  // A mode appearing where none was known is not a change: that is the
  // handshake answering a session started without --permission-mode.
  const bool changed = !details_.permissionMode.empty();
  details_.permissionMode = live;
  RefreshModelField();
  if (!changed) return;
  // Said, because otherwise the last word on the mode is a wrong one: after a
  // refused Shift+Tab the key already announced the mode that did not happen,
  // and after ExitPlanMode or auto being dropped the reader was last told a
  // mode that is gone.  It came off the stream, so it queues -- invariant 7.
  // In the foreground only, like everything that is not a key's answer
  // (invariant 11); behind the window the bar keeps it.
  //
  // Not gated on the caret following, as the turn's commentary is: this is
  // not commentary but a correction of a fact the reader holds, it is one
  // sentence, and it is rare.
  if (InForeground() && speech_.available()) {
    speech_.Say(ModeSentence(live), false);
  }
}

void SessionPane::RefreshModelField() {
  // Model, effort and permission mode in one field.
  // Every field says what it is.  Read out one after another they are four
  // bare values otherwise, and "claude-opus-5, pokus, 5 h 83 %" is a riddle.
  // A part that is not known yet is left out rather than said empty.
  std::wstring facts;
  if (!details_.model.empty()) facts = i18n::Format(Str::kStatusModel, {details_.model});
  // The stage chosen, not the one in force: Claude cuts it to what the model
  // takes and does not say.  The default is left off like the ordinary mode.
  effortShown_ = backend_->effort();
  if (!effortShown_.empty()) {
    if (!facts.empty()) facts += L", ";
    facts += i18n::Format(Str::kStatusEffort, {model::Utf16FromUtf8(effortShown_)});
  }
  const std::wstring& mode = details_.permissionMode;
  // The ordinary mode is left off: it is the state a reader assumes, and
  // naming it every time would crowd the field that has to be read in one
  // breath.
  const agent::Mode* known =
      agent::FindMode(backend_->capabilities(), model::Utf8FromUtf16(mode));
  if (!mode.empty() && !(known != nullptr && known->ordinary)) {
    if (!facts.empty()) facts += L", ";
    facts += i18n::Format(Str::kModeNamed, {ModeLabel(mode)});
  }
  SetField(StatusBar::kModel, facts);
}

std::wstring SessionPane::ShowRateLimit(const agent::RateLimitChanged& limit) {
  const auto percent = [](double share) {
    return std::to_wstring(static_cast<int>(share * 100 + 0.5)) + L" %";
  };
  // A window by its length, the short way: the field is read in one breath
  // with three others.
  const auto length = [](int minutes) {
    if (minutes > 0 && minutes % (24 * 60) == 0) {
      return i18n::Format(Str::kDurationDays,
                          {std::to_wstring(minutes / (24 * 60))});
    }
    if (minutes > 0 && minutes % 60 == 0) {
      return i18n::Format(Str::kDurationHours, {std::to_wstring(minutes / 60)});
    }
    return i18n::Format(Str::kDurationMinutes, {std::to_wstring(minutes)});
  };
  std::wstring text;
  for (const agent::LimitWindow& window : limit.windows) {
    if (window.used < 0) continue;
    if (!text.empty()) text += L", ";
    text += length(window.minutes) + L" " + percent(window.used);
  }
  // Day and time, not just time: a seven-day window resets on some other day,
  // and "resets at 6:00" would be read as this morning.
  const auto stamp = [](long long resetsAt) {
    const std::time_t when = static_cast<std::time_t>(resetsAt);
    std::tm local = {};
    wchar_t out[32] = {};
    if (localtime_s(&local, &when) == 0) {
      std::wcsftime(out, 32, i18n::Text(Str::kLimitStampFormat), &local);
    }
    return std::wstring(out);
  };
  const long long resetsAt = agent::ResetToSay(limit);
  if (text.empty() && limit.used >= 0) text = percent(limit.used);
  if (resetsAt > 0) {
    const std::wstring when = stamp(resetsAt);
    if (!when.empty()) {
      if (!text.empty()) text += L", ";
      text += i18n::Format(Str::kLimitResets, {when});
    }
  }
  if (const agent::LimitWindow* longer = agent::LongResetToSay(limit)) {
    const std::wstring when = stamp(longer->resetsAt);
    if (!when.empty()) {
      if (!text.empty()) text += L", ";
      text += i18n::Format(Str::kLimitWindowResets,
                           {length(longer->minutes), when});
    }
  }
  // An exhausted limit names the field; otherwise the word "limit" does.
  // Both used to be put in front, so an exhausted limit read
  // "limit limit vyčerpaný".
  if (limit.state == agent::LimitState::Exhausted) {
    const std::wstring state = i18n::Text(Str::kLimitExhausted);
    text = text.empty() ? state : state + L", " + text;
  } else if (!text.empty()) {
    text = i18n::Format(Str::kStatusLimit, {text});
  }
  SetField(StatusBar::kLimit, text);
  return text;
}

void SessionPane::FocusPrompt() const { SetFocus(prompt_); }

void SessionPane::RestoreFocus() const {
  SetFocus(lastFocus_ ? lastFocus_ : prompt_);
}

void SessionPane::Send() {
  // Both refusals say so.  Ctrl+Enter is a chord and a chord can be missed --
  // Enter alone puts a line break in the box and does nothing else -- so a
  // send that answers with silence cannot be told from a key that half
  // arrived.  The text is left in the box in both cases; that is why the
  // wording says what is in the way rather than that something was lost.
  //
  // A running turn is not in the way: the agent takes the prompt into it or
  // runs it next (claude-gui-lkk.14).
  if (ended_) {
    Announce(i18n::Text(Str::kAgentNotRunning));
    return;
  }
  const std::wstring text = GetText(prompt_);
  if (IsBlank(text)) {
    Announce(i18n::Text(Str::kPromptEmpty));
    return;
  }
  std::string clearName;
  if (backend_->capabilities().clearOnlyWhenIdle &&
      (busy_ || !tasks_.empty()) &&
      agent::ParseClearCommand(model::Utf8FromUtf16(text), &clearName)) {
    Announce(i18n::Text(Str::kClearNotNow));
    return;
  }
  SendText(text);
  SetWindowTextW(prompt_, L"");
}

namespace {

// One question is answered with the answer alone, as a person would type it;
// several with each question in front, so the model can tell which answer is
// which.
std::string AnswerText(const std::vector<agent::Question>& questions,
                       const std::vector<std::vector<std::string>>& chosen) {
  std::string answer;
  for (size_t i = 0; i < questions.size() && i < chosen.size(); ++i) {
    std::string picked;
    for (const std::string& label : chosen[i]) {
      if (!picked.empty()) picked += ", ";
      picked += label;
    }
    if (questions.size() == 1) {
      answer = picked;
    } else {
      if (!answer.empty()) answer += "\n";
      answer += questions[i].text + " " + picked;
    }
  }
  return answer;
}

}  // namespace

void SessionPane::OnQuestionByPrompt() {
  std::vector<agent::QuestionByPrompt> asked;
  asked.swap(questionsByPrompt_);
  // A prompt typed in the meantime came first; the question is then
  // answered, or not, by that.
  if (asked.empty() || busy_) return;

  // One dialog for all of them, in the order they were asked.
  std::vector<agent::Question> questions;
  for (const agent::QuestionByPrompt& item : asked) {
    questions.insert(questions.end(), item.questions.begin(),
                     item.questions.end());
  }

  SignalWaiting();
  std::vector<std::vector<std::string>> chosen;
  // Always the conversation's: only its own next prompt can answer one.
  const bool answered = AskQuestions(host_, questions, std::string(), &chosen);
  signals::StopRepeating();

  // The outcome behind each call, the same as the blocking question gets
  // from its adapter -- what was chosen, or "bez odpovede".  Without it a
  // dismissed question read exactly like one still waiting
  // (claude-gui-lkk.44.11).
  std::vector<agent::Event> results;
  size_t next = 0;
  for (const agent::QuestionByPrompt& item : asked) {
    agent::ToolResult result;
    result.callId = item.callId;
    if (answered) {
      const auto first = chosen.begin() + static_cast<ptrdiff_t>(
                                              std::min(next, chosen.size()));
      const auto last =
          chosen.begin() + static_cast<ptrdiff_t>(std::min(
                               next + item.questions.size(), chosen.size()));
      result.text = AnswerText(item.questions, {first, last});
    } else {
      result.text = i18n::Utf8(Str::kNoAnswer);
      result.isError = true;
    }
    next += item.questions.size();
    results.push_back(agent::ToolCallFinished{std::move(result)});
  }
  for (const model::Edit& edit : model_.Append(results)) Apply(edit);

  // Dismissed: nothing is sent.  The prompt box is where an answer of another
  // kind is typed.
  if (!answered) return;
  const std::string answer = AnswerText(questions, chosen);
  if (!answer.empty()) SendText(model::Utf16FromUtf8(answer));
}

void SessionPane::SendText(const std::wstring& text) {
  // Sending moves the caret past the new prompt, so that the answer arrives
  // directly under it -- otherwise you walk through your own prompt to reach
  // the reply.  But it must not do that to somebody who is in the middle of
  // reading something further back; they would lose their place.
  const bool following = Following();
  const std::wstring prompt = model::NormalizeNewlines(text);

  Apply(model_.AppendUserPrompt(prompt));
  if (following) {
    PutCaretAtEnd(transcript_);
    anchor_ = model_.Text().size();
  }

  backend_->SendPrompt(model::Utf8FromUtf16(prompt));
  if (busy_) {
    // The turn's own state stays: an Esc already said is still answered with
    // "prerušené", and what was already spoken was spoken.  Only a turn the
    // agent began by itself is no longer empty -- it now carries a prompt,
    // and its end is heard.
    agentTurnEmpty_ = false;
    Announce(i18n::Text(Str::kSentDuringTurn));
    return;
  }
  interrupted_ = false;
  thinkingSaid_ = false;
  spokeThisTurn_ = false;
  signInRequired_ = false;
  busy_ = true;
  SetStatus(i18n::Text(Str::kWorking));
  // Said as well as written.  The bar is silent until NVDA+End is pressed, and
  // "did that go?" is a question one has right after pressing the key, not one
  // worth a second key.  This answers the key, so it interrupts -- invariant 7
  // allows exactly that, and only that.
  Announce(i18n::Text(Str::kWorking));
}

void SessionPane::Interrupt() {
  if (!busy_ && !tasks_.empty()) {
    if (!backend_->capabilities().stopTask) {
      Announce(i18n::Text(Str::kStopTasksUnsupported));
      return;
    }
    if (!stopArmed_) {
      stopArmed_ = true;
      Announce(i18n::Format(Str::kStopTasksConfirm,
                            {model::BackgroundText(tasks_)}));
      return;
    }
    stopArmed_ = false;
    if (!backend_->StopAllTasks()) {
      Announce(i18n::Text(Str::kRequestFailed));
      return;
    }
    stoppingAll_ = true;
    SetStatus(i18n::Text(Str::kStoppingTasks));
    Announce(i18n::Text(Str::kStoppingTasks));
    return;
  }
  if (!busy_) {
    Announce(i18n::Text(Str::kNothingRunning));
    return;
  }
  // Nie says nothing: the focus coming back is the answer, and NVDA would cut
  // a sentence off anyway (invariant 6).  The turn can end, or a request can
  // come, while the question is up; either closes it as Nie
  // (CloseInterruptQuestion), so a yes here still means a turn is running.
  if (gConfirmInterrupt &&
      !AskYesNo(host_, i18n::Text(Str::kConfirmInterrupt),
                &interruptQuestion_)) {
    return;
  }
  if (!busy_) return;
  if (!backend_->Interrupt()) {
    // The session and the pane disagree about whether a turn is running.  Say
    // so rather than pretending: the reader is about to wait for something to
    // stop that nobody is stopping.
    Announce(i18n::Text(Str::kInterruptFailed));
    return;
  }
  // Not busy_ = false.  The turn ends when the CLI says it does, with a
  // Result like any other turn; until then something is still coming and the
  // status line must not claim otherwise.
  interrupted_ = true;
  SetStatus(i18n::Text(Str::kInterrupting));
  Apply(model_.AppendInterrupted());
  Announce(i18n::Text(Str::kInterrupting));
}

void SessionPane::CloseInterruptQuestion() {
  // EndDialog from outside the dialog is allowed on its own thread: it hides
  // the box and gives the owner back at once, and the modal loop returns
  // IDCANCEL when it next looks.  So a dialog opened right after it does not
  // sit on top of a question nobody can answer any more.
  if (interruptQuestion_ != nullptr) EndDialog(interruptQuestion_, IDCANCEL);
}

void SessionPane::DisarmStop(WPARAM key) {
  if (key == VK_ESCAPE || key == VK_CONTROL || key == VK_SHIFT ||
      key == VK_MENU) {
    return;
  }
  stopArmed_ = false;
}

void SessionPane::Background() {
  if (!backend_->capabilities().backgroundNow) {
    Announce(i18n::Text(Str::kBackgroundUnsupported));
    return;
  }
  if (!busy_) {
    Announce(i18n::Text(Str::kBackgroundNoTurn));
    return;
  }
  // Said twice, like every long action (invariant 6): now, and when the CLI
  // answers -- agent::BackgroundMoved says whether anything went.
  Announce(i18n::Text(backend_->Background() ? Str::kBackgrounding
                                             : Str::kRequestFailed));
}

void SessionPane::RefreshLimit() {
  if (!backend_->capabilities().refreshLimits) {
    Announce(i18n::Text(Str::kLimitUnsupported));
    return;
  }
  if (ended_) {
    Announce(i18n::Text(Str::kStatusAgentEnded));
    return;
  }
  limitAsked_ = backend_->RefreshRateLimits();
  Announce(i18n::Text(limitAsked_ ? Str::kLimitRefreshing
                                  : Str::kRequestFailed));
}

void SessionPane::ShowTasks() {
  // No dialog for an empty list: one sentence says it, and the focus does not
  // move, so the sentence is heard (invariant 6).
  if (tasks_.empty()) {
    Announce(i18n::Text(Str::kTasksNone));
    return;
  }
  TasksDialog dialog(tasks_, [this](const agent::BackgroundTask* task) {
    if (!task) {
      Announce(i18n::Text(Str::kTasksNone));
    } else if (!backend_->capabilities().stopTask) {
      Announce(i18n::Text(Str::kStopTasksUnsupported));
    } else if (!backend_->StopTask(task->id)) {
      Announce(i18n::Text(Str::kRequestFailed));
    } else {
      stoppingTasks_.emplace_back(task->id, TaskLabel(*task));
      Announce(i18n::Format(Str::kStoppingTask, {TaskLabel(*task)}));
    }
  });
  tasksDialog_ = &dialog;
  dialog.ShowModal(host_, IDD_TASKS);
  tasksDialog_ = nullptr;
}

void SessionPane::CyclePermissionMode() {
  const std::string current = backend_->mode();
  if (current.empty()) {
    // Started without --permission-mode, and the CLI has not answered the
    // handshake yet: the mode comes from settings and nobody here knows it.
    // Cycling from a guess would send a mode the reader did not step to --
    // which is exactly how plan used to become acceptEdits on the first press.
    Announce(i18n::Text(Str::kModeNotKnownYet));
    return;
  }
  const std::string next = agent::NextMode(backend_->capabilities(), current,
                                           backend_->refusedModes());
  if (next.empty()) {
    // An agent whose modes cannot be switched while it runs.  Said, like
    // every key that has nothing to do -- invariant 6.
    Announce(i18n::Text(Str::kModeFixed));
    return;
  }
  if (!backend_->SetMode(next)) {
    // The pipe is gone.  Say so rather than leaving the key silent.
    Announce(i18n::Text(Str::kModeSwitchFailed));
    return;
  }
  // Said now, on the key, and the bar rewritten now too.  The CLI's
  // confirmation comes back on the reader thread, and invariant 7 keeps
  // interrupting speech for key responses only -- a confirmation folded in
  // later could not cut in to be heard.  Nearly every switch goes through, so
  // the wait is not worth a silent key; the one that may not (auto, on an
  // account without it) is put right by FollowPermissionMode when the refusal
  // arrives, and said then.  The next press steps over it (refusedModes).
  // Session::permissionMode is already moved;
  // details_ and the bar follow it here, which is also what keeps
  // FollowPermissionMode from saying this same mode a second time.
  details_.permissionMode = model::Utf16FromUtf8(next);
  RefreshModelField();
  Announce(ModeSentence(details_.permissionMode));
}

void SessionPane::CopySessionId() {
  RefreshFacts();
  // Before the first system/init there is no id at all -- the CLI makes it,
  // we only read it back -- and a key that quietly put an empty string on the
  // clipboard would be found out in the terminal, pasting nothing.
  if (details_.id.empty()) {
    Announce(i18n::Text(Str::kSessionIdUnknown));
    return;
  }
  if (!win::SetClipboardText(host_, details_.id)) {
    Announce(i18n::Text(Str::kClipboardFailed));
    return;
  }
  // Short on purpose.  The id itself is 36 characters of hex and reading it
  // out is no use to anybody: the only thing done with it is pasting it.
  Announce(i18n::Text(Str::kIdCopied));
}

void SessionPane::CopyCode() {
  const std::optional<model::CodeSpan> span =
      model::CodeAtOrAfter(model::FindCode(model_), CaretOffset(transcript_));
  if (!span.has_value()) {
    Announce(i18n::Text(Str::kNoCode));
    return;
  }
  if (!win::SetClipboardText(host_, span->code)) {
    Announce(i18n::Text(Str::kClipboardFailed));
    return;
  }
  // What was taken, because "nearest" is a guess and the caret does not move
  // to show which.  Inline code is short and said whole; a block by its size
  // and first line, which is enough to tell it from the one next to it.
  if (!span->fenced) {
    Announce(i18n::Format(Str::kCodeCopied, {span->code}));
    return;
  }
  const size_t lines =
      std::count(span->code.begin(), span->code.end(), L'\n') + 1;
  Announce(i18n::Format(
      Str::kCodeBlockCopied,
      {i18n::Count(i18n::Plural::kLines, static_cast<long long>(lines)),
       span->code.substr(0, span->code.find(L'\n'))}));
}

void SessionPane::SaveTranscript() {
  // Said here because the focus has not moved yet; a file with nothing in it
  // would be a dialog for nothing.
  if (model_.blocks().empty()) {
    Announce(i18n::Text(Str::kTranscriptEmpty));
    return;
  }
  const std::wstring path = win::AskSavePath(
      host_, i18n::Text(Str::kSaveTranscriptTitle),
      {{i18n::Text(Str::kFilterTextFiles), L"*.txt"},
       {i18n::Text(Str::kFilterAllFiles), L"*.*"}},
      L"txt");
  if (path.empty()) return;
  // Success is not spoken: the dialog has just closed, and NVDA cancels any
  // speech while it reads where the focus landed (invariant 6).  The reader
  // typed the path themselves; a failure is the part they would not know,
  // and that goes in a message box, which is read out whatever happens.
  std::wstring error;
  if (!win::WriteFileBytes(path, model::TextFileBytes(model_.FullText()),
                           &error)) {
    const std::wstring text = i18n::Format(Str::kTranscriptSaveFailed, {path});
    MessageBoxW(host_, text.c_str(), L"" APP_NAME, MB_OK | MB_ICONERROR);
  }
}

void SessionPane::OnOfferSignIn() {
  CloseInterruptQuestion();
  if (ended_ || signInDialog_ != nullptr) return;
  SignalWaiting();
  const std::wstring agent =
      model::Utf16FromUtf8(backend_->capabilities().agentName);
  const std::wstring question = i18n::Format(Str::kSignInOffer, {agent});
  // Not MB_YESNO: that box ignores Esc and Alt+F4 (claude-gui-lkk.5.35).
  const bool yes = AskYesNo(host_, question);
  signals::StopRepeating();
  if (yes) SignIn();
}

void SessionPane::SignIn() {
  if (!backend_->capabilities().signIn) {
    Announce(i18n::Text(Str::kSignInUnsupported));
    return;
  }
  // Codex signs in through the session's own process, which is gone.
  if (ended_) {
    Announce(i18n::Text(Str::kStatusAgentEnded));
    return;
  }
  if (!backend_->StartSignIn()) {
    Announce(i18n::Text(Str::kRequestFailed));
    return;
  }
  // Nothing announced: the dialog says itself, and the address follows it
  // into the status box (SaySignInChange).
  SignInDialog dialog(
      model::Utf16FromUtf8(backend_->capabilities().agentName),
      {[this](const std::wstring& text) { Announce(text); },
       [this](const std::string& code) {
         return backend_->SubmitSignInCode(code);
       }});
  signInDialog_ = &dialog;
  dialog.ShowModal(host_, IDD_SIGN_IN);
  signInDialog_ = nullptr;
  // Closed before the outcome: the reader gave up, and the agent must stop
  // waiting for a browser nobody is in.  Its SignInFinished then comes to a
  // pane with no dialog, and changes nothing but the bar.
  if (!dialog.finished()) backend_->CancelSignIn();
}

void SessionPane::SaySignInChange(const std::wstring& text, bool outcome) {
  const bool dialogInFront = signInDialog_ != nullptr &&
                             GetForegroundWindow() == signInDialog_->handle();
  if (dialogInFront) {
    // Queued: it came on its own (invariant 7), and the dialog's own
    // announcement may still be running.
    if (!text.empty() && speech_.available()) speech_.Say(text, false);
    return;
  }
  if (outcome) SignalWaiting();
}

void SessionPane::RefreshFacts() {
  // Asked for at the moment they are wanted, not kept up to date from the
  // records: the backend may learn the id off whichever record carries it,
  // whichever kind that turns out to be, and copying it in system/init would
  // mean the id existed but stayed invisible until an init happened to come.
  details_.id = model::Utf16FromUtf8(backend_->conversationId());
  // The mode is not taken here.  It used to be, from the handshake, and the
  // handshake is a snapshot from the start: after a Shift+Tab F2 showed the
  // mode the session had already left.  details_.permissionMode is kept up to
  // date by FollowPermissionMode after every batch, and taking it here as well
  // would absorb a change without it being said or put into the bar.
  const agent::Account known = backend_->account();
  // The address and what it is paying with, in one field: separately they
  // would be two rows to tab through for one fact.  Nothing is invented when a
  // piece is missing -- the field is only as complete as the answer was.
  std::wstring account = model::Utf16FromUtf8(known.email);
  if (!known.plan.empty()) {
    if (!account.empty()) account += L", ";
    account += model::Utf16FromUtf8(known.plan);
  }
  // Empty in the ordinary case; the backend says it only when the cost
  // numbers mean something unusual, and a word on the usual account would be
  // noise in a field whose whole job is to be read in one breath.
  if (!known.billingNote.empty()) {
    if (!account.empty()) account += L", ";
    account += model::Utf16FromUtf8(known.billingNote);
  }
  if (!account.empty()) details_.account = account;
}

void SessionPane::ShowKeys() {
  // Nothing announced here, for the same reason as ShowDetails: the dialog
  // announces itself, and a sentence of ours would arrive on top of it.
  ui::ShowKeys(host_, backend_->capabilities());
}

void SessionPane::ShowDetails() {
  RefreshFacts();
  // Nothing is announced here, and that is not an oversight.  A dialog is the
  // one thing NVDA reads of its own accord -- the title, then the focused
  // control -- so the key does answer.  A sentence of ours would arrive on top
  // of that announcement and cut it off, which is invariant 7 read from the
  // other side: the reply we would be interrupting is the reader's own.
  SessionDetailsDialog dialog(details_, [this] { CopySessionId(); });
  dialog.ShowModal(host_, IDD_SESSION_DETAILS);
}

void SessionPane::ShowCommands() {
  if (!backend_->capabilities().slashCommands) {
    Announce(i18n::Text(Str::kNoCommandList));
    return;
  }
  const std::vector<agent::SlashCommand> commands = backend_->commands();
  // The list comes with the answer to the initialize handshake, and that
  // answer is not immediate -- in this project, whose SessionStart hook runs
  // bd prime, it took over twenty seconds.  So "no list yet" is a normal state
  // of a session that has only just started, and the one thing it must not do
  // is open an empty dialog: an empty list reads as "this session has no
  // commands", which is a different and false statement.
  if (commands.empty()) {
    Announce(i18n::Text(Str::kCommandsNotYet));
    return;
  }

  agent::SlashCommand chosen;
  if (!PickCommand(host_, commands, &chosen)) return;

  // Into the prompt, at the caret, as text -- not sent, and not run.  A
  // headless session does not expand slash commands itself: measured
  // 2026-09-06 (tools/probe_slash.py), the text reaches the model and the
  // model launches what is behind it with the Skill tool.  So this key saves
  // the typing and the remembering of the name, and the sending stays where
  // every other prompt's sending is, on Ctrl+Enter.
  std::wstring text = L"/" + model::Utf16FromUtf8(chosen.name);
  // The trailing space only when there is something to type after it.  With
  // it, a command that takes no arguments would go out with a space on the
  // end; without it, one that does needs the space typed first.
  if (!chosen.argumentHint.empty()) text += L" ";
  SetFocus(prompt_);
  SendMessageW(prompt_, EM_REPLACESEL, TRUE,
               reinterpret_cast<LPARAM>(text.c_str()));

  // And nothing is said.  It used to say "vložené /x, argumenty: ..." here,
  // on the grounds that a caret moving in the prompt box is exactly the move
  // NVDA does not announce -- but reported from use, nobody ever heard it:
  // closing a dialog is a focus change, NVDA announces those and cancels
  // speech while doing it, and its own event loop gets there tens of
  // milliseconds after this line has already spoken.  Queueing instead of
  // interrupting does not save it either, because cancelSpeech empties the
  // whole queue.
  //
  // A timer would land the sentence behind that announcement, and behind is
  // where it dies: what NVDA says when a dialog closes is the window title
  // and the project path, which is long enough that the reader silences it
  // with Ctrl -- taking anything queued after it along.
  //
  // Invariant 6 is satisfied anyway, by NVDA rather than by us: the focus
  // lands in the prompt and the line it reads out is the one with the
  // command just inserted in it.  The argument hint is the part that is lost,
  // and it was on screen in the dialog a second ago, in the list line and in
  // the description box both.
}

void SessionPane::ChooseModel() {
  const agent::Capabilities& capabilities = backend_->capabilities();
  if (!capabilities.switchModel) {
    Announce(i18n::Text(Str::kNoModelSwitch));
    return;
  }
  // Like the commands of F4, the catalog comes with or after the handshake,
  // and an empty dialog would say "this agent has no models", which is false.
  const std::vector<agent::ModelChoice> catalog = backend_->modelCatalog();
  if (catalog.empty()) {
    Announce(i18n::Text(Str::kModelsNotYet));
    return;
  }
  ModelPick pick;
  pick.catalog = &catalog;
  pick.current =
      chosenModel_.empty() ? model::Utf8FromUtf16(details_.model) : chosenModel_;
  pick.effort = backend_->effort();
  pick.nextTurnOnly = busy_ && !capabilities.switchModelInTurn;
  pick.effortNextTurnOnly = busy_ && !capabilities.switchEffortInTurn;
  pick.set = [this](const std::string& id) { return backend_->SetModel(id); };
  if (capabilities.switchEffort) {
    pick.setEffort = [this](const std::string& level) {
      return backend_->SetEffort(level);
    };
  }
  pick.announce = [this](const std::wstring& text) { Announce(text); };
  const std::string chosen = PickModel(host_, pick);
  if (!chosen.empty()) chosenModel_ = chosen;
  // Claude's answer to the change is no batch at all.
  RefreshModelField();
}

std::optional<model::SearchHit> SessionPane::FindText(const std::wstring& text,
                                                      bool backwards) {
  const std::optional<model::SearchHit> hit =
      model_.Find(text, CaretOffset(transcript_), backwards, FoldCase);
  if (!hit.has_value()) return std::nullopt;
  const model::Block& block = model_.blocks()[hit->index];
  if (block.collapsed && block.collapsible) {
    Apply(model_.SetCollapsed(hit->index, false));
  }
  // anchor_ is left alone, as in GoToBlock: a search is the reader reading.
  PutCaret(transcript_, model_.blocks()[hit->index].start + hit->offset);
  return hit;
}

bool SessionPane::SearchAndSay(const std::wstring& text, bool backwards) {
  const std::optional<model::SearchHit> hit = FindText(text, backwards);
  if (!hit.has_value()) {
    Announce(i18n::Format(Str::kSearchNotFound, {text}));
    return false;
  }
  const std::wstring line = model_.LineAt(CaretOffset(transcript_));
  Announce(hit->wrapped
               ? i18n::Format(backwards ? Str::kSearchWrappedBottom
                                        : Str::kSearchWrappedTop,
                              {line})
               : line);
  return true;
}

void SessionPane::ShowFind() {
  bool found = false;
  FindDialog(&searchText_,
             [this, &found](const std::wstring& text) {
               if (SearchAndSay(text, false)) found = true;
             })
      .ShowModal(host_, IDD_FIND);
  // Into the transcript only when the caret there was moved, so that what
  // was found is where the reader lands.  Otherwise the focus goes back to
  // wherever it came from, and a half-typed prompt is not left behind.
  if (found) SetFocus(transcript_);
}

void SessionPane::FindNext(bool backwards) {
  if (searchText_.empty()) {
    ShowFind();
    return;
  }
  SearchAndSay(searchText_, backwards);
}

LRESULT CALLBACK SessionPane::PromptProc(HWND window, UINT message,
                                         WPARAM wParam, LPARAM lParam,
                                         UINT_PTR id, DWORD_PTR data) {
  SessionPane* pane = reinterpret_cast<SessionPane*>(data);
  if (message == WM_SETFOCUS) pane->lastFocus_ = window;
  if (message == WM_KEYDOWN) {
    pane->DisarmStop(wParam);
    const bool control = GetKeyState(VK_CONTROL) < 0;
    if (IsBackgroundChord(wParam)) {
      pane->Background();
      return 0;
    }
    if (IsTasksChord(wParam)) {
      pane->ShowTasks();
      return 0;
    }
    if (wParam == VK_RETURN && control) {
      pane->Send();
      return 0;
    }
    // Esc costs nothing here: a plain edit control does nothing with it, and
    // this window is not a dialog, so nothing is waiting to be closed by it.
    if (wParam == VK_ESCAPE) {
      pane->Interrupt();
      return 0;
    }
    if (IsJumpChord(wParam)) {
      pane->Navigate(static_cast<wchar_t>(wParam - 'A' + L'a'));
      return 0;
    }
    // Both are the same key in both boxes, like Esc and the chords: which box
    // has the focus is not something to have to remember first.  A function
    // key needs no second discard either -- it produces no WM_CHAR at all,
    // which is one whole class of trap it cannot fall into.  F1 is the frame's
    // (its accelerator table), so that it answers with no session open too.
    if (wParam == VK_F2) {
      pane->ShowDetails();
      return 0;
    }
    if (wParam == VK_F4) {
      pane->ShowCommands();
      return 0;
    }
    if (wParam == VK_F6) {
      pane->RefreshLimit();
      return 0;
    }
    if (IsFindChord(wParam)) {
      pane->ShowFind();
      return 0;
    }
    if (wParam == VK_F3) {
      pane->FindNext(GetKeyState(VK_SHIFT) < 0);
      return 0;
    }
    if (IsCopyCodeChord(wParam)) {
      pane->CopyCode();
      return 0;
    }
    const size_t slot = BookmarkSlot(wParam);
    if (slot != kNoSlot) {
      if (GetKeyState(VK_SHIFT) < 0) {
        pane->SetBookmark(slot);
      } else {
        pane->GoToBookmark(slot);
      }
      return 0;
    }
    if (IsModeChord(wParam)) {
      pane->CyclePermissionMode();
      return 0;
    }
    if (wParam == VK_TAB) {
      // Tab and Shift+Tab are the toggle between the two controls; with two
      // there is no other way back.  Done here rather than through
      // IsDialogMessage because win::RunMessageLoop is shared with another
      // project and this must not change how it behaves there.
      SetFocus(pane->transcript_);
      return 0;
    }
  }
  // Ctrl+Space types a space, like any chord its character.
  if (message == WM_CHAR && wParam == L' ' && GetKeyState(VK_CONTROL) < 0) {
    return 0;
  }
  // Ctrl+Shift+C's 0x03 is the EDIT box's own Ctrl+C: with text selected in
  // the prompt it would copy that over the code just put on the clipboard.
  // Plain Ctrl+C keeps it.
  if (message == WM_CHAR && wParam == 0x03 && GetKeyState(VK_SHIFT) < 0) {
    return 0;
  }
  // Neither of these may reach the box as a character.  TranslateMessage runs
  // in the message loop, BEFORE the key ever gets here, so a key this
  // procedure "handled" still produces its WM_CHAR: Tab would type a tab, and
  // Ctrl+Enter produces 0x0A, which a multiline EDIT dutifully inserts.  On a
  // send that goes through, the box is cleared and nobody sees it; on one that
  // is refused -- a turn already running, an empty prompt -- the line break
  // stays and is carried into the next prompt.
  // Ctrl+F arrives as 0x06 the same way.  A cancelled search dialog leaves
  // the box as it was, and that character would not.
  // Ctrl+B's 0x02 likewise; an EDIT box would type it as a box character.
  // Ctrl+Shift+M, the jump to thinking, leaves 0x0D -- the Enter character,
  // a line break in this box.  Only with Ctrl: plain Enter is the same 0x0D.
  if (message == WM_CHAR &&
      (wParam == VK_TAB || wParam == 0x0A || wParam == 0x06 ||
       wParam == 0x02 || wParam == 0x14 ||
       (wParam == 0x0D && GetKeyState(VK_CONTROL) < 0))) {
    return 0;
  }
  if (message == WM_DESTROY) RemoveWindowSubclass(window, PromptProc, id);
  return DefSubclassProc(window, message, wParam, lParam);
}

LRESULT CALLBACK SessionPane::TranscriptProc(HWND window, UINT message,
                                             WPARAM wParam, LPARAM lParam,
                                             UINT_PTR id, DWORD_PTR data) {
  SessionPane* pane = reinterpret_cast<SessionPane*>(data);
  if (message == WM_SETFOCUS) pane->lastFocus_ = window;
  if (message == WM_KEYDOWN) pane->DisarmStop(wParam);
  if (message == WM_KEYDOWN && IsBackgroundChord(wParam)) {
    pane->Background();
    return 0;
  }
  if (message == WM_KEYDOWN && IsTasksChord(wParam)) {
    pane->ShowTasks();
    return 0;
  }
  if (message == WM_KEYDOWN && IsModeChord(wParam)) {
    pane->CyclePermissionMode();
    return 0;
  }
  // Tab and Shift+Tab alike: the toggle back to the prompt.
  if (message == WM_KEYDOWN && wParam == VK_TAB) {
    SetFocus(pane->prompt_);
    return 0;
  }
  if (message == WM_KEYDOWN && wParam == VK_RETURN) {
    pane->ToggleBlockAtCaret();
    return 0;
  }
  // Alt makes it a system key, and the character after it a system one: let
  // the '\r' through and DefWindowProc beeps at a menu key nothing has.
  if (message == WM_SYSKEYDOWN && wParam == VK_RETURN) {
    pane->OpenAtCaret();
    return 0;
  }
  if (message == WM_SYSCHAR && wParam == L'\r') return 0;
  // The same key in both boxes, for the same reason as the chords below: the
  // reader should not have to know where the focus is to stop a turn.
  if (message == WM_KEYDOWN && wParam == VK_ESCAPE) {
    pane->Interrupt();
    return 0;
  }
  // The chord works here too.  Which of the two boxes the focus is in is not
  // something a reader should have to remember before pressing a key.
  if (message == WM_KEYDOWN && IsJumpChord(wParam)) {
    pane->Navigate(static_cast<wchar_t>(wParam - 'A' + L'a'));
    return 0;
  }
  if (message == WM_KEYDOWN && wParam == VK_F2) {
    pane->ShowDetails();
    return 0;
  }
  // The same key in both boxes, like everything else here.  It inserts into
  // the prompt from either side, which is also why it may be pressed while
  // reading the transcript.
  if (message == WM_KEYDOWN && wParam == VK_F4) {
    pane->ShowCommands();
    return 0;
  }
  if (message == WM_KEYDOWN && wParam == VK_F6) {
    pane->RefreshLimit();
    return 0;
  }
  if (message == WM_KEYDOWN && IsCopyCodeChord(wParam)) {
    pane->CopyCode();
    return 0;
  }
  if (message == WM_KEYDOWN && IsFindChord(wParam)) {
    pane->ShowFind();
    return 0;
  }
  if (message == WM_KEYDOWN && wParam == VK_F3) {
    pane->FindNext(GetKeyState(VK_SHIFT) < 0);
    return 0;
  }
  // Ctrl+Alt is AltGr on the Slovak layout, but these keys type nothing with
  // it.  Taken as a key whichever message it comes as: with Ctrl held, Alt
  // does not make it a system key, but nothing is lost by not relying on it.
  if ((message == WM_KEYDOWN || message == WM_SYSKEYDOWN) &&
      GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) < 0 &&
      GetKeyState(VK_SHIFT) >= 0) {
    if (const std::optional<model::TableMove> move = TableMoveFor(wParam)) {
      pane->MoveInTable(*move);
      return 0;
    }
  }
  // Comma as a key and not as a character: Shift+comma is '?' on the Slovak
  // layout and '<' on the US one.  The character it still produces reaches
  // Navigate below, which takes it for none of its letters.
  if (message == WM_KEYDOWN && wParam == VK_OEM_COMMA &&
      GetKeyState(VK_CONTROL) >= 0 && GetKeyState(VK_MENU) >= 0) {
    pane->LeaveContainer(GetKeyState(VK_SHIFT) < 0);
    return 0;
  }
  // The 0x06 Ctrl+F leaves behind, which a read-only box would answer with
  // a beep after the dialog has closed.
  // Ctrl+Shift+M's 0x0D too, which is Enter's character.
  if (message == WM_CHAR &&
      (wParam == 0x06 || wParam == 0x02 || wParam == 0x14 ||
       (wParam == 0x0D && GetKeyState(VK_CONTROL) < 0))) {
    return 0;
  }
  // Bookmarks reach the transcript the same way, and for the same reason: the
  // reader should not have to know which box has the focus.
  if (message == WM_KEYDOWN) {
    const size_t slot = BookmarkSlot(wParam);
    if (slot != kNoSlot) {
      if (GetKeyState(VK_SHIFT) < 0) {
        pane->SetBookmark(slot);
      } else {
        pane->GoToBookmark(slot);
      }
      return 0;
    }
    if (const size_t level = HeadingLevel(wParam); level != 0) {
      pane->GoToHeading(level, GetKeyState(VK_SHIFT) < 0);
      // TranslateMessage has already queued the key's character, and on the
      // US layout Shift+1 is '!', Navigate's alias for E.
      MSG typed;
      PeekMessageW(&typed, window, WM_CHAR, WM_CHAR, PM_REMOVE);
      return 0;
    }
  }
  // The bare letters, as characters rather than as keys: which key produces
  // "!" is a question about the layout, and on the Slovak one it is not
  // Shift+1.  Swallowed whether they navigated or not -- this box is
  // read-only, so a character that falls through is answered with a beep and
  // nothing else, which reads as "that key is broken".
  if (message == WM_CHAR && wParam >= L' ') {
    pane->Navigate(static_cast<wchar_t>(wParam));
    return 0;
  }
  if (message == WM_DESTROY) RemoveWindowSubclass(window, TranscriptProc, id);
  return DefSubclassProc(window, message, wParam, lParam);
}

}  // namespace ui
