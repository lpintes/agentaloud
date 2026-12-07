#include "ui/file_window.h"

#include <commctrl.h>
#include <richedit.h>

#include "app_name.h"
#include "model/file_refs.h"
#include "ui/annotate.h"
#include "win/paths.h"

namespace ui {

namespace {

constexpr UINT_PTR kIdEdit = 1;

}  // namespace

FileWindow::~FileWindow() {
  if (font_) DeleteObject(font_);
}

bool FileWindow::Open(HWND mdiClient, HINSTANCE instance, StatusBar* bar,
                      const std::wstring& path, const std::wstring& text,
                      size_t line, Closed closed) {
  bar_ = bar;
  closed_ = std::move(closed);
  path_ = path;
  key_ = win::FolderKey(path);
  name_ = win::FolderName(path);
  text_ = text;
  // The styles of SessionWindow and for its reasons: maximized, no system
  // menu, WS_MAXIMIZEBOX so the client keeps it maximized.  The title is the
  // whole path, which is what the window menu lists.
  if (!CreateMdiChild(L"" APP_NAME L"File", mdiClient, path,
                      WS_MAXIMIZE | WS_MAXIMIZEBOX | WS_CLIPCHILDREN |
                          WS_CAPTION | WS_THICKFRAME | WS_VISIBLE)) {
    return false;
  }
  AnnotateGrouping(hwnd_, name_);
  // RichEdit and not EDIT, as the transcript: no 32k limit to raise, and the
  // text goes in with "\n" as the model keeps it (invariant 4).
  edit_ = CreateWindowExW(
      0, MSFTEDIT_CLASS, L"",
      WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | WS_TABSTOP |
          ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL |
          ES_NOHIDESEL,
      0, 0, 0, 0, hwnd_, reinterpret_cast<HMENU>(kIdEdit), instance, nullptr);
  if (!edit_) {
    SendMessageW(mdiClient, WM_MDIDESTROY, reinterpret_cast<WPARAM>(hwnd_), 0);
    return false;
  }
  ApplyFont();
  SendMessageW(edit_, EM_EXLIMITTEXT, 0, 0x7FFFFFFF);
  // No wrapping: a line of code is one line under the caret, and NVDA reads
  // it whole instead of in screen-wide pieces.
  SendMessageW(edit_, EM_SETTARGETDEVICE, 0, 1);
  SetWindowTextW(edit_, text_.c_str());
  SetWindowSubclass(edit_, EditProc, kIdEdit, reinterpret_cast<DWORD_PTR>(this));
  RECT client = {};
  GetClientRect(hwnd_, &client);
  MoveWindow(edit_, 0, 0, client.right, client.bottom, TRUE);
  GoToLine(line);
  // WM_MDIACTIVATE came while the child was being made, before there was an
  // edit to put the focus in.  A child just made is the active one.
  Activated();
  SetFocus(edit_);
  return true;
}

void FileWindow::GoToLine(size_t line) {
  if (!edit_) return;
  // Offsets in the model's text are the RichEdit's: one character per line
  // break either way.
  const LONG offset = static_cast<LONG>(model::LineOffset(text_, line));
  CHARRANGE range = {offset, offset};
  SendMessageW(edit_, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&range));
  SendMessageW(edit_, EM_SCROLLCARET, 0, 0);
}

void FileWindow::Activated() {
  // As SessionWindow: the frame's title names what is in front.
  const HWND frame = GetParent(GetParent(hwnd_));
  const std::wstring title = std::wstring(L"" APP_NAME L" - ") + name_;
  SetWindowTextW(frame, title.c_str());
  // The bar would otherwise go on reading the session that was in front, as
  // if this were it.  The path where the session has its folder; the session
  // fills every field again when it comes back.
  if (bar_) {
    for (int field = 0; field < StatusBar::kFieldCount; ++field) {
      bar_->Set(static_cast<StatusBar::Field>(field), L"");
    }
    bar_->Set(StatusBar::kProject, path_);
  }
}

void FileWindow::ApplyFont() {
  NONCLIENTMETRICSW metrics = {};
  metrics.cbSize = sizeof(metrics);
  const UINT dpi = GetDpiForWindow(hwnd_);
  SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics),
                             &metrics, 0, dpi != 0 ? dpi : 96);
  const HFONT wanted = CreateFontIndirectW(&metrics.lfMessageFont);
  if (!wanted) return;
  SendMessageW(edit_, WM_SETFONT, reinterpret_cast<WPARAM>(wanted), TRUE);
  if (font_) DeleteObject(font_);
  font_ = wanted;
}

void FileWindow::OnDpiChanged() {
  if (edit_) ApplyFont();
}

LRESULT CALLBACK FileWindow::EditProc(HWND window, UINT message, WPARAM wParam,
                                      LPARAM lParam, UINT_PTR id,
                                      DWORD_PTR data) {
  auto* self = reinterpret_cast<FileWindow*>(data);
  // Esc closes, as it closes a dialog: the window is a look at a file, and
  // the reader leaves it the way they leave a box.  Swallowed as a key and as
  // a character both (Conventions: WM_CHAR comes anyway).
  if (message == WM_KEYDOWN && wParam == VK_ESCAPE) {
    PostMessageW(self->hwnd_, WM_CLOSE, 0, 0);
    return 0;
  }
  if (message == WM_CHAR && wParam == 0x1B) return 0;
  if (message == WM_DESTROY) RemoveWindowSubclass(window, EditProc, id);
  return DefSubclassProc(window, message, wParam, lParam);
}

LRESULT FileWindow::Default(UINT message, WPARAM wParam, LPARAM lParam) const {
  return DefMDIChildProcW(hwnd_, message, wParam, lParam);
}

LRESULT FileWindow::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
  switch (message) {
    case WM_SIZE:
      if (edit_) MoveWindow(edit_, 0, 0, LOWORD(lParam), HIWORD(lParam), TRUE);
      break;

    case WM_MDIACTIVATE:
      if (reinterpret_cast<HWND>(lParam) == hwnd_) Activated();
      return 0;

    case WM_SETFOCUS: {
      const LRESULT result = Default(message, wParam, lParam);
      if (edit_ && IsWindowEnabled(GetAncestor(hwnd_, GA_ROOT))) {
        SetFocus(edit_);
      }
      return result;
    }

    case WM_CLOSE:
      SendMessageW(GetParent(hwnd_), WM_MDIDESTROY,
                   reinterpret_cast<WPARAM>(hwnd_), 0);
      return 0;

    case WM_DESTROY:
      if (closed_) closed_();
      return 0;

    case WM_NCDESTROY:
      ClearAnnotation(hwnd_);
      break;

    default:
      break;
  }
  return Default(message, wParam, lParam);
}

}  // namespace ui
