#ifndef MODEL_LISTS_H
#define MODEL_LISTS_H

// I and Shift+I (claude-gui-lkk.103): markdown lists in the transcript, item
// by item, the way NVDA's browse mode jumps through list items in a page;
// comma leaves the innermost list as it leaves a table (model/tables.h).
//
// Found in the markdown of each block's body, as tables are, and read as
// models write lists rather than by every rule CommonMark has: an item is a
// line whose marker -- "-", "*", "+", or a number with "." or ")" -- is
// followed by a blank or the end of the line.  A list goes on over indented
// lines and over blank lines that are followed by another item or an indented
// line; any other line ends it.  An item indented further than the list it
// follows starts a list inside it.  A change of bullet or of the character
// after the number starts a new list, as CommonMark has it.  "- - -" is a
// line, not an item.  Nothing inside a fenced block is a list, unless the
// fence is indented under an item -- then it is part of that item.

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace model {

class Transcript;

struct ListItem {
  size_t line = 0;    // where the item's line starts
  size_t marker = 0;  // its marker, where the caret goes
};

struct List {
  // From the start of the first item's line to the end of the last line the
  // list has, without the blank lines after it.  A nested list lies inside
  // the item it is in, and so inside its parent's range.
  size_t start = 0;
  size_t end = 0;
  std::vector<ListItem> items;  // its own, not those of a list inside it
};

// Every list in `text`, in the order they start; a nested list after its
// parent.
std::vector<List> FindLists(const std::wstring& text);

// The lists of every block as it is on screen, offsets into
// Transcript::Text().  A collapsed block offers none.  A list that opens a
// body starts, with its first item's line, where the line does -- in front
// of the speaker's name drawn before it, as a table does.
std::vector<List> FindLists(const Transcript& transcript);

// The innermost list `offset` is in, between its start and its end.
std::optional<size_t> ListAt(const std::vector<List>& lists, size_t offset);

// L and Shift+L (claude-gui-lkk.106), NVDA's list keys.  A nested list is a
// list of its own, as in NVDA.  The first list that starts after `offset`:
// from a list's first item that is the one after it, or the list inside it.
std::optional<size_t> NextList(const std::vector<List>& lists, size_t offset);

// The last list that starts before the line `offset` is on in `text`.  From
// an item below the first that is the caret's own list -- the innermost, the
// one that started last -- as Shift+T goes back to the table's header.
std::optional<size_t> PreviousList(const std::vector<List>& lists,
                                   const std::wstring& text, size_t offset);

struct ItemPosition {
  size_t list = 0;
  size_t item = 0;
};

// The first item whose line starts after `offset`, nested or not.
std::optional<ItemPosition> NextItem(const std::vector<List>& lists,
                                     size_t offset);

// The last item whose line starts before the line `offset` is on in `text`.
// The caret on an item's marker, or anywhere on its line, is on that item,
// and going back from it goes to the one before.
std::optional<ItemPosition> PreviousItem(const std::vector<List>& lists,
                                         const std::wstring& text,
                                         size_t offset);

}  // namespace model

#endif
