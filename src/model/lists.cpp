#include "model/lists.h"

#include <algorithm>

#include "model/code.h"
#include "model/transcript.h"

namespace model {

namespace {

bool IsBlank(wchar_t c) { return c == L' ' || c == L'\t'; }

struct Line {
  size_t start = 0;
  size_t end = 0;
};

// The columns of blank in front of what the line says, a tab to the next
// stop of four; `first` is where it starts saying it.
size_t Indent(const std::wstring& text, const Line& line, size_t* first) {
  size_t column = 0;
  size_t at = line.start;
  for (; at < line.end && IsBlank(text[at]); ++at) {
    column = text[at] == L'\t' ? column / 4 * 4 + 4 : column + 1;
  }
  *first = at;
  return column;
}

bool IsEmpty(const std::wstring& text, const Line& line) {
  size_t first = 0;
  Indent(text, line, &first);
  return first == line.end;
}

// "---", "* * *", "___": a line drawn across, which "- - -" would otherwise
// pass for an item that says "- -".
bool IsBreak(const std::wstring& text, size_t first, size_t end) {
  wchar_t mark = 0;
  size_t count = 0;
  for (size_t at = first; at < end; ++at) {
    const wchar_t c = text[at];
    if (IsBlank(c)) continue;
    if (c != L'-' && c != L'*' && c != L'_') return false;
    if (mark != 0 && c != mark) return false;
    mark = c;
    ++count;
  }
  return count >= 3;
}

struct Marker {
  size_t indent = 0;
  size_t at = 0;
  // The bullet, or the character after the number: a list is one kind.
  wchar_t kind = 0;
};

std::optional<Marker> ItemMarker(const std::wstring& text, const Line& line) {
  size_t first = 0;
  const size_t indent = Indent(text, line, &first);
  if (first == line.end) return std::nullopt;
  const wchar_t c = text[first];
  wchar_t kind = 0;
  size_t after = 0;
  if (c == L'-' || c == L'*' || c == L'+') {
    kind = c;
    after = first + 1;
  } else {
    // Nine digits at most, as CommonMark has it: a longer number is a
    // number in prose.
    size_t digits = 0;
    while (first + digits < line.end && digits < 10 &&
           text[first + digits] >= L'0' && text[first + digits] <= L'9') {
      ++digits;
    }
    if (digits == 0 || digits > 9 || first + digits >= line.end) {
      return std::nullopt;
    }
    kind = text[first + digits];
    if (kind != L'.' && kind != L')') return std::nullopt;
    after = first + digits + 1;
  }
  if (after < line.end && !IsBlank(text[after])) return std::nullopt;
  if (IsBreak(text, first, line.end)) return std::nullopt;
  return Marker{indent, first, kind};
}

size_t LineStart(const std::wstring& text, size_t offset) {
  if (offset == 0) return 0;
  const size_t newline = text.rfind(L'\n', offset - 1);
  return newline == std::wstring::npos ? 0 : newline + 1;
}

}  // namespace

std::vector<List> FindLists(const std::wstring& text) {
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
  auto marker = [&](const Line& line) -> std::optional<Marker> {
    if (fenced(line)) return std::nullopt;
    return ItemMarker(text, line);
  };

  std::vector<List> lists;
  // The lists the next line may still belong to, outermost first.
  struct Open {
    size_t list = 0;
    size_t indent = 0;
    wchar_t kind = 0;
  };
  std::vector<Open> open;
  auto extend = [&](const Line& line) {
    for (const Open& o : open) lists[o.list].end = line.end;
  };

  for (size_t i = 0; i < lines.size(); ++i) {
    const Line& line = lines[i];
    size_t first = 0;
    const size_t indent = Indent(text, line, &first);
    if (first == line.end) {
      if (open.empty()) continue;
      // A blank line between two items, or inside an item, is still the
      // list; the end is decided by what comes after it.
      size_t next = i + 1;
      while (next < lines.size() && IsEmpty(text, lines[next])) ++next;
      bool goesOn = false;
      if (next < lines.size()) {
        size_t nextFirst = 0;
        goesOn = Indent(text, lines[next], &nextFirst) > 0 ||
                 marker(lines[next]).has_value();
      }
      if (!goesOn) open.clear();
      continue;
    }
    const std::optional<Marker> item = marker(line);
    if (!item.has_value()) {
      if (open.empty()) continue;
      // Not CommonMark's lazy line: a paragraph or a heading right under a
      // list is, in what models write, the text after it.
      if (indent == 0) {
        open.clear();
        continue;
      }
      // Indented no further than a nested list's items, the line is the
      // item that list is in, and the nested list is over.
      while (open.size() > 1 && open.back().indent >= indent) open.pop_back();
      extend(line);
      continue;
    }
    while (!open.empty() && open.back().indent > item->indent) open.pop_back();
    if (!open.empty() && open.back().indent == item->indent) {
      if (open.back().kind == item->kind) {
        lists[open.back().list].items.push_back({line.start, item->at});
        extend(line);
        continue;
      }
      open.pop_back();
    }
    // Any deeper indent nests, even short of where the item above says
    // its text: models put "  - " under "1. " and mean it inside.
    List list;
    list.start = line.start;
    list.items.push_back({line.start, item->at});
    lists.push_back(std::move(list));
    open.push_back({lists.size() - 1, item->indent, item->kind});
    extend(line);
  }
  return lists;
}

std::vector<List> FindLists(const Transcript& transcript) {
  const std::wstring& text = transcript.Text();
  std::vector<List> lists;
  for (const Block& block : transcript.blocks()) {
    const std::optional<size_t> bodyStart = BodyOnScreen(transcript, block);
    if (!bodyStart.has_value()) continue;
    for (List& list : FindLists(block.body)) {
      list.end += *bodyStart;
      // The line and not the body: on the first line of the body the
      // speaker's name stands in front, and A leaves the caret there.
      for (ListItem& item : list.items) {
        item.marker += *bodyStart;
        item.line = LineStart(text, item.marker);
      }
      list.start = list.items[0].line;
      lists.push_back(std::move(list));
    }
  }
  return lists;
}

std::optional<size_t> ListAt(const std::vector<List>& lists, size_t offset) {
  // A nested list starts after the list it is in and ends no later.
  std::optional<size_t> found;
  for (size_t l = 0; l < lists.size(); ++l) {
    if (offset < lists[l].start || offset > lists[l].end) continue;
    if (!found.has_value() || lists[l].start >= lists[*found].start) found = l;
  }
  return found;
}

// Lists are in the order they start, a nested one after its parent, so the
// first and the last match are the nearest.
std::optional<size_t> NextList(const std::vector<List>& lists, size_t offset) {
  for (size_t l = 0; l < lists.size(); ++l) {
    if (lists[l].start > offset) return l;
  }
  return std::nullopt;
}

std::optional<size_t> PreviousList(const std::vector<List>& lists,
                                   const std::wstring& text, size_t offset) {
  const size_t here = LineStart(text, std::min(offset, text.size()));
  for (size_t l = lists.size(); l-- > 0;) {
    if (lists[l].start < here) return l;
  }
  return std::nullopt;
}

std::optional<ItemPosition> NextItem(const std::vector<List>& lists,
                                     size_t offset) {
  std::optional<ItemPosition> found;
  for (size_t l = 0; l < lists.size(); ++l) {
    for (size_t i = 0; i < lists[l].items.size(); ++i) {
      const size_t line = lists[l].items[i].line;
      if (line <= offset) continue;
      if (!found.has_value() ||
          line < lists[found->list].items[found->item].line) {
        found = ItemPosition{l, i};
      }
    }
  }
  return found;
}

std::optional<ItemPosition> PreviousItem(const std::vector<List>& lists,
                                         const std::wstring& text,
                                         size_t offset) {
  const size_t here = LineStart(text, std::min(offset, text.size()));
  std::optional<ItemPosition> found;
  for (size_t l = 0; l < lists.size(); ++l) {
    for (size_t i = 0; i < lists[l].items.size(); ++i) {
      const size_t line = lists[l].items[i].line;
      if (line >= here) continue;
      if (!found.has_value() ||
          line > lists[found->list].items[found->item].line) {
        found = ItemPosition{l, i};
      }
    }
  }
  return found;
}

}  // namespace model
