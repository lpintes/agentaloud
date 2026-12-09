#include "model/headings.h"

#include <algorithm>

#include "model/code.h"
#include "model/transcript.h"

namespace model {

namespace {

size_t LineStart(const std::wstring& text, size_t offset) {
  if (offset == 0) return 0;
  const size_t newline = text.rfind(L'\n', offset - 1);
  return newline == std::wstring::npos ? 0 : newline + 1;
}

// The level of an ATX heading on the line from `start` to `end`, or 0.
size_t Level(const std::wstring& text, size_t start, size_t end) {
  size_t at = start;
  while (at < end && at - start < 4 && text[at] == L' ') ++at;
  if (at - start > 3) return 0;  // four blanks are indented code
  size_t level = 0;
  while (at < end && text[at] == L'#') {
    ++level;
    ++at;
  }
  if (level == 0 || level > 6) return 0;
  if (at < end && text[at] != L' ' && text[at] != L'\t') return 0;
  return level;
}

}  // namespace

std::vector<Heading> FindHeadings(const std::wstring& text) {
  std::vector<CodeSpan> fences;
  for (CodeSpan& span : FindCode(text)) {
    if (span.fenced) fences.push_back(std::move(span));
  }
  std::vector<Heading> headings;
  for (size_t start = 0; start <= text.size();) {
    size_t end = text.find(L'\n', start);
    if (end == std::wstring::npos) end = text.size();
    const bool fenced = std::any_of(
        fences.begin(), fences.end(), [start](const CodeSpan& span) {
          return start >= span.start && start < span.start + span.length;
        });
    if (!fenced) {
      const size_t level = Level(text, start, end);
      if (level != 0) headings.push_back({start, level});
    }
    if (end == text.size()) break;
    start = end + 1;
  }
  return headings;
}

std::vector<Heading> FindHeadings(const Transcript& transcript) {
  const std::wstring& text = transcript.Text();
  const std::wstring mark = kHeadingMark;
  std::vector<Heading> headings;
  for (const Block& block : transcript.blocks()) {
    // The mark is drawn by LinePrefix, collapsed or not; checked in the
    // buffer, so that a heading the transcript does not show is not found.
    const bool marked = transcript.LinePrefix(block).compare(0, mark.size(),
                                                             mark) == 0 &&
                        text.compare(block.start, mark.size(), mark) == 0;
    if (marked) headings.push_back({block.start, 1});
    const std::optional<size_t> bodyStart = BodyOnScreen(transcript, block);
    if (!bodyStart.has_value()) continue;
    for (const Heading& heading : FindHeadings(block.body)) {
      // The line and not the body: on the first line of the body the
      // speaker's name stands in front, as for tables and lists.
      const size_t line = LineStart(text, *bodyStart + heading.line);
      if (marked && line == block.start) continue;
      headings.push_back({line, heading.level});
    }
  }
  return headings;
}

std::optional<size_t> NextHeading(const std::vector<Heading>& headings,
                                  size_t offset, size_t level) {
  for (size_t h = 0; h < headings.size(); ++h) {
    if (headings[h].line > offset &&
        (level == 0 || headings[h].level == level)) {
      return h;
    }
  }
  return std::nullopt;
}

std::optional<size_t> PreviousHeading(const std::vector<Heading>& headings,
                                      const std::wstring& text, size_t offset,
                                      size_t level) {
  const size_t here = LineStart(text, std::min(offset, text.size()));
  for (size_t h = headings.size(); h-- > 0;) {
    if (headings[h].line < here &&
        (level == 0 || headings[h].level == level)) {
      return h;
    }
  }
  return std::nullopt;
}

}  // namespace model
