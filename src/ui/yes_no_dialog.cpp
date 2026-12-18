#include "ui/yes_no_dialog.h"

#include <string>

#include "ui/dialog_texts.h"
#include "ui/resource.h"
#include "win/dialog.h"

namespace ui {
namespace {

class YesNoDialog : public win::Dialog {
 public:
  explicit YesNoDialog(const std::wstring& question) : question_(question) {}

 protected:
  bool OnInit() override {
    LocalizeDialog(hwnd_, IDD_YES_NO);
    SetText(IDC_YESNO_TEXT, question_);
    return false;  // Áno, the first tab stop
  }

 private:
  std::wstring question_;
};

}  // namespace

bool AskYesNo(HWND owner, const std::wstring& question) {
  YesNoDialog dialog(question);
  return dialog.ShowModal(owner, IDD_YES_NO) == IDOK;
}

}  // namespace ui
