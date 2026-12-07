#ifndef MODEL_TRANSCRIPT_H
#define MODEL_TRANSCRIPT_H

// The conversation as one block of text, plus the map that says which part of
// it is which.  Knows nothing about RichEdit, windows, or how any of it is
// drawn -- ui/transcript_view is the only thing that turns an offset here into
// a caret position.
//
// The buffer is std::wstring, that is UTF-16, and that is deliberate.  The
// view is a RichEdit and RichEdit counts in UTF-16 code units; keeping the
// buffer in UTF-8 would mean converting every offset on every navigation and
// every collapse, which is a class of off-by-a-few bug that would show up as
// the one thing this application exists to avoid -- a caret that lands in the
// wrong place.  The conversion happens once, when a block is built.
//
// Collapsing is done by rewriting the text, not by hiding it.  RichEdit can
// hide characters with CFE_HIDDEN, which would leave every offset alone and be
// much less work, but it is not established that a screen reader honours it --
// and if it does not, the failure is a "collapsed" block that gets read out in
// full, discovered by a user rather than by us.  Rewriting costs the range map
// below, which navigation and bookmarks need anyway, so it is paid for once.

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "agent/events.h"

namespace model {

enum class BlockKind {
  UserPrompt,        // what we typed; added locally, not read off the stream
  AssistantText,     // the answer
  PermissionDenied,  // a tool a rule would not let through
  Interrupted,       // the turn the reader stopped; added locally, like a prompt
  SessionEnded,      // the CLI exited unasked, with what it wrote to stderr
  SignInRequired,    // the CLI is not signed in; our sentence, not the CLI's
  Thinking,
  ToolUse,
  ToolResult,
};

// Content or mechanism.  Mechanism collapses by default; content never does.
// The split is not by length: a two-line tool call collapses and a long answer
// does not, because the question is what the text is for, not how big it is.
bool IsMechanism(BlockKind kind);

const wchar_t* KindLabel(BlockKind kind);

// Every line break becomes exactly one character, and it is '\n'.
//
// Not tidiness.  RichEdit stores a paragraph break as a single character and
// counts it as one, so text carrying "\r\n" would be two characters here and
// one there.  The map of block to character range is the whole basis of
// navigation, collapsing and bookmarks, so a drift of one character per line
// of tool output ends as a caret in the wrong place -- the exact failure this
// application exists to remove.  Tool output does carry "\r\n": it comes from
// Windows programs.
//
// It is public for the prompt: the edit box hands back "\r\n", and what goes
// to the agent has to be the text the transcript shows, or the session record
// on disk holds a different prompt from the one replayed into the transcript.
std::wstring NormalizeNewlines(std::wstring text);

// A tool call's arguments, written to be read rather than parsed: one field
// per line, the long ones (a command, a file's new contents, the two halves of
// an edit) as text of their own rather than as JSON.  Escapes are stripped and
// newlines normalised, like everything else that enters a block.
//
// It is public because the same call is shown twice -- the permission dialog
// puts it up before it runs, the transcript keeps it afterwards -- and those
// two must be the same text.  A reader who allows a command has to be allowing
// the one they are then going to read.
std::wstring RenderToolCall(const agent::ToolCall& call);

struct Block {
  // Assigned once and never changed.  The index of a block DOES change: a tool
  // result is inserted next to the call it belongs to, which pushes everything
  // after it down one.  Anything that has to name a block across time -- a
  // bookmark, the start of a turn -- names this and not the index.
  size_t id = 0;

  BlockKind kind = BlockKind::AssistantText;
  bool collapsed = false;
  // False when there is nothing behind the summary -- a tool result of one
  // short line is already shown whole, and offering to expand it would be
  // offering nothing.  SetCollapsed does nothing to such a block.
  bool collapsible = true;
  std::wstring summary;  // the single line shown when collapsed, no newline
  std::wstring body;     // the whole thing, may be many lines, no newline
  // A ToolUse as a saved file has it, heading included, no newline: the
  // summary and the body say the command or the path twice, which on screen
  // is a folded line and its unfolding, and in a file a line read twice.
  // Empty on every other kind.
  std::wstring fileText;
  std::string toolUseId; // ties ToolUse to its ToolResult; empty otherwise
  // Which tool this is.  Set on a ToolUse from the call, and on a ToolResult
  // copied off the call it is filed behind -- a result names only the call's
  // id.  The kind is here because what a result is worth showing depends on
  // it: "the file has been updated successfully" repeats the call and costs a
  // line, where the output of a shell command is the whole point.  The name is
  // for showing only.
  std::wstring toolName;
  agent::ToolKind toolKind = agent::ToolKind::Other;
  bool isError = false;
  // The subagent whose block this is, empty for the agent itself.  Set when
  // the block is made and never after: it is part of the rendered text.  A
  // result has its call's.
  std::wstring speaker;
  // The toolUseId of the call this block happened inside
  // (agent::ToolCallStarted::within); a result has its call's.  That call's
  // result is placed behind every such block.
  std::string within;
  // What a bookmark saved across a restart is anchored to: the block's own
  // record, by an id the CLI keeps in the history (agent::AssistantText::
  // sourceId), and the call's id for a ToolUse and a ToolResult -- which is
  // why the kind belongs to the anchor too, Codex gives the two one id.  The
  // id, never the place: a replayed history orders blocks differently from
  // the live run.  Empty for a block of our own making, and for a live prompt
  // until agent::PromptAnchored.
  std::string sourceId;
  // A live prompt the adapter said will never get a sourceId
  // (agent::PromptUnanchored).
  bool neverAnchored = false;

  // Offsets into Transcript::Text(), maintained by Transcript.  length always
  // includes the block's trailing newline, so the blocks tile the buffer with
  // no gaps -- which is what CheckInvariants() verifies.
  size_t start = 0;
  size_t length = 0;
};

// One replacement for the view to apply.  The view needs the minimal range
// because it has to restore the caret afterwards, and it can only do that if
// it knows exactly what moved.
struct Edit {
  size_t start = 0;
  size_t removed = 0;
  std::wstring inserted;

  bool empty() const { return removed == 0 && inserted.empty(); }
};

// Where Transcript::Find landed.  The offset is into the block's text as it
// reads EXPANDED, which is the text in the buffer only when the block is not
// collapsed -- the caller expands it first and then adds the block's start.
struct SearchHit {
  size_t index = 0;
  size_t offset = 0;
  bool wrapped = false;  // went past the end (or the start) to get here
};

// A level-one markdown heading, in front of "you: " and "<agent>: ".
inline constexpr wchar_t kHeadingMark[] = L"# ";

class Transcript {
 public:
  // Added when the prompt is sent, not when the stream echoes it back: the
  // text should appear the moment it is sent, and --replay-user-messages would
  // put it a round trip away.
  Edit AppendUserPrompt(const std::wstring& text);

  // The agent's name as a speaker -- agent::Capabilities::agentName, "claude"
  // or "codex".  Set once, before the first block: the prefix is part of the
  // rendered text, so changing it under existing blocks would move every
  // range after them without an edit to say so.  False, and nothing changed,
  // when blocks are already there.
  bool SetAgentName(const std::wstring& name);

  // Whether a prompt and an answer start with kHeadingMark, which makes the
  // speaker's line a markdown heading for a reader's markdown navigation
  // (`heading-marks`).  Set once, before the first block, for the reason
  // SetAgentName is; false and nothing changed when blocks are already there.
  bool SetHeadingMarks(bool on);

  // Where the agent keeps its sign-in -- agent::Capabilities::configHome.
  // Named in the SignInRequired and SessionEnded blocks made after this; the
  // default names nothing.
  void SetConfigHome(const agent::ConfigHome& home) { configHome_ = home; }

  // Who said it, written in front of the line: "<agent>: " and "you: ", and
  // "<subagent>: " in front of every block of a subagent, its tools as well;
  // empty for everything else.  Not part of the block's text -- the
  // transcript puts it in when it renders, and speech puts it in when it
  // announces, so a copy of the body stays free of it and the two never say a
  // different name for the same speaker.
  std::wstring SpeakerPrefix(const Block& block) const;

  // SpeakerPrefix with kHeadingMark in front of a prompt and an answer when
  // SetHeadingMarks says so -- what the transcript and the saved file write.
  // Speech announcing a block keeps SpeakerPrefix: it says who speaks, not a
  // line of the transcript.
  std::wstring LinePrefix(const Block& block) const;

  // A one-line mark where a turn was cut short.  Written by us rather than
  // read off the stream: the CLI does put a user record saying "[Request
  // interrupted by user]" on the wire, but Append() takes only tool results
  // out of user records, and widening that to text would let every synthetic
  // nudge the CLI writes in the user's name into the transcript.
  //
  // Without the mark an interrupted answer, read back later, is indis-
  // tinguishable from one that ended by itself -- it just stops.
  Edit AppendInterrupted();

  // One batch -- the events of one record, as an adapter translated them --
  // and zero or more blocks out of it, and therefore zero or more edits: a
  // batch carrying two tool results for two calls made in parallel writes into
  // two different places, and an Edit is one contiguous range by design -- the
  // view needs the minimal range to put the caret back.
  std::vector<Edit> Append(const std::vector<agent::Event>& events);

  Edit SetCollapsed(size_t index, bool collapsed);

  const std::wstring& Text() const { return text_; }
  const std::vector<Block>& blocks() const { return blocks_; }

  // The id the next block to be created will get.  Everything made from here
  // on has an id at least this large, which is how "the blocks of this turn"
  // is expressed without holding indices that move.
  size_t nextBlockId() const { return nextBlockId_; }
  std::optional<size_t> IndexOfId(size_t id) const;

  // Which block an offset falls in.  Blocks tile the buffer, so this always
  // answers unless the transcript is empty.
  std::optional<size_t> BlockAt(size_t offset) const;

  // Navigation for the single-letter keys.  All four take a caret offset and
  // return a block index, skipping the block the caret is already in.
  //
  // The predicate pair exists because one of the keys does not select a kind:
  // "!" looks for trouble, and trouble is either a PermissionDenied block or a
  // tool result with is_error set.  Rather than invent a kind that the stream
  // does not have, the caller says what it is looking for.
  using BlockPredicate = std::function<bool(const Block&)>;
  std::optional<size_t> NextWhere(size_t offset,
                                  const BlockPredicate& match) const;
  std::optional<size_t> PreviousWhere(size_t offset,
                                      const BlockPredicate& match) const;
  std::optional<size_t> NextOfKind(size_t offset, BlockKind kind) const;
  std::optional<size_t> PreviousOfKind(size_t offset, BlockKind kind) const;

  // The whole line an offset falls in, without its newline.  What a screen
  // reader would read out if the reader had arrowed onto that line themselves.
  std::wstring LineAt(size_t offset) const;

  // The first line of a block as it stands on screen -- the heading of a
  // collapsed one, "..., rozbalene" when it is open, the speaker prefix and
  // the opening line of an answer.  It is what a screen reader would read out
  // if the reader had arrowed onto that line themselves, and since NVDA says
  // nothing about a caret it did not move, every jump has to say it instead.
  std::wstring FirstLine(size_t index) const;

  // What a block reads as once expanded; its text in the buffer otherwise.
  // Find searches this, and a bookmark measured in the expanded form asks it
  // where the first line ends.
  std::wstring ExpandedText(size_t index) const;

  // Every block whole, in order -- what Ctrl+S writes to a file.  Whole
  // because collapsing is a state of reading, not of the content: a file with
  // a summary where the tool's output was would quietly be missing the part
  // that was folded away.  But not the screen's expanded form either: no
  // "rozbalené", a call's heading not repeated by its arguments, an output
  // under the bare word "výstup:", an empty line before a prompt and an
  // answer (FileText).
  std::wstring FullText() const;

  // Ctrl+F and F3.  Searches the blocks, not the buffer: a collapsed block
  // shows one line, and the tool output folded behind it is exactly what gets
  // searched for most.  Each block is searched as it would read expanded, so
  // a hit there means the caller has to expand it to show it.
  //
  // Starts just past the caret (just before it, backwards) and wraps round
  // once, so a single match is found again from anywhere -- with wrapped set,
  // because the reader has to hear that the search went round.  A match does
  // not span two blocks.
  //
  // `fold` makes the comparison case-blind, and must keep the length of the
  // text: the offsets it returns are offsets into the unfolded text.  It is
  // passed in because the only fold that knows Slovak is CharLowerBuffW, and
  // model/ does not pull in windows.h.
  using Fold = std::function<std::wstring(const std::wstring&)>;
  std::optional<SearchHit> Find(const std::wstring& needle, size_t caret,
                                bool backwards, const Fold& fold) const;

  // Records we did not recognise.  Not an error and not shown: Claude Code
  // gains record types between releases, and an application that stopped at
  // the first one would break on somebody else's schedule.  The soak tests
  // watch this so a new type is noticed by us and not by a user.
  size_t unknownCount() const { return unknownCount_; }
  const std::vector<std::string>& unknownTypes() const {
    return unknownTypes_;
  }

  // Every block accounted for, in order, tiling the buffer exactly.  Cheap
  // enough to call after every event in the tests.
  bool CheckInvariants(std::string* problem) const;

 private:
  Edit AppendBlocks(std::vector<Block> blocks);
  // The live prompt of this text that the CLI takes up next, or null.
  Block* PromptAwaitingAnchor(const std::string& utf8Text);
  void AnchorPrompt(const agent::PromptAnchored& anchored);
  // `at` is the index to insert before; past the end means append.
  Edit InsertBlocks(size_t at, std::vector<Block> blocks);
  // Where a result for this tool_use_id belongs: right behind the call, or
  // behind the last block that happened inside it.  Empty when the call is
  // not in the transcript, which happens when a tool was started before we
  // attached to the session.
  std::optional<size_t> PlaceForResult(const std::string& toolUseId) const;
  std::optional<size_t> IndexOfCall(const std::string& toolUseId) const;
  // The call a result answers.  nullptr when the call is not here, and then
  // the result is rendered as any tool's would be.
  const Block* CallFor(const std::string& toolUseId) const;
  std::wstring Render(const Block& block) const;
  // One block as FullText writes it.
  std::wstring FileText(const Block& block) const;
  // Writes the block at `index` again, after its summary, body or state
  // changed, and moves every block after it.
  Edit Rerender(size_t index);
  // Agent::ToolCallChanged.  Empty when the call is not here or reads the
  // same as before.
  Edit ReplaceToolCall(const agent::ToolCall& call);
  void NoteUnknown(const std::string& type);

  std::wstring text_;
  std::vector<Block> blocks_;
  size_t nextBlockId_ = 1;
  size_t unknownCount_ = 0;
  std::vector<std::string> unknownTypes_;
  // The project directory, out of system/init.  Kept only to take itself off
  // the front of the paths in tool summaries -- a summary is one line and the
  // part of a path worth hearing is the end.  Empty until the first init,
  // which is harmless: paths are then shortened from the left instead.
  std::wstring projectRoot_;
  // Neutral until the pane names the agent: model/ does not know which CLI
  // runs, and the tests that do not care get a word that names none.
  std::wstring agentName_ = L"agent";
  bool headingMarks_ = false;
  agent::ConfigHome configHome_;
};

// Where the body of `block` starts in transcript.Text(), when the body is on
// screen as it is.  The body is the end of what Render drew, before the
// block's newline, whatever stands in front of it -- a speaker's name, an
// expanded tool's heading.  Checked rather than trusted: a one-line error
// draws its summary instead, and a collapsed block shows only its summary.
// What is looked for in markdown (code, tables) is looked for in the body
// and not in the buffer, so that a name in front of the first line does not
// hide what that line starts with.
std::optional<size_t> BodyOnScreen(const Transcript& transcript,
                                   const Block& block);

}  // namespace model

#endif
