#ifndef UI_YES_NO_DIALOG_H
#define UI_YES_NO_DIALOG_H

// A question answered Áno or Nie.
//
// Not MessageBoxW with MB_YESNO: a message box without a Cancel button ignores
// Esc and Alt+F4 altogether (claude-gui-lkk.5.35, tried live), and a question
// that cannot be put away by the key every other dialog closes on is a trap.
// Here Nie is IDCANCEL, so Esc and Alt+F4 answer it.
//
// The question is a static text, unlike the values in the other dialogs: it is
// not something to copy, and a screen reader reads a dialog's static text when
// the dialog opens, as it does a message box's.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string>

namespace ui {

// Modal, titled "<app> — otázka": the question says what it is about.  True
// only for Áno; Nie, Esc and Alt+F4 are all false.  Áno is the default button.
//
// `open`, when given, holds the dialog's window while it is up and nullptr
// again after: a caller whose question can stop making sense on its own (the
// turn it asks about ended) closes it with EndDialog(*open, IDCANCEL).
bool AskYesNo(HWND owner, const std::wstring& question, HWND* open = nullptr);

}  // namespace ui

#endif
