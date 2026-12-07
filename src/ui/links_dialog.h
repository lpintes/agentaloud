#ifndef UI_LINKS_DIALOG_H
#define UI_LINKS_DIALOG_H

// Alt+Enter in the transcript (claude-gui-lkk.74): a link under the caret
// opens straight away; otherwise this lists every link in the block.
//
// The link is opened from inside the dialog, which closes only once the
// browser has it.  A failure is a sentence, and behind a closing dialog
// speech dies (invariant 6) -- so the dialog stays, says it, and the reader
// can try another row or leave with Esc.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "model/links.h"

namespace ui {

// The browser for one address, nothing said on success: the browser takes
// the foreground and NVDA reads it.  False when ShellExecute refused, or when
// the text is not an http or https address at all -- ShellExecute runs
// whatever it is given, and this text was written by a model.
bool OpenLink(const std::wstring& url);

// A row of the list: what it shows, and what opening it does -- empty when it
// opened, otherwise the sentence to say.  Links and files alike
// (claude-gui-lkk.7.10); the row says which, the caller words it.
struct OpenTarget {
  std::wstring row;
  std::function<std::wstring()> open;
};

// "title: address" for a link with a title, the address alone otherwise.
std::wstring LinkRow(const model::Link& link);

// One row per target.  `announce` says a failure, with the dialog still up.
// Returns once a target was opened or the dialog was dismissed.
void ShowLinks(HWND owner, std::vector<OpenTarget> targets,
               const std::function<void(const std::wstring&)>& announce);

}  // namespace ui

#endif
