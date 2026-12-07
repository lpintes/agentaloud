#include "win/paths.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <shlobj.h>

#include <cstdio>

namespace win {

std::wstring ExecutableDirectory() {
  std::wstring buffer(32768, L'\0');
  const DWORD length = GetModuleFileNameW(nullptr, buffer.data(),
                                          static_cast<DWORD>(buffer.size()));
  buffer.resize(length);
  const size_t slash = buffer.find_last_of(L"\\/");
  return slash == std::wstring::npos ? std::wstring() : buffer.substr(0, slash);
}

std::wstring RoamingAppData() {
  PWSTR path = nullptr;
  if (SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &path) != S_OK) {
    return {};
  }
  std::wstring result(path);
  CoTaskMemFree(path);
  return result;
}

std::wstring FolderName(std::wstring path) {
  while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
    path.pop_back();
  }
  const size_t slash = path.find_last_of(L"\\/");
  return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring FolderKey(std::wstring path) {
  for (auto& c : path) {
    if (c == L'/') c = L'\\';
  }
  while (!path.empty() && path.back() == L'\\') path.pop_back();
  if (!path.empty()) {
    CharUpperBuffW(path.data(), static_cast<DWORD>(path.size()));
  }
  return path;
}

bool ReadFileBytes(const std::wstring& path, std::string* out) {
  FILE* file = _wfopen(path.c_str(), L"rb");
  if (!file) return false;
  out->clear();
  char chunk[4096];
  size_t read = 0;
  while ((read = std::fread(chunk, 1, sizeof(chunk), file)) > 0) {
    out->append(chunk, read);
  }
  const bool ok = !std::ferror(file);
  std::fclose(file);
  return ok;
}

bool WriteFileBytes(const std::wstring& path, const std::string& bytes,
                    std::wstring* error) {
  const size_t slash = path.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    CreateDirectoryW(path.substr(0, slash).c_str(), nullptr);
  }
  const std::wstring temporary = path + L".tmp";
  const HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    *error = L"cannot create " + temporary + L" (error " +
             std::to_wstring(GetLastError()) + L")";
    return false;
  }
  DWORD written = 0;
  const bool wrote = WriteFile(file, bytes.data(),
                               static_cast<DWORD>(bytes.size()), &written,
                               nullptr) &&
                     written == bytes.size() && FlushFileBuffers(file);
  CloseHandle(file);
  if (!wrote) {
    DeleteFileW(temporary.c_str());
    *error = L"cannot write all of " + temporary;
    return false;
  }
  if (!MoveFileExW(temporary.c_str(), path.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    *error = L"cannot replace " + path + L" (error " +
             std::to_wstring(GetLastError()) + L")";
    DeleteFileW(temporary.c_str());
    return false;
  }
  return true;
}

bool CreateFolders(const std::wstring& path) {
  const int result = SHCreateDirectoryExW(nullptr, path.c_str(), nullptr);
  return result == ERROR_SUCCESS || result == ERROR_ALREADY_EXISTS ||
         result == ERROR_FILE_EXISTS;
}

std::wstring AbsolutePath(const std::wstring& base, const std::wstring& path) {
  if (path.empty()) return {};
  std::wstring joined = path;
  const bool drive = path.size() >= 3 && path[1] == L':' &&
                     (path[2] == L'\\' || path[2] == L'/');
  const bool rooted = path[0] == L'\\' || path[0] == L'/';
  // A rooted path without a drive is on the base's drive, as cmd reads it.
  if (!drive && !rooted) {
    joined = base + L"\\" + path;
  } else if (rooted && base.size() >= 2 && base[1] == L':') {
    joined = base.substr(0, 2) + path;
  }
  for (wchar_t& c : joined) {
    if (c == L'/') c = L'\\';
  }
  const DWORD needed = GetFullPathNameW(joined.c_str(), 0, nullptr, nullptr);
  if (needed == 0) return {};
  std::wstring full(needed, L'\0');
  const DWORD written =
      GetFullPathNameW(joined.c_str(), needed, full.data(), nullptr);
  if (written == 0 || written >= needed) return {};
  full.resize(written);
  return full;
}

bool IsFile(const std::wstring& path) {
  const DWORD attributes = GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

}  // namespace win
