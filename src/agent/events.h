#ifndef AGENT_EVENTS_H
#define AGENT_EVENTS_H

// What an agent CLI says during a session, in words that are not any one
// CLI's.  model/ and ui/ see these and nothing else; turning a CLI's own
// records into them is the adapter's job (proto/claude, proto/codex).
//
// The test of whether something belongs here is whether the transcript or the
// pane would branch on it.  A field that only one CLI has and nothing above
// the adapter reads stays in that adapter -- the point of the port is that the
// next CLI does not have to fake it.
//
// Everything is UTF-8 std::string, as it came off the wire.  Widening,
// newline normalising and escaping control characters stay where they are,
// in model/ (invariants 4 and 8): one place that every piece of text passes
// through, whichever CLI sent it.
//
// The vocabulary follows ACP (Agent Client Protocol) where ACP has a word for
// the thing -- it is the closest there is to an agreed common denominator of
// coding agents -- but this is not ACP and is not spoken to anyone.  See
// claude-gui-lkk.44 for why.

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace agent {

// What a tool call is FOR, which is what the transcript needs to know about
// it: whether its first argument is a path to shorten, whether a successful
// result is worth a line or just a word ("zapísané").  The tool's own name is
// kept as well, for showing; nothing may branch on that.
enum class ToolKind {
  Shell,       // Claude Bash/PowerShell, Codex commandExecution
  ReadFile,
  EditFile,    // Claude Edit/NotebookEdit, Codex fileChange of an existing file
  CreateFile,  // Claude Write, Codex fileChange of kind add
  Search,      // Glob, Grep
  Fetch,       // WebFetch
  Question,    // a multiple-choice question put to the reader
  Plan,        // a plan put up for approval, Claude's ExitPlanMode
  Other,
};

// One argument, for the calls that have no shape of their own: the field dump
// that is exactly right for a command or a grep pattern.
struct ToolField {
  std::string name;
  std::string value;  // a non-string argument arrives as its JSON text
};

// An edit given as the two texts, the way Claude's Edit tool carries it.
// Shown whole and one after the other, never as a diff: see RenderToolCall.
struct TextReplacement {
  std::string before;
  std::string after;
  bool everywhere = false;
};

struct QuestionOption {
  std::string label;        // what an answer says back, verbatim
  std::string description;  // may be empty
};

struct Question {
  // How the answer is filed.  Claude keys answers by the question's text and
  // Codex by an id it makes up; the adapter fills this in either way and the
  // dialog never looks at it.
  std::string id;
  std::string text;
  std::string header;  // a two-word chip; may be empty
  bool multiSelect = false;
  // Whether an answer outside the options is welcome.  Claude passes anything
  // through, so its adapter says true; Codex says it per question.
  bool allowsOther = true;
  std::vector<QuestionOption> options;
};

// A tool call, complete -- which matters most where a CLI does NOT send it
// complete.  Codex asks permission for a file change without the diff and
// sends the diff earlier, under the same item id; pairing the two is the
// adapter's business, and the permission dialog gets the whole call.
//
// The same struct is shown twice, in the permission dialog before the call
// runs and in the transcript afterwards, and both render it with the one
// model::RenderToolCall (invariant 13).
struct ToolCall {
  std::string id;    // ties the call to its result; unique within a session
  std::string name;  // as shown: "Bash", "Edit", "shell"
  ToolKind kind = ToolKind::Other;
  // The one thing that says what the call does -- a command, a path, a
  // pattern -- for the one-line summary.  Empty falls back to the fields.
  std::string primary;
  bool primaryIsPath = false;

  // The body.  Which of these is filled depends on `kind`, and anything a
  // kind does not use stays empty; `fields` is the fallback for all of them.
  std::vector<ToolField> fields;
  std::vector<TextReplacement> replacements;  // EditFile, as two texts
  std::string diff;                           // EditFile, as a unified diff
  // CreateFile.  Optional because creating an empty file is a call worth
  // telling apart from one whose content did not come.
  std::optional<std::string> newContent;
  std::vector<Question> questions;            // Question
  std::string plan;                           // Plan, as the agent wrote it
};

struct ToolResult {
  std::string callId;
  std::string text;  // images and other parts already turned into text
  bool isError = false;
};

// Token counts as the CLI reports them.  The cost is optional because not
// every CLI states one, and a zero would be read as "free".  Two costs because
// on a subscription what is billed is zero and only the list price says
// anything -- see proto::Usage for how that was found.
struct Usage {
  long long inputTokens = 0;
  long long outputTokens = 0;
  long long cacheReadTokens = 0;
  long long cacheWriteTokens = 0;
  long long reasoningTokens = 0;
  long long contextWindow = 0;  // 0 when not known yet
  std::optional<double> billedUsd;
  std::optional<double> listUsd;
};

// No "warning" state: Claude's allowed_warning comes from the server at about
// 75 % of a window, which is not near the limit, and the percentages already
// say how close it is (claude-gui-1mh).
enum class LimitState { Ok, Exhausted };

// One rate-limit window.  Named by its length rather than by the CLI's word
// for it ("five_hour", "primary"), because the length is what is said aloud.
struct LimitWindow {
  int minutes = 0;     // 300, 10080; 0 when the CLI did not say
  double used = -1;    // 0..1, negative when not said
  long long resetsAt = 0;  // unix seconds, 0 when not said
};

// ---- The events -------------------------------------------------------------

// `by` on the three events below is the subagent that said it, as the reader
// is to hear it named ("Explore 2"); empty for the agent the reader talks to.
// A subagent's records come on the same stream as its parent's and in among
// them, several subagents at once (tools/probe_subagents.notes.md), and
// without a name the transcript reads as one agent talking to itself.  The
// adapter makes the name up, because neither CLI sends one fit to say
// (claude-gui-b8n.3).  A tool result carries none: it is filed behind its
// call and is the call's.  The `= {}` lets every place that makes one of
// these for the agent itself leave `by` out without -Wmissing-field-initializers.
//
// `sourceId` names the one record the block is made of, the same live and
// replayed from history after a restart, which is what a saved bookmark is
// anchored to (claude-gui-lkk.7.12): Claude's record uuid, Codex's item id.
// Not the message id -- Claude gives one to every block of a response.  Empty
// when the CLI gives nothing stable; the block then cannot be bookmarked for
// good.  A tool call needs none: its id is already that (ToolCall::id).
struct AssistantText {
  std::string text;
  std::string by = {};
  std::string sourceId = {};
};

// Text of the model's reasoning, when there is any.  Claude no longer sends
// it and Codex sends only a heading (claude-gui-lkk.44.1); an adapter that
// has none sends ThinkingTick instead and never an empty Thinking.
struct Thinking {
  std::string text;
  std::string by = {};
  std::string sourceId = {};
};

// A sign that a turn is busy thinking, with nothing to show.  What "premýšľam"
// is said on (invariant 6).
struct ThinkingTick {};

struct ToolCallStarted {
  ToolCall call;
  std::string by = {};
  // The id of the call this one happened inside, empty for most: a form an
  // MCP server asks for while its tool runs.  The outer call's result then
  // goes behind the form, not between the two (claude-gui-lkk.95).
  std::string within = {};
};
struct ToolCallFinished { ToolResult result; };

// A call already in the transcript, as it is really going to run.  Claude's
// ExitPlanMode carries the plan the model first wrote even after the model
// has rewritten the plan file, and the CLI asks permission with the file's
// text (measured, tools/probe_plan_revise.py, claude-gui-lkk.67) -- so the
// transcript said one plan and the dialog approved another (invariant 13).
// The block keeps its place; only its text changes.  Nothing happens for a
// call that is not in the transcript, or that has not changed.
struct ToolCallChanged { ToolCall call; };

// A call that a rule or the reader turned down, when the CLI reports it as a
// record of its own rather than as an error result.
struct ToolDenied {
  std::string toolName;
  std::string message;
};

// A question the agent put without waiting for the answer: its turn goes on,
// or ends, and the answer is the reader's next prompt.  Codex's
// request_user_input_async does this, and the model picks it over the
// blocking request_user_input as it sees fit (measured, claude-gui-lkk.44.5).
// The call is in the transcript already, as a ToolCallStarted beside this;
// what this adds is that the pane offers the same dialog once the turn is
// over, and sends what was chosen as a prompt.
//
// The pane files the outcome behind the call, as the blocking question gets
// one from its adapter: what was chosen, or "bez odpovede".  Without it a
// dismissed question looked exactly like one still waiting (reported from
// use, claude-gui-lkk.44.11).
struct QuestionByPrompt {
  std::string callId;
  std::vector<Question> questions;
};

// Only in a replayed history.  A live prompt goes into the transcript the
// moment it is sent, and a live interruption is marked by the pane itself.
// `sourceId` as on AssistantText.
struct UserPrompt {
  std::string text;
  std::string sourceId = {};
};
struct Interrupted {};

// The id a live prompt will have in the history, which the CLI says only
// after the prompt was sent and its block made: Claude when it echoes the
// prompt (--replay-user-messages), Codex in the prompt's userMessage item.
// The text says which prompt -- a slash command the CLI runs itself is never
// echoed, so the oldest prompt without an id is not always the one meant.
struct PromptAnchored {
  std::string text;
  std::string sourceId;
};

// A live prompt that will never have an id in the history, because the
// adapter did what it asked and the CLI never saw it: Codex's /clear.  Said
// so that a bookmark on it is announced as lasting only until the window
// closes, rather than as saved.  `text` as on PromptAnchored.
struct PromptUnanchored {
  std::string text;
};

// The project directory, which tool paths are shortened against.
struct WorkingDirectory { std::string path; };

// The model that is answering NOW.  Which record says that is a question with
// a different answer per CLI -- for Claude it is message.model of an
// assistant record and not system/init (invariant 21), for Codex the thread
// settings and model/rerouted -- and the adapter answers it.  The pane
// shows whatever arrived last.
struct ModelChanged { std::string model; };

// Every change of mode, whoever made it: our own SetMode, or the CLI leaving
// plan mode by itself (invariant 20).  `id` is a Mode::id from Capabilities.
struct ModeChanged { std::string id; };

// How full the context window is after the newest request.
struct ContextUsed {
  long long tokens = 0;
  long long window = 0;  // 0 when not known
};

struct RateLimitChanged {
  LimitState state = LimitState::Ok;
  std::vector<LimitWindow> windows;
  // The two below are for a CLI that reports one limit at a time rather than
  // every window: Claude's rate_limit_event names the window it is about and
  // gives one reset time for the whole record.
  double used = -1;        // 0..1, when there are no windows to say it
  long long resetsAt = 0;  // when the limit this report is about resets
};

// The one reset worth saying, 0 when none is known.  While there is room it
// is the shortest window's: the weekly reset is the same all week, and it is
// the next few hours a reader plans by.  Once a limit is exhausted it is
// that limit's, since nothing else matters until then.  Not Claude's
// top-level resetsAt on its own, which follows the weekly window from its
// warning threshold on (claude-gui-lkk.70).
long long ResetToSay(const RateLimitChanged& limit);

// The longest window, when its reset is known and is not the one ResetToSay
// already says; nullptr otherwise.  Said last in the field, so that a reader
// who does not plan by the week has stopped listening before it.
const LimitWindow* LongResetToSay(const RateLimitChanged& limit);

// A request for the limits was answered without them: refused (signed out),
// or an account that has no plan limits (API key).  Also for the request the
// adapter makes at the start by itself, which is why the status bar ignores
// it -- it ends only a refresh someone asked for and is waiting to hear.
struct RateLimitUnavailable {};

// The CLI has finished starting: commands(), account() and the mode are now
// what they are going to be.  With a SessionStart hook that is twenty seconds
// in (invariant 17), so "not ready" is an ordinary state that has to be said.
struct Ready {};

// The start of a turn -- every turn, the reader's own as well as one the agent
// began by itself, because a task in the background finished.  Only the
// stream knows about the second kind, so it is the stream that says so
// (claude-gui-lkk.5.23); the pane ignores it for a turn it started itself.
struct TurnStarted {};

enum class TaskKind { Agent, Shell };

// Something that runs on without the turn: a subagent, or a command left
// running.  Claude starts a subagent in the background unless told not to,
// and Codex runs every subagent beside its parent, so this is the ordinary
// case and not an exotic one (tools/probe_subagents.notes.md,
// tools/probe_codex_subagents.notes.md).
struct BackgroundTask {
  std::string id;           // what the adapter would stop it by
  TaskKind kind = TaskKind::Agent;
  std::string description;  // as the CLI put it; may be empty
};

// Every task that runs now, the whole list each time, and only the ones that
// outlive a turn -- while a turn runs, "working" says enough.  The whole list
// and not what changed, because Claude sends it that way and the pane then has
// nothing to reconcile (claude-gui-b8n.2).  Codex sends no list; its adapter
// keeps one.
struct BackgroundTasksChanged { std::vector<BackgroundTask> tasks; };

// The answer to Backend::Background: whether anything went.  Its own event,
// because Claude answers success either way -- a command in the foreground
// becomes something it can move only seconds after it started, and a request
// before that does nothing (fg-bash, tools/probe_subagents.notes.md).
struct BackgroundMoved { bool moved = false; };

enum class TurnOutcome { Completed, Interrupted, Failed };

// The end of a turn, and the only thing that ends one.  An interruption ends
// with this too, never with the request to interrupt (invariant 1).
struct TurnEnded {
  TurnOutcome outcome = TurnOutcome::Completed;
  // A prompt sent during this turn was not taken into it, and the agent goes
  // straight on with a turn for it -- also after an interruption, which ends
  // the turn and not the prompts sent after it.  The pane stays busy; the next
  // TurnStarted belongs to that prompt, not to the agent.
  bool more = false;
};

// Session totals so far.  An event of its own and not part of TurnEnded,
// because when it comes differs: Claude says it in the turn's `result`, Codex
// after every request to the model.  The pane keeps the newest.
struct UsageChanged { Usage usage; };

// The CLI's process ended without being asked to: it refused its arguments,
// crashed, or was killed.  The last event of a session -- nothing comes after
// it, and a turn that was running is over without a TurnEnded of its own.
// Never sent for an end that Stop asked for.
//
// errorOutput is what the CLI wrote to stderr, as it came (UTF-8 from both
// CLIs), and may be empty; a long one has lost its middle.  It is the only
// place a CLI says why it would not start (invariants 14 and 16), so it is
// shown, not interpreted.
struct SessionEnded {
  bool exitCodeKnown = false;
  unsigned long exitCode = 0;
  std::string errorOutput;
};

// The CLI is not signed in to its account, and no turn will get anywhere
// until it is.  The process runs on: it is a state, not an end, which is why
// this is not SessionEnded.  When it comes differs per CLI -- Codex says so
// before the first turn, Claude only once a prompt is sent
// (tools/probe_noauth.notes.md) -- and it may come more than once.
struct SignInRequired {};

// The folder a CLI reads its sign-in and settings from, and the variable that
// moves it.  Not an event: Capabilities carries it, and the transcript names
// it under SignInRequired and SessionEnded, because a CLI that does not see
// the home the reader thinks it has looks signed out, or hangs, and nothing
// else says so (claude-gui-lkk.73).
struct ConfigHome {
  std::wstring variable;  // "CODEX_HOME"; empty when the CLI has none
  // Empty with fromVariable: the variable is set to nothing.  Empty without
  // it: not even the default can be found, and nothing is said.
  std::wstring path;
  // Whether `path` came from `variable` rather than the default.
  bool fromVariable = false;
};

// The answer to Backend::StartSignIn: where the reader goes to sign in.  Both
// CLIs sign in through a web page and neither needs a console
// (tools/probe_noauth.notes.md), but the page asks for different things.
// Codex's page comes back to the CLI by itself; its device flow, off by
// default in ChatGPT security settings, would show a code here that the
// reader types on the page.  Claude's page shows a code that the reader
// brings back, by Backend::SubmitSignInCode.
struct SignInPrompt {
  std::string url;
  std::string userCode;  // to type on the page; empty when there is none
  bool wantsCode = false;  // the page gives a code to hand back
};

// The end of a sign-in, whichever way: signed in, refused, cancelled.  Exactly
// one for each SignInPrompt, and one without a prompt when the sign-in could
// not even begin.  `error` is the CLI's own words, shown and not interpreted.
struct SignInFinished {
  bool signedIn = false;
  std::string error;
};

// A record the adapter did not recognise.  Not an error; the soak counts them
// so a new record type is noticed by us and not by a user.
struct Unrecognised { std::string type; };

using Event = std::variant<AssistantText, Thinking, ThinkingTick,
                           ToolCallStarted, ToolCallFinished, ToolCallChanged,
                           ToolDenied,
                           QuestionByPrompt, UserPrompt, PromptAnchored,
                           PromptUnanchored, Interrupted, WorkingDirectory,
                           ModelChanged, ModeChanged, ContextUsed,
                           UsageChanged, RateLimitChanged,
                           RateLimitUnavailable, Ready, TurnStarted,
                           TurnEnded, BackgroundTasksChanged, BackgroundMoved,
                           SessionEnded, SignInRequired, SignInPrompt,
                           SignInFinished, Unrecognised>;

}  // namespace agent

#endif
