#include "model/tables.h"

#include <algorithm>

#include "model/code.h"
#include "model/transcript.h"

namespace model {

namespace {

bool IsBlank(wchar_t c) { return c == L' ' || c == L'\t'; }

size_t SkipBlanks(const std::wstring& text, size_t at, size_t end) {
  while (at < end && IsBlank(text[at])) ++at;
  return at;
}

size_t TrimEnd(const std::wstring& text, size_t start, size_t end) {
  while (end > start && IsBlank(text[end - 1])) --end;
  return end;
}

bool IsPipe(const std::wstring& text, size_t at) {
  return text[at] == L'|' && (at == 0 || text[at - 1] != L'\\');
}

std::wstring Unescape(std::wstring text) {
  for (size_t at = text.find(L"\\|"); at != std::wstring::npos;
       at = text.find(L"\\|", at + 1)) {
    text.erase(at, 1);
  }
  return text;
}

// The cell [area, close) of a line, close being its closing pipe or the end
// of what the line says.
TableCell MakeCell(const std::wstring& text, size_t area, size_t close) {
  TableCell cell;
  cell.area = area;
  const size_t start = SkipBlanks(text, area, close);
  const size_t end = TrimEnd(text, start, close);
  cell.start = start;
  cell.length = end - start;
  cell.text = Unescape(text.substr(start, end - start));
  return cell;
}

// The line [start, end) split at its pipes; no cells when it has none.
TableRow SplitRow(const std::wstring& text, size_t start, size_t end) {
  TableRow row;
  row.start = start;
  row.end = end;
  const size_t first = SkipBlanks(text, start, end);
  const size_t last = TrimEnd(text, first, end);
  if (first == last) return row;
  bool any = false;
  for (size_t at = first; at < last; ++at) {
    if (IsPipe(text, at)) {
      any = true;
      break;
    }
  }
  if (!any) return row;
  size_t area = IsPipe(text, first) ? first + 1 : first;
  for (size_t at = area; at < last; ++at) {
    if (!IsPipe(text, at)) continue;
    row.cells.push_back(MakeCell(text, area, at));
    area = at + 1;
  }
  // A last cell without a closing pipe; a line that ends in one has none.
  if (area < last) row.cells.push_back(MakeCell(text, area, last));
  return row;
}

// ":---", "---:", ":-:" and the like, in every cell.
bool IsDelimiter(const TableRow& row) {
  if (row.cells.empty()) return false;
  for (const TableCell& cell : row.cells) {
    const std::wstring& t = cell.text;
    size_t at = 0;
    size_t end = t.size();
    if (at < end && t[at] == L':') ++at;
    if (end > at && t[end - 1] == L':') --end;
    if (at == end) return false;
    for (size_t i = at; i < end; ++i) {
      if (t[i] != L'-') return false;
    }
  }
  return true;
}

struct Line {
  size_t start = 0;
  size_t end = 0;
};

}  // namespace

std::vector<Table> FindTables(const std::wstring& text) {
  std::vector<Line> lines;
  for (size_t start = 0;;) {
    const size_t end = text.find(L'\n', start);
    if (end == std::wstring::npos) {
      lines.push_back({start, text.size()});
      break;
    }
    lines.push_back({start, end});
    start = end + 1;
  }
  std::vector<CodeSpan> fences;
  for (CodeSpan& span : FindCode(text)) {
    if (span.fenced) fences.push_back(std::move(span));
  }
  auto fenced = [&fences](const Line& line) {
    for (const CodeSpan& span : fences) {
      if (line.start >= span.start && line.start < span.start + span.length) {
        return true;
      }
    }
    return false;
  };

  std::vector<Table> tables;
  for (size_t i = 0; i + 1 < lines.size();) {
    if (fenced(lines[i]) || fenced(lines[i + 1])) {
      ++i;
      continue;
    }
    TableRow header = SplitRow(text, lines[i].start, lines[i].end);
    TableRow delimiter = SplitRow(text, lines[i + 1].start, lines[i + 1].end);
    if (header.cells.empty() || !IsDelimiter(delimiter) ||
        delimiter.cells.size() != header.cells.size()) {
      ++i;
      continue;
    }
    const size_t columns = header.cells.size();
    Table table;
    table.start = lines[i].start;
    table.end = lines[i + 1].end;
    table.delimiter = std::move(delimiter);
    table.rows.push_back(std::move(header));
    size_t next = i + 2;
    for (; next < lines.size() && !fenced(lines[next]); ++next) {
      TableRow row = SplitRow(text, lines[next].start, lines[next].end);
      if (row.cells.empty()) break;
      if (row.cells.size() > columns) row.cells.resize(columns);
      // A cell the model left out sits where the line stops saying
      // anything: the caret sent to it lands after the last one written.
      const size_t stop = TrimEnd(text, row.start, row.end);
      while (row.cells.size() < columns) {
        row.cells.push_back({stop, stop, 0, std::wstring()});
      }
      table.end = row.end;
      table.rows.push_back(std::move(row));
    }
    tables.push_back(std::move(table));
    i = next;
  }
  return tables;
}

std::vector<Table> FindTables(const Transcript& transcript) {
  std::vector<Table> tables;
  for (const Block& block : transcript.blocks()) {
    const std::optional<size_t> bodyStart = BodyOnScreen(transcript, block);
    if (!bodyStart.has_value()) continue;
    for (Table& table : FindTables(block.body)) {
      const size_t shift = *bodyStart;
      table.start += shift;
      table.end += shift;
      auto move = [shift](TableRow& row) {
        row.start += shift;
        row.end += shift;
        for (TableCell& cell : row.cells) {
          cell.area += shift;
          cell.start += shift;
        }
      };
      move(table.delimiter);
      for (TableRow& row : table.rows) move(row);
      // A table that opens the body shares its header line with the
      // speaker's name, and A puts the caret in front of that name: the
      // whole line is the header row, or the reader on it is "not in a
      // table" while hearing its header.
      const std::wstring& text = transcript.Text();
      const size_t newline =
          table.start == 0 ? std::wstring::npos
                           : text.rfind(L'\n', table.start - 1);
      const size_t line = newline == std::wstring::npos ? 0 : newline + 1;
      table.start = line;
      table.rows[0].start = line;
      tables.push_back(std::move(table));
    }
  }
  return tables;
}

std::optional<size_t> NextTable(const std::vector<Table>& tables,
                                size_t offset) {
  for (size_t t = 0; t < tables.size(); ++t) {
    if (tables[t].start > offset) return t;
  }
  return std::nullopt;
}

std::optional<size_t> PreviousTable(const std::vector<Table>& tables,
                                    const std::wstring& text, size_t offset) {
  offset = std::min(offset, text.size());
  const size_t newline =
      offset == 0 ? std::wstring::npos : text.rfind(L'\n', offset - 1);
  const size_t here = newline == std::wstring::npos ? 0 : newline + 1;
  for (size_t t = tables.size(); t-- > 0;) {
    if (tables[t].start < here) return t;
  }
  return std::nullopt;
}

std::optional<CellPosition> CellAt(const std::vector<Table>& tables,
                                   size_t offset) {
  auto column = [offset](const TableRow& row) {
    size_t found = 0;
    for (size_t c = 0; c < row.cells.size(); ++c) {
      if (row.cells[c].area <= offset) found = c;
    }
    return found;
  };
  for (size_t t = 0; t < tables.size(); ++t) {
    const Table& table = tables[t];
    if (offset < table.start || offset > table.end) continue;
    for (size_t r = 0; r < table.rows.size(); ++r) {
      const TableRow& row = table.rows[r];
      if (offset >= row.start && offset <= row.end) {
        return CellPosition{t, r, column(row)};
      }
    }
    // Only the delimiter row is left.  Its cells are as many as the
    // header's, so its column is one the header has.
    return CellPosition{t, 0, column(table.delimiter)};
  }
  return std::nullopt;
}

std::optional<CellPosition> MoveInTable(const std::vector<Table>& tables,
                                        CellPosition from, TableMove move) {
  if (from.table >= tables.size()) return std::nullopt;
  const Table& table = tables[from.table];
  const size_t rows = table.rows.size();
  const size_t columns = table.rows[0].cells.size();
  CellPosition to = from;
  switch (move) {
    case TableMove::Left:
      if (from.column == 0) return std::nullopt;
      --to.column;
      break;
    case TableMove::Right:
      if (from.column + 1 >= columns) return std::nullopt;
      ++to.column;
      break;
    case TableMove::Up:
      if (from.row == 0) return std::nullopt;
      --to.row;
      break;
    case TableMove::Down:
      if (from.row + 1 >= rows) return std::nullopt;
      ++to.row;
      break;
    case TableMove::FirstColumn: to.column = 0; break;
    case TableMove::LastColumn: to.column = columns - 1; break;
    case TableMove::FirstRow: to.row = 0; break;
    case TableMove::LastRow: to.row = rows - 1; break;
  }
  if (to.row == from.row && to.column == from.column) return std::nullopt;
  return to;
}

}  // namespace model
