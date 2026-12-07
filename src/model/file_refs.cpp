#include "model/file_refs.h"

#include <algorithm>

#include "model/links.h"
#include "model/transcript.h"
#include "model/utf.h"

namespace model {

namespace {

bool IsAsciiLetter(wchar_t c) {
  return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
}

bool IsDigit(wchar_t c) { return c >= L'0' && c <= L'9'; }

bool IsSeparator(wchar_t c) { return c == L'/' || c == L'\\'; }

// What cannot be in a path as a model writes one, and so ends it.  Windows
// forbids <>|"*? anyway; brackets, commas and "=" are allowed there but in
// text they are markdown's "[x](path)", a sentence's "(see x.cpp)", a list
// and "--file=x.cpp" far more often than a file's name.
bool Stops(wchar_t c) {
  if (c <= L' ' || c == 0x7F || c == 0xA0) return true;
  switch (c) {
    case L'"': case L'\'': case L'`': case L'<': case L'>': case L'|':
    case L'(': case L')': case L'[': case L']': case L'{': case L'}':
    case L',': case L';': case L'*': case L'?': case L'!': case L'=':
    case 0x2018: case 0x2019: case 0x201A: case 0x201C: case 0x201D:
    case 0x201E: case 0x00AB: case 0x00BB:
      return true;
    default:
      return false;
  }
}

// "name.ext" with a letter in the extension: x.cpp, Makefile.am, .gitignore.
// Not 3.14, not "...".
bool HasExtension(const std::wstring& path) {
  const size_t slash = path.find_last_of(L"/\\");
  const size_t name = slash == std::wstring::npos ? 0 : slash + 1;
  const size_t dot = path.rfind(L'.');
  if (dot == std::wstring::npos || dot < name || dot + 1 >= path.size()) {
    return false;
  }
  bool letter = false;
  for (size_t i = dot + 1; i < path.size(); ++i) {
    const wchar_t c = path[i];
    if (IsAsciiLetter(c)) {
      letter = true;
    } else if (!IsDigit(c) && c != L'_' && c != L'-') {
      return false;
    }
  }
  return letter;
}

// The colon is the drive's or it is not a path: "Note:x/y", "C++:a.b".
bool ColonsFit(const std::wstring& path) {
  for (size_t i = 0; i < path.size(); ++i) {
    if (path[i] != L':') continue;
    const bool drive = i == 1 && IsAsciiLetter(path[0]) &&
                       path.size() > 2 && IsSeparator(path[2]);
    if (!drive) return false;
  }
  return true;
}

std::wstring Normalize(std::wstring path) {
  // A JSON string or a C literal doubles every backslash.  Two in a row are
  // never what a Windows path means, a UNC prefix aside -- and a share is not
  // a place this window opens files from.
  for (size_t at = 0; (at = path.find(L"\\\\", at)) != std::wstring::npos;) {
    path.erase(at, 1);
    ++at;
  }
  // Git Bash, which both CLIs run commands in: "/c/vcs/x" is "C:/vcs/x".
  if (path.size() >= 3 && path[0] == L'/' && IsAsciiLetter(path[1]) &&
      path[2] == L'/') {
    path = std::wstring(1, static_cast<wchar_t>(path[1] & ~0x20)) + L":" +
           path.substr(2);
  }
  return path;
}

// The candidate in text[start, end), or nothing.
std::optional<FileRef> Candidate(const std::wstring& text, size_t start,
                                 size_t end) {
  // What ends a sentence or follows a compiler's line and column: "x.cpp.",
  // "x.cpp:42:7:".
  auto trim = [&text, start](size_t& at) {
    while (at > start && (text[at - 1] == L'.' || text[at - 1] == L':')) --at;
  };
  trim(end);
  size_t pathEnd = end;
  size_t line = 0;
  // ":line" or ":line:column" -- the line is the first number.
  for (int group = 0; group < 2; ++group) {
    size_t digits = pathEnd;
    while (digits > start && IsDigit(text[digits - 1])) --digits;
    if (digits == pathEnd || digits == start || text[digits - 1] != L':') break;
    line = std::stoul(text.substr(digits, std::min<size_t>(pathEnd - digits, 9)));
    pathEnd = digits - 1;
  }
  if (pathEnd <= start) return std::nullopt;
  const std::wstring raw = text.substr(start, pathEnd - start);
  if (!ColonsFit(raw)) return std::nullopt;
  if (std::none_of(raw.begin(), raw.end(), [](wchar_t c) {
        return IsAsciiLetter(c) || IsDigit(c) || c > 0x7F;
      })) {
    return std::nullopt;
  }
  const bool separator = raw.find_first_of(L"/\\") != std::wstring::npos;
  if (!separator && !HasExtension(raw)) return std::nullopt;
  return FileRef{start, end - start, Normalize(raw), line};
}

}  // namespace

std::vector<FileRef> FindFileRefs(const std::wstring& text) {
  const std::vector<Link> links = FindLinks(text);
  std::vector<FileRef> refs;
  size_t at = 0;
  while (at < text.size()) {
    if (Stops(text[at])) {
      ++at;
      continue;
    }
    size_t end = at;
    while (end < text.size() && !Stops(text[end])) ++end;
    const bool inLink = std::any_of(
        links.begin(), links.end(), [at, end](const Link& link) {
          return at < link.start + link.length && link.start < end;
        });
    // "file:///c:/x", "ftp://host/x": a scheme of some kind, not a path.
    const bool scheme =
        text.substr(at, end - at).find(L"://") != std::wstring::npos;
    if (!inLink && !scheme) {
      if (std::optional<FileRef> ref = Candidate(text, at, end)) {
        refs.push_back(std::move(*ref));
      }
    }
    at = end;
  }
  return refs;
}

std::optional<FileRef> FileRefAt(const std::wstring& text, size_t offset) {
  for (const FileRef& ref : FindFileRefs(text)) {
    if (offset >= ref.start && offset < ref.start + ref.length) return ref;
  }
  return std::nullopt;
}

std::vector<FileRef> DistinctFileRefs(const std::wstring& text) {
  std::vector<FileRef> distinct;
  for (const FileRef& ref : FindFileRefs(text)) {
    const bool seen = std::any_of(
        distinct.begin(), distinct.end(), [&ref](const FileRef& other) {
          return other.path == ref.path && other.line == ref.line;
        });
    if (!seen) distinct.push_back(ref);
  }
  return distinct;
}

std::wstring FileRefLabel(const FileRef& ref) {
  return ref.line == 0 ? ref.path
                       : ref.path + L":" + std::to_wstring(ref.line);
}

bool DecodeTextFile(std::string_view bytes, std::wstring* text) {
  if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF &&
      static_cast<unsigned char>(bytes[1]) == 0xFE) {
    std::wstring wide;
    for (size_t i = 2; i + 1 < bytes.size(); i += 2) {
      wide.push_back(static_cast<wchar_t>(
          static_cast<unsigned char>(bytes[i]) |
          (static_cast<unsigned char>(bytes[i + 1]) << 8)));
    }
    if (wide.find(L'\0') != std::wstring::npos) return false;
    *text = NormalizeNewlines(std::move(wide));
    return true;
  }
  if (bytes.find('\0') != std::string_view::npos) return false;
  if (bytes.size() >= 3 && bytes.substr(0, 3) == "\xEF\xBB\xBF") {
    bytes.remove_prefix(3);
  }
  *text = NormalizeNewlines(Utf16FromUtf8(bytes));
  return true;
}

size_t LineOffset(const std::wstring& text, size_t line) {
  size_t offset = 0;
  for (size_t current = 1; current < line; ++current) {
    const size_t next = text.find(L'\n', offset);
    if (next == std::wstring::npos) break;
    offset = next + 1;
  }
  return offset;
}

}  // namespace model
