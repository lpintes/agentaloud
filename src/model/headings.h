#ifndef MODEL_HEADINGS_H
#define MODEL_HEADINGS_H

// H, Shift+H, 1 to 6 and Shift+1 to Shift+6 (claude-gui-lkk.107): headings
// in the transcript, the way NVDA's browse mode jumps through a page's.
//
// Two kinds.  A prompt and an answer drawn with kHeadingMark in front
// (`heading-marks`) are level one -- only then: with the setting off the
// transcript shows no heading there, and P and A reach them anyway.  And the
// ATX headings in the markdown of each block's body: up to three blanks,
// one to six "#", then a blank or the end of the line.  Not inside a fenced
// block, where "#" is a comment.  Underlined (setext) headings are not read:
// models write "---" under a paragraph as a rule, not as a heading.

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace model {

class Transcript;

struct Heading {
  size_t line = 0;   // where the heading's line starts, where the caret goes
  size_t level = 0;  // 1 to 6
};

// Every heading in `text`, in order.
std::vector<Heading> FindHeadings(const std::wstring& text);

// The headings of every block as it is on screen, offsets into
// Transcript::Text(); a collapsed block offers only its heading mark.  One
// heading a line: an answer that opens with "## " has the mark in front of
// it on that line, which makes the line level one.
std::vector<Heading> FindHeadings(const Transcript& transcript);

// The first heading whose line starts after `offset`, of `level`, or of any
// level when `level` is 0.
std::optional<size_t> NextHeading(const std::vector<Heading>& headings,
                                  size_t offset, size_t level);

// The last such heading whose line starts before the line `offset` is on in
// `text`: the caret anywhere on a heading's line is on that heading.
std::optional<size_t> PreviousHeading(const std::vector<Heading>& headings,
                                      const std::wstring& text, size_t offset,
                                      size_t level);

}  // namespace model

#endif
