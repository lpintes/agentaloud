#include "ui/yes_no_dialog.h"

#include <string>

#include "ui/dialog_texts.h"
#include "ui/resource.h"
#include "win/dialog.h"

namespace ui {
namespace {

class YesNoDialog : public win::Dialog {
 public:
  YesNoDialog(const std::wstring& question, HWND* open)
      : question_(question), open_(open) {}

 protected:
  bool OnInit() override {
    LocalizeDialog(hwnd_, IDD_YES_NO);
    SetText(IDC_YESNO_TEXT, question_);
    if (open_ != nullptr) *open_ = hwnd_;
    return false;  // Áno, the first tab stop
  }

 private:
  std::wstring question_;
  HWND* open_;
};

}  // namespace

bool AskYesNo(HWND owner, const std::wstring& question, HWND* open) {
  YesNoDialog dialog(question, open);
  const bool yes = dialog.ShowModal(owner, IDD_YES_NO) == IDOK;
  if (open != nullptr) *open = nullptr;
  return yes;
}

}  // namespace ui
