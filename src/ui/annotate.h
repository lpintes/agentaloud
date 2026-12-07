#ifndef UI_ANNOTATE_H
#define UI_ANNOTATE_H

// A name NVDA says when the focus enters an MDI child (invariant 24).
//
// NVDA says the containers the focus has entered when they are worth saying:
// a grouping with a name is, a plain window's client area is not
// (NVDAObjects presentationType).  So the client area of each child is made
// a grouping with a name, and Ctrl+Tab is heard as that name and then the
// box -- where before it was the box alone, the same for every child
// (2026-10-07, from use).
//
// Dynamic annotation and not an IAccessible of our own: two properties on the
// proxy Windows already gives the window, and everything else about it stays
// as it was.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string>

namespace ui {

void AnnotateGrouping(HWND window, const std::wstring& name);

// From WM_NCDESTROY: annotations are kept by handle, and a handle is reused.
void ClearAnnotation(HWND window);

}  // namespace ui

#endif
