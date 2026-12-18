#ifndef UI_SESSION_PANE_H
#define UI_SESSION_PANE_H

// One conversation on screen: the transcript above, the prompt below, and the
// agent behind them.
//
// It does not know whether it is the whole of a window or one page of a tab
// control, and nothing in here may ask.  That is what makes "open in a new
// window" a menu item later rather than a rewrite -- see claude-gui-lkk.7.
//
// Nor does it know which CLI the agent is.  It holds an agent::Backend and
// asks it what it can do (agent::Capabilities); what Claude or Codex call
// things is their adapter's business.
//
// The host window has one duty: forward the kMsg* messages below.  They exist
// because the backend's callbacks run on its reader thread and every one of
// these controls may only be touched from the thread that made it.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "agent/backend.h"
#include "model/bookmarks.h"
#include "model/tables.h"
#include "model/transcript.h"
#include "ui/session_details.h"
#include "ui/speech.h"
#include "ui/status_bar.h"

namespace ui {

class SignInDialog;
class TasksDialog;

// From the settings, once at start-up (`heading-marks`): whether the
// transcripts of the sessions started after this mark a prompt and an answer
// as markdown headings (model::Transcript::SetHeadingMarks).
void SetHeadingMarks(bool on);

// From the settings, once at start-up (`confirm-interrupt`): whether Esc
// during a turn asks before interrupting it.
void SetConfirmInterrupt(bool on);

// Events have arrived; drain the queue.  Posted, not sent: the reader thread
// must not wait for the screen.
constexpr UINT kMsgDrain = WM_APP + 1;
// A tool is waiting for a decision.  SENT, not posted -- the reader thread
// blocks until there is an answer, which is exactly what is wanted: the CLI
// is holding the tool until we reply.
constexpr UINT kMsgPermission = WM_APP + 2;
// The model is asking the reader a multiple-choice question.  Sent, for the
// same reason as kMsgPermission.
constexpr UINT kMsgQuestion = WM_APP + 3;
// An MCP server is asking for a form or a link (agent::FormRequest).  Sent,
// for the same reason as kMsgPermission.
constexpr UINT kMsgForm = WM_APP + 8;
// A resumed conversation's history, when the backend hands it over on its
// reader thread.  Posted; the history waits in the pane until it is drained.
constexpr UINT kMsgHistory = WM_APP + 4;
// A turn ended on a question that is answered by the next prompt
// (agent::QuestionByPrompt).  Posted from the drain rather than handled in
// it: the dialog runs a modal loop, and a drain inside a drain would apply
// one batch in the middle of another.
constexpr UINT kMsgQuestionByPrompt = WM_APP + 5;
// The agent said it is not signed in, for the first time in this session:
// ask whether to sign it in.  Posted from the drain for the reason above.
constexpr UINT kMsgOfferSignIn = WM_APP + 6;
// The transcript had to be rewritten from the model (SessionPane::Apply);
// wParam is nonzero when even that did not make them agree.  Posted, so that
// it is said after whatever answers the key that caused the edit: that answer
// interrupts (invariant 7) and would otherwise cut this off.
constexpr UINT kMsgRedrawn = WM_APP + 7;

class SessionPane {
 public:
  bool Create(HWND host, HINSTANCE instance);
  // The bar belongs to the window, not to the pane: there are several panes
  // and one bar, and it shows the active one (claude-gui-lkk.7.9).  The pane
  // keeps its four fields itself and hands them over whole when it gets the
  // bar, so a session switched to shows its own facts at once rather than
  // whatever the previous one left there.  Null while the pane is not the
  // active one; everything here works without it.
  void SetStatusBar(StatusBar* bar);
  // Whether this is the session the reader is in.  The pane cannot ask -- it
  // does not know what hosts it -- so the host says.  A session that is not
  // active is spoken for as if its window were in the background
  // (invariant 11): its progress is silent and its end is a sound.
  void SetActive(bool active) { active_ = active; }
  void Layout(int width, int height);
  // The pane owns the backend from here on.  On false, *failure says why in
  // a sentence for the reader.
  bool Start(std::unique_ptr<agent::Backend> backend,
             const agent::StartOptions& options, std::wstring* failure);
  // Which of the sessions in this folder this one is, zero when it is the
  // only one (app::SessionOrdinals).  The host says, and says again whenever
  // a session in the same folder opens or closes; it goes into the title and
  // the bar's project field, both of which would otherwise be the same for
  // every session in the folder.
  void SetOrdinal(int ordinal);

  // Called by the host for the kMsg* messages above.
  void OnDrain();
  LRESULT OnPermission(LPARAM pending);
  LRESULT OnQuestion(LPARAM pending);
  LRESULT OnForm(LPARAM pending);
  void OnHistoryPosted();
  void OnQuestionByPrompt();
  void OnOfferSignIn();
  void OnRedrawn(bool unrecoverable);

  void FocusPrompt() const;
  // Where the focus was when the window last lost it -- the prompt the first
  // time, because that is where a session starts.  The window itself is never
  // a place for the focus to sit, but neither is the prompt when the reader
  // was in the middle of the transcript: coming back from another application
  // would cost them their place in the text.
  void RestoreFocus() const;
  // Sends what is in the prompt box and clears it -- also while a turn is in
  // flight.  The prompt goes into the transcript at once either way, so a
  // prompt waiting for its turn is never text that left with nothing on
  // screen to say so.
  void Send();
  // What Send does once it has the text -- also the way an answer chosen in
  // the dialog of a QuestionByPrompt goes out, so that it is a prompt in
  // every respect: in the transcript, in the status bar and in speech.
  void SendText(const std::wstring& text);

  // Enter in the transcript.  The smallest possible piece of step 5, brought
  // forward because without it the output of every tool is in the model and
  // unreachable on screen -- a hole, not a missing convenience.
  void ToggleBlockAtCaret();

  // Alt+Enter in the transcript (claude-gui-lkk.74): the link under the
  // caret, else a file under it (claude-gui-lkk.7.10), else the list of the
  // block's links and files, else a sentence saying there are none.
  void OpenAtCaret();

  // Who shows a file: the host, which the pane does not know (invariant 24).
  // Given an absolute path to a file that is there and a line (0 = none);
  // returns empty when the file is on its way, else the sentence to say.
  using FileOpener =
      std::function<std::wstring(const std::wstring& path, size_t line)>;
  void SetFileOpener(FileOpener opener) { fileOpener_ = std::move(opener); }

  // K and Shift+K (claude-gui-lkk.101, .106): the caret onto the next or previous
  // web address on screen, so that Alt+Enter opens it.  Collapsed blocks are
  // passed over, not expanded.
  void GoToLink(bool backwards);

  // Ctrl+Alt+arrows, Home/End, PageUp/PageDown (claude-gui-lkk.103): the
  // caret onto a cell of the markdown table it is in, as NVDA's browse mode
  // moves.  Says the cell, with the column's header and number when the
  // column changed, the row's number when the row did; at the edge says so
  // and leaves the caret where it was.
  void MoveInTable(model::TableMove move);
  // T and Shift+T (claude-gui-lkk.105): the caret onto the first header cell
  // of the next or previous markdown table on screen.  Says the table's size
  // and the header line, as NVDA does on coming into a table.
  void GoToTable(bool backwards);
  // L and Shift+L (claude-gui-lkk.106): the caret onto the first item's marker
  // of the next or previous markdown list, a nested one counting as a list.
  // Says the list's size and the item's line.
  void GoToList(bool backwards);
  // H, Shift+H, 1 to 6 and Shift+1 to Shift+6 (claude-gui-lkk.107): the caret
  // onto the start of the next or previous heading, of `level` or of any
  // level when it is 0.  Says the level and the heading's line, as NVDA does.
  void GoToHeading(size_t level, bool backwards);
  // I and Shift+I: the caret onto the marker of the next or previous item of
  // a markdown list, nested or not.  Says the item's line, and in front of
  // it the list's size when the item is in another list than the caret was.
  void GoToListItem(bool backwards);
  // Comma and Shift+comma: past the end of the innermost table or list the
  // caret is in, or to its start -- NVDA's keys for leaving a container.
  void LeaveContainer(bool toStart);

  // Esc, from either box.  Stops the turn in flight and writes a mark into
  // the transcript where it was stopped.  Says so out loud in both cases,
  // including the case where nothing was running: a key that answers with
  // silence cannot be told from a key that never arrived.
  //
  // Outside a turn, with tasks in the background, the first Esc says what
  // runs and the second one in a row stops all of it.  Confirmed by a second
  // press and not by a dialog: a dialog closing moves the focus, and NVDA
  // drowns any sentence said after it (invariant 6) -- both "zastavujem" and
  // the end that follows a tenth of a second later.
  //
  // During a turn it asks first, Áno or Nie, unless confirm-interrupt=0
  // (claude-gui-lkk.5.36): Esc is pressed out of habit, to collapse a block or
  // leave a field, and a turn interrupted by mistake is work lost.  A dialog
  // here, unlike above, because a second Esc is exactly the habit that does
  // the damage.
  void Interrupt();
  // Closes the question Interrupt put up, if it is up: the turn ended or the
  // agent wants an answer to something else, and the question no longer
  // means what it said.
  void CloseInterruptQuestion();
  // Any key but Esc and a lone modifier calls the second Esc off.  Ctrl is
  // spared because it is what silences NVDA between the two.
  void DisarmStop(WPARAM key);

  // Ctrl+B: what the turn in flight waits for goes on in the background.
  void Background();

  // F6: the plan's limits asked for now.  Said twice (invariant 6): that it
  // is being checked, and the field once the answer is in.
  void RefreshLimit();

  // Ctrl+T: the background tasks, live, with Stop for one of them.
  void ShowTasks();

  // Shift+Tab: step the permission mode through default -> acceptEdits -> plan
  // -> auto -> default, the way the terminal does.  Says the new mode out loud
  // -- it is a key whose only other trace is the status bar, which NVDA does
  // not read on its own (invariant 6) -- and rewrites the model field of the
  // bar.  Refuses, and says why, while the mode is not known at all.
  void CyclePermissionMode();

  // One of t/r/p/a/k/e (capital letter meaning backwards).  Returns false when
  // the character is none of them, so the caller can pass the key on.  Public
  // because both the transcript and the prompt reach it -- see the note on
  // PromptProc about why one arrives as a character and the other as a key.
  bool Navigate(wchar_t key);

  // F1: the list of keys, in a modal dialog.  The list itself is in
  // ui/keys_dialog.cpp.  The key and the menu item are the frame's, which
  // asks the active session because the list depends on its agent.
  void ShowKeys();
  // F2: what this session is and what it has cost, in a modal dialog.  See
  // ui/session_details.h for why a dialog and not the status bar.
  void ShowDetails();
  // F4: the CLI's list of slash commands, and the chosen one typed into the
  // prompt for you.  It inserts rather than sends: most commands take
  // arguments, and one that does not is one Ctrl+Enter away.
  //
  // F4 and not Ctrl+/ as the design said.  "/" is not a key on the Slovak
  // layout -- measured, VK_OEM_2 there produces "=" -- so a chord named after
  // the character would be a chord whose name is wrong on the keyboard this is
  // written for.  A function key is positional, produces no WM_CHAR, and sits
  // beside F2, which already opens the other dialog.
  void ShowCommands();
  // Ctrl+F: what to look for, in a dialog that stays open, each Enter the
  // next match forwards from the caret.  F3 and Shift+F3 repeat it either way
  // without the dialog, and open it when nothing has been searched for yet.
  void ShowFind();
  void FindNext(bool backwards);
  // The session id onto the clipboard, so that `claude -r <id>` in a terminal
  // reaches the same conversation.  A button in the F2 dialog: it had
  // Ctrl+Shift+C until claude-gui-lkk.100, and was pasted far less often than
  // the commands an answer tells the reader to run.
  void CopySessionId();
  // Ctrl+Shift+C, from either box (claude-gui-lkk.100): the code nearest the
  // transcript's caret onto the clipboard -- see model/code.h for which one.
  // From the prompt, untouched since the turn, the caret stands just before
  // the last answer (see Following), so it is that answer's first code.
  void CopyCode();
  // Ctrl+L and the menu: signs the agent in to its account, in a dialog that
  // shows where to go and says how it ended (ui/sign_in_dialog.h).  The key
  // is the frame's, like F1, so that the menu item and the key are one.
  void SignIn();
  // Ctrl+S and the menu: the whole transcript, every block expanded, into a
  // text file the reader names each time.  The frame's key, like Ctrl+L.
  void SaveTranscript();
  // F5 and the menu: the model and effort of the running session, out of the
  // CLI's own catalog (ui/model_dialog.h).  The frame's key, like Ctrl+L.  Nothing is
  // said once it is chosen: the dialog closing is a focus change, and the
  // status bar goes on naming the model that answers (invariant 21), so the
  // change shows there with the first answer.
  void ChooseModel();

  // Ctrl+Shift+<digit> marks, Ctrl+<digit> comes back.  Digit 0 is not
  // markable: it is where the reader was standing when new blocks arrived, and
  // the application writes it.
  void SetBookmark(size_t slot);
  void GoToBookmark(size_t slot);
  // Where slots 1..9 outlive the window (claude-gui-lkk.7.12): one file per
  // conversation, named by its id, in this folder.  The host says which,
  // before Start -- a history handed over inside Start reads them -- because
  // the folder carries the backend's name and the pane does not know which
  // CLI it talks to.  Empty: marks last until the window closes.
  void SetBookmarkFolder(std::wstring folder) {
    bookmarkFolder_ = std::move(folder);
  }

  const std::wstring& statusLine() const { return status_; }
  bool busy() const { return busy_; }
  // What closing the session would kill (invariant 10), so that it asks first.
  const std::vector<agent::BackgroundTask>& tasks() const { return tasks_; }
  // The backend's; empty until it knows.
  std::string conversationId() const {
    return backend_ ? backend_->conversationId() : std::string();
  }

  // The window moved to a screen with a different scaling.  The controls need
  // a font for the new dpi; the layout follows from the WM_SIZE that comes
  // with the move.
  void OnDpiChanged();

 private:
  // A path from the transcript as an absolute one, relative ones from the
  // session's folder; empty when no file is there.
  std::wstring ExistingFile(const std::wstring& path) const;
  // Through fileOpener_; the sentence to say, or empty.
  std::wstring ShowFile(const std::wstring& path, size_t line);
  // This window's dpi, 96 when there is no window yet to ask.
  UINT Dpi() const;
  // Builds the shell font for the current dpi and hands it to the controls.
  void ApplyFont();

  static LRESULT CALLBACK PromptProc(HWND window, UINT message, WPARAM wParam,
                                     LPARAM lParam, UINT_PTR id,
                                     DWORD_PTR data);
  static LRESULT CALLBACK TranscriptProc(HWND window, UINT message,
                                         WPARAM wParam, LPARAM lParam,
                                         UINT_PTR id, DWORD_PTR data);

  void Apply(const model::Edit& edit);
  // A turn the agent began without a prompt -- a task in the background
  // finished.  The pane is put in the state SendText leaves it in.
  void OnTurnStartedByAgent();
  // The first thing of its own that such a turn did has arrived: it is now a
  // turn worth announcing, and this announces it -- see agentTurnEmpty_.
  void OnAgentTurnContent();
  // The end of a turn, however it ended: the bar is cleared, and the reader
  // hears that it is over -- "prerušené" if they stopped it, otherwise
  // SignalTurnEnd.
  void OnTurnEnded();
  // TurnEnded with `more`: a prompt sent during the turn runs next.
  void OnTurnHandedOn();
  // The CLI exited unasked.  Its block is already in the transcript; this
  // ends the turn it may have been in and says that the session is over.
  void OnSessionEnded();
  void SetStatus(std::wstring text);
  // The model that is answering now.  Which record says that is the
  // translator's business (invariant 21); this only shows it.
  void ShowModel(const std::string& model);
  // Brings details_ and the bar up to the mode the backend reported last, and
  // says a change this pane did not make itself: a refused Shift+Tab,
  // ExitPlanMode approved, auto dropped by the CLI.  Called once per drain
  // with the newest ModeChanged in it, so a drain that carried two changes
  // says only where it ended up.
  void FollowPermissionMode(const std::string& live);
  // The mode's name and what it does, out of the backend's list; the id
  // itself when the backend does not know it, which is still more than
  // nothing.
  std::wstring ModeLabel(const std::wstring& id) const;
  std::wstring ModeSentence(const std::wstring& id) const;
  // The resumed conversation, into the transcript as one edit, with the caret
  // put at its end.
  void RestoreHistory(const std::vector<agent::Event>& events);
  // Rewrites the bar's model field from details_.model, the backend's effort
  // and details_.permissionMode.  Shared by everything that moves any of them,
  // so they never format it differently.
  void RefreshModelField();
  // The stage the bar names, to notice when the backend's has moved.
  std::string effortShown_;
  // Returns what it put in the field; empty when it knows nothing to say.
  std::wstring ShowRateLimit(const agent::RateLimitChanged& limit);
  // F6 was pressed and its answer has not come yet.  The next limit to
  // arrive is said, whoever asked for it: a rate_limit_event of a turn
  // answers the question just as well.
  bool limitAsked_ = false;
  // Puts the caret at the start of a block and says which line that is.
  void GoToBlock(size_t index);
  // Whether the caret is still where the application left it, or at the end.
  // The reader is then listening rather than reading, and text that arrives
  // may both move the caret and be spoken.  False means they went somewhere in
  // the transcript themselves, and the place -- and the silence -- is theirs.
  bool Following() const;
  // Whether this pane's window is the one the user is working in.
  bool InForeground() const;
  // The frame to call the reader back to while this pane is out of sight, or
  // nullptr when they are here -- what signals:: repeats a tone until.
  HWND Behind() const;
  // Whether a running turn may speak at all.  See the comment on the
  // definition: three states, and only one of them is spoken to.
  bool WantsProgressSpeech() const;
  // Says something, or beeps when there is no screen reader to say it to.
  // Never silent: a key that answers with nothing is indistinguishable from a
  // key that did not arrive.
  void Announce(const std::wstring& text);
  // One field of the bar, kept and shown when there is a bar.
  void SetField(StatusBar::Field field, const std::wstring& text);
  // The title and the project field from path_, ordinal_ and mismatch_.
  void ShowName();
  // Puts the caret at an offset and says the line it landed on.
  void GoToOffset(size_t offset);
  // The file of one conversation's marks; empty when they are not kept -- no
  // folder, a backend that cannot resume, or no id.
  std::wstring BookmarkFile(const std::string& conversation) const;
  // Takes the backend's conversation id over, files every block that got an
  // anchor since under it, and reads the file of an id seen for the first
  // time into the slots still empty.  Nothing is cleared: after /clear the
  // old conversation is still on screen and its marks still lead there.
  void FollowConversation();
  // The conversation a slot's mark belongs to: its block's, or for a mark
  // read from disk and not bound since, its file's.  Empty: not known yet.
  std::string ConversationOf(size_t slot) const;
  // Writes every file whose content would change -- also the one a slot
  // has just moved away from.  True when nothing had to be written or all
  // of it was; false with *file naming what failed.
  bool SaveBookmarks(std::wstring* file);
  // Says that the turn is over.  The answer itself was already read as it
  // arrived, so this only marks the end.
  void SignalTurnEnd();
  // A modal box is about to go up while the reader is somewhere else.  Flashes
  // the taskbar button and plays a sound; silent when the window is in front,
  // where the box speaks for itself.  See the definition for why speech is not
  // an option here and why the sound is neither of the two already in use.
  void SignalWaiting() const;
  // Takes the id and the account off the backend at the moment they are
  // needed.  See the note on the definition for why they are not kept up to
  // date instead, and why the permission mode is no longer among them.
  void RefreshFacts();
  // Says what the turn is doing, in the order it does it: the text, the tool
  // calls and the tool results made since the given block id.
  void AnnounceProgress(size_t firstNewId);
  // The caret onto the next match, expanding the block it is in.  Says
  // nothing: the two callers say different things, or nothing at all.
  std::optional<model::SearchHit> FindText(const std::wstring& text,
                                           bool backwards);
  // FindText, and then the line with the match or that there was none.
  // Shared by F3 and the dialog, which stays open so that this can be heard.
  bool SearchAndSay(const std::wstring& text, bool backwards);
  // What the sign-in dialog says changed, said when the dialog is in front.
  // An outcome that arrives while the reader is in the browser is a sound
  // instead (SignalWaiting): the dialog is waiting for them to come back.
  void SaySignInChange(const std::wstring& text, bool outcome);

  HWND host_ = nullptr;
  HWND transcriptLabel_ = nullptr;
  HWND transcript_ = nullptr;
  HWND promptLabel_ = nullptr;
  HWND prompt_ = nullptr;
  HFONT font_ = nullptr;
  // Kept by the two subclass procedures, read by RestoreFocus.  A window
  // handle and not a flag, so that a third box later needs nothing here.
  HWND lastFocus_ = nullptr;
  // The last thing Ctrl+F looked for, for F3 and for the dialog next time.
  std::wstring searchText_;

  StatusBar* statusBar_ = nullptr;
  std::wstring fields_[StatusBar::kFieldCount];
  bool active_ = true;
  model::Transcript model_;
  model::Bookmarks bookmarks_;
  std::wstring bookmarkFolder_;
  // The backend's conversation as FollowConversation last saw it.  It changes
  // under a running pane -- /clear makes a new one, Codex says its id only
  // after thread/start.
  std::string conversation_;
  // Block::id -> the conversation it was in when it got its anchor.  When,
  // and not when it was made: the prompt "/clear" is made in the old one,
  // and the CLI files it at the start of the new one.
  std::map<size_t, std::string> blockConversation_;
  // For a mark read from disk until it is bound: the file it came from.
  std::array<std::string, model::Bookmarks::kSlots> slotConversation_;
  // Per conversation, what its file holds as read or last written, so that a
  // drain which changed nothing about the marks writes nothing.  Also the
  // list of files this pane has a say in.
  std::map<std::string, std::string> bookmarksSaved_;
  Speech speech_;
  // Where Send() last put the caret.  If it is still there when the next
  // prompt goes out, nobody has moved it and the caret is ours to move; if it
  // has moved, the reader is reading and it is theirs.
  size_t anchor_ = 0;

  std::mutex queueMutex_;
  // One batch per message off the wire.  A batch is what the transcript
  // appends as one edit where it can.
  std::vector<std::vector<agent::Event>> queue_;
  bool drainPosted_ = false;
  // A history handed over on the reader thread, waiting for kMsgHistory.
  // Under queueMutex_.
  std::vector<agent::Event> history_;

  bool busy_ = false;
  // The id F5 sent last, highlighted the next time.  The answering model
  // (details_.model) is a resolved name the catalog may not list -- "sonnet"
  // answers as claude-sonnet-5-5 -- so it is only the fallback.
  std::string chosenModel_;
  // The CLI's process is gone and nothing sent will be heard.  For good:
  // a session is not restarted in place.
  bool ended_ = false;
  // The agent said it is not signed in, and nothing has been tried since.
  // What the bar says once a turn is over, instead of nothing: an empty bar
  // says "ask away", and no answer would come.  A new turn forgets it; if
  // the agent is still signed out, that turn says so again.
  bool signInRequired_ = false;
  // Signing in has been offered once in this session, asked or not yet.
  // Codex says it is signed out twice -- before the first turn and when the
  // turn fails -- and a question per report would be a question per prompt.
  bool signInOffered_ = false;
  // The offer waits for the turn it came in to end: a box over a running
  // turn would be answered while the agent is still saying the same thing.
  bool offerSignInAfterTurn_ = false;
  // Open while the sign-in dialog is, so that the drain can hand it the
  // prompt and the outcome.
  SignInDialog* signInDialog_ = nullptr;
  // The questions of the turn now running that wait for the next prompt.
  // Offered when the turn ends, unless the reader stopped it.
  std::vector<agent::QuestionByPrompt> questionsByPrompt_;
  // Set by Esc, cleared by the Result that follows it and by the next prompt.
  // Its whole job is to keep that one Result quiet -- see OnDrain.
  bool interrupted_ = false;
  // Whether "premýšľam" has already been said for the stretch of thinking now
  // running.  Cleared by the prompt and by every tool call announced, so that
  // it is said once per stretch and not once per record -- there are dozens of
  // thinking_tokens per turn.
  bool thinkingSaid_ = false;
  // Whether anything at all was said during this turn.  Decides how its end is
  // marked: a turn that spoke gets a word, a turn that stayed silent gets the
  // beep -- see SignalTurnEnd.
  bool spokeThisTurn_ = false;
  // A turn the agent began by itself that has done nothing of its own yet --
  // no text, no tool, no thinking; a subagent's blocks are not its doing.
  // Several tasks finishing at once can give one that never does: init and
  // result with nothing between (num_turns 0, tools/probe_subagents.notes.md),
  // its notification folded into the turn before.  Such a turn is not said at
  // all, neither its start nor its end (claude-gui-b8n.5).
  bool agentTurnEmpty_ = false;
  // The turn's own word; the bar shows it with tasks_ behind it.
  std::wstring status_;
  std::vector<agent::BackgroundTask> tasks_;
  // The first Esc of two has been pressed (Interrupt).
  bool stopArmed_ = false;
  // Interrupt's question, while it is up (CloseInterruptQuestion).
  HWND interruptQuestion_ = nullptr;
  // The second one has, and the list has not emptied yet.  The empty list is
  // the end of the action and is said (invariant 6, twice).
  bool stoppingAll_ = false;
  // Stopped one by one from Ctrl+T, id and label, until they leave the list.
  std::vector<std::pair<std::string, std::wstring>> stoppingTasks_;
  // Open while Ctrl+T is, so that the list in it follows tasks_.
  TasksDialog* tasksDialog_ = nullptr;
  // The folder name, kept because the bar is rewritten field by field and the
  // project one has to be put back after anything that clears it.
  std::wstring project_;
  // The whole path, the title's base.
  std::wstring path_;
  int ordinal_ = 0;
  // Once the widget and the model have disagreed, the title says so for the
  // rest of the session -- renumbering must not wipe it.
  bool mismatch_ = false;
  // The widget still disagreed after being rewritten from the model; Apply
  // stops rewriting it (see there).
  bool unrecoverable_ = false;
  // Everything the dialog shows, gathered as it arrives.  Kept here rather
  // than asked for when the dialog opens, because most of it comes off records
  // that have long gone past by then.
  SessionDetails details_;
  FileOpener fileOpener_;

  // LAST, so that it is destroyed FIRST.  Its destructor waits out the turn
  // and stops the reader thread, and that thread writes into queue_ and sends
  // to host_ until it stops -- members destroyed before it would be destroyed
  // under a thread still using them.
  std::unique_ptr<agent::Backend> backend_;
};

}  // namespace ui

#endif
