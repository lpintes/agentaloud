#ifndef UI_FILE_WINDOW_H
#define UI_FILE_WINDOW_H

// A file from the transcript, read-only, as an MDI child beside the sessions
// (claude-gui-lkk.7.10).  Alt+Enter on "src/x.cpp:42" opens it here with the
// caret on line 42.
//
// Ours and not the editor the system has for the extension: ShellExecute runs
// whatever it is given, a path in the transcript was written by a model, and
// ".bat" would be a program run from a chat.  And a window of ours is read the
// way the transcript is, with the caret where the line number said.
//
// Not a session: the frame keeps these apart from its sessions, and every key
// that belongs to a session says so when the active child is one of these.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <functional>
#include <string>

#include "ui/status_bar.h"
#include "win/window.h"

namespace ui {

class FileWindow : public win::Window {
 public:
  // Called from WM_DESTROY, as SessionWindow's: the frame lets go later.
  using Closed = std::function<void()>;

  ~FileWindow() override;

  // `path` absolute, `text` as model::DecodeTextFile made it.  The child
  // comes up maximized and active, with the caret on `line` (1-based; 0 is
  // the top).
  bool Open(HWND mdiClient, HINSTANCE instance, StatusBar* bar,
            const std::wstring& path, const std::wstring& text, size_t line,
            Closed closed);

  // As win::FolderKey has it, so that one file is one window.
  const std::wstring& key() const { return key_; }

  // The file asked for again, maybe with another line.  Before the window
  // comes forward, so that the line NVDA reads on the focus is that one.
  void GoToLine(size_t line);

  void OnDpiChanged();

 protected:
  LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) override;
  LRESULT Default(UINT message, WPARAM wParam, LPARAM lParam) const override;

 private:
  static LRESULT CALLBACK EditProc(HWND window, UINT message, WPARAM wParam,
                                   LPARAM lParam, UINT_PTR id, DWORD_PTR data);
  void Activated();
  void ApplyFont();

  StatusBar* bar_ = nullptr;
  HWND edit_ = nullptr;
  HFONT font_ = nullptr;
  std::wstring path_;
  std::wstring key_;
  std::wstring name_;
  std::wstring text_;
  Closed closed_;
};

}  // namespace ui

#endif
