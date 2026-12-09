#ifndef MODEL_TABLES_H
#define MODEL_TABLES_H

// Ctrl+Alt+arrows (claude-gui-lkk.103): markdown tables in the transcript,
// cell by cell, the way NVDA's browse mode moves through a table in a page.
// A table in markdown is a grid only to the eye; read line by line it is a
// row of pipes and words, and the column a word is in is lost by the third
// row.
//
// Found in the markdown of each block's body, as code is (model/code.h), and
// read as GitHub writes tables, which is what models write: a header row, a
// delimiter row of dashes under it with the same number of cells, then rows
// until a line without a pipe.  The pipes at either end are optional.  A pipe
// is a cell boundary unless it is escaped, inside inline code too -- that is
// GitHub's rule, and a model that means a pipe in a cell escapes it.  Nothing
// inside a fenced block is a table.

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace model {

class Transcript;

struct TableCell {
  // Where the cell's part of its line begins: just after the pipe in front
  // of it, or the start of the line for a first cell without one.  The caret
  // anywhere from here up to and including the cell's closing pipe is in it.
  size_t area = 0;
  // The first character of what the cell says, where the caret goes; on the
  // closing pipe of a cell that says nothing.
  size_t start = 0;
  size_t length = 0;
  std::wstring text;  // trimmed, an escaped pipe unescaped
};

struct TableRow {
  size_t start = 0;  // the line, without its newline
  size_t end = 0;
  // As many as the header has: a short row is padded with empty cells at
  // its end, a long one loses what does not fit, as GitHub shows them.
  std::vector<TableCell> cells;
};

struct Table {
  // From the start of the header line to the end of the last row, the
  // delimiter row inside.
  size_t start = 0;
  size_t end = 0;
  std::vector<TableRow> rows;  // rows[0] is the header; no delimiter row
  // Kept for CellAt only: the caret on it is in the header row, in the
  // column of the dashes it is on.
  TableRow delimiter;
};

// Every table in `text`, in order.
std::vector<Table> FindTables(const std::wstring& text);

// The tables of every block as it is on screen, offsets into
// Transcript::Text().  A collapsed block offers none.  A table that opens a
// body starts, with its header row, where the line does -- in front of the
// speaker's name drawn before it.
std::vector<Table> FindTables(const Transcript& transcript);

struct CellPosition {
  size_t table = 0;
  size_t row = 0;
  size_t column = 0;
};

// The cell `offset` is in.  The delimiter row counts as the header: it is
// the line the reader reaches by going down from the header.  The caret at
// the very end of a row's line is in its last cell.
std::optional<CellPosition> CellAt(const std::vector<Table>& tables,
                                   size_t offset);

// T and Shift+T (claude-gui-lkk.105), NVDA's table keys.  The first table
// that starts after `offset`: the caret inside a table goes to the one after
// it, not to its own header again.
std::optional<size_t> NextTable(const std::vector<Table>& tables,
                                size_t offset);

// The last table that starts before the line `offset` is on in `text`.  From
// a row below the header that is the table's own header: the reader who
// went down a table is taken back to where it says what its columns are.
// From the header line, the table before it.
std::optional<size_t> PreviousTable(const std::vector<Table>& tables,
                                    const std::wstring& text, size_t offset);

// NVDA's moves: one cell each way, and Home/End/PageUp/PageDown to the
// first and last column or row, keeping the other coordinate.
enum class TableMove { Left, Right, Up, Down, FirstColumn, LastColumn,
                       FirstRow, LastRow };

// Where `move` takes the caret from `from`, or nothing at the edge of the
// table -- nothing wraps, as no letter key does either.  A move to where the
// caret already is (FirstRow on the first row) is an edge too: the reader
// is told so rather than hearing the same cell again as if it were new.
std::optional<CellPosition> MoveInTable(const std::vector<Table>& tables,
                                        CellPosition from, TableMove move);

}  // namespace model

#endif
