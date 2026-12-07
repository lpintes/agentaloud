#ifndef MODEL_FILE_REFS_H
#define MODEL_FILE_REFS_H

// Alt+Enter (claude-gui-lkk.7.10): paths to files in transcript text.
//
// Like model/links, found in text because nothing marks them: a path is what
// the model wrote in prose or in backticks, what a compiler printed, or a
// string in a tool's JSON.  This finds candidates and nothing more -- whether
// "and/or" or "e.g" is a file is for the disk to say, and only ui/ asks it,
// against the session's folder.  The candidates are therefore generous; the
// work here is where one ends and what at its end is a line number.
//
// A path with a space in it is not found: nothing in the text says whether
// the space is part of it.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace model {

struct FileRef {
  size_t start = 0;   // into the text searched
  size_t length = 0;  // the line suffix included: the caret on ":42" counts
  // As a Windows program can open it: a JSON string's doubled backslashes
  // made single, Git Bash's "/c/..." made "C:/...".  Relative or absolute.
  std::wstring path;
  size_t line = 0;    // 1-based, from "x.cpp:42" or "x.cpp:42:7"; 0 = none
};

// Every candidate in `text`, in order.  Addresses (model/links) are not:
// the path of https://host/src/x.cpp is the host's.
std::vector<FileRef> FindFileRefs(const std::wstring& text);

// The candidate `offset` falls in, as LinkAt: first character in, the one
// after the last out.
std::optional<FileRef> FileRefAt(const std::wstring& text, size_t offset);

// FindFileRefs, each path and line once, in the order they first appear.
std::vector<FileRef> DistinctFileRefs(const std::wstring& text);

// The text a list row shows: the path, ":line" when there is one.
std::wstring FileRefLabel(const FileRef& ref);

// The bytes of a file as the window shows them: UTF-8 with or without its
// byte order mark, UTF-16LE with one; every line break one "\n" (invariant
// 4).  False for what is not text -- a NUL anywhere in it, which no text file
// has and which would end the text the window is given (invariant 8).
bool DecodeTextFile(std::string_view bytes, std::wstring* text);

// Where line `line` (1-based) starts in `text`; past the last line, the start
// of the last one, and 0 for line 0.  Counted in the text and not asked of
// the window, which counts the lines it wraps.
size_t LineOffset(const std::wstring& text, size_t line);

}  // namespace model

#endif
