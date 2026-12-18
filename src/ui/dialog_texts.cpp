#include "ui/dialog_texts.h"

#include <string>
#include <vector>

#include "app_name.h"
#include "i18n/i18n.h"
#include "model/utf.h"
#include "ui/resource.h"

namespace ui {
namespace {

using i18n::Str;

struct Control {
  int id;
  Str text;
};

struct Template {
  int id;
  Str caption;
  std::vector<Control> controls;
};

// A control left out here keeps the template's Slovak word, silently -- so a
// control with text in app.rc belongs here as well.
const std::vector<Template>& Templates() {
  static const std::vector<Template> templates = {
      {IDD_SESSION_DETAILS,
       Str::kDlgDetailsCaption,
       {{IDC_DETAILS_ID_LABEL, Str::kDlgDetailsId},
        {IDC_DETAILS_MODEL_LABEL, Str::kDlgDetailsModel},
        {IDC_DETAILS_MODE_LABEL, Str::kDlgDetailsMode},
        {IDC_DETAILS_PROJECT_LABEL, Str::kDlgDetailsProject},
        {IDC_DETAILS_CONTEXT_LABEL, Str::kDlgDetailsContext},
        {IDC_DETAILS_ACCOUNT_LABEL, Str::kDlgDetailsAccount},
        {IDC_DETAILS_COST_LABEL, Str::kDlgDetailsCost},
        {IDC_DETAILS_TOKENS_LABEL, Str::kDlgDetailsTokens},
        {IDC_DETAILS_COPY, Str::kDlgDetailsCopy},
        {IDCANCEL, Str::kDlgClose}}},
      {IDD_ASK_QUESTION,
       Str::kDlgAskCaption,
       {{IDC_ASK_QUESTION_LABEL, Str::kDlgAskQuestion},
        {IDC_ASK_OPTIONS_LABEL, Str::kDlgAskOptions},
        {IDC_ASK_OTHER_LABEL, Str::kDlgAskOther},
        {IDOK, Str::kDlgAskAnswer},
        {IDCANCEL, Str::kDlgAskDecline}}},
      {IDD_PERMISSION,
       Str::kDlgPermCaption,
       {{IDC_PERM_DESCRIPTION_LABEL, Str::kDlgPermDescription},
        {IDC_PERM_REASON_LABEL, Str::kDlgPermReason},
        {IDC_PERM_INPUT_LABEL, Str::kDlgPermArguments},
        {IDC_PERM_SCOPE_LABEL, Str::kDlgPermScope},
        {IDC_PERM_PROJECT_SCOPE_LABEL, Str::kDlgPermProjectScope},
        {IDC_PERM_EVERYWHERE_SCOPE_LABEL, Str::kDlgPermEverywhereScope},
        {IDOK, Str::kDlgPermAllow},
        {IDC_PERM_SESSION, Str::kDlgPermSession},
        {IDC_PERM_PROJECT, Str::kDlgPermProject},
        {IDC_PERM_EVERYWHERE, Str::kDlgPermEverywhere},
        {IDCANCEL, Str::kDlgPermDeny}}},
      {IDD_COMMANDS,
       Str::kDlgCmdCaption,
       {{IDC_CMD_FILTER_LABEL, Str::kDlgCmdFilter},
        {IDC_CMD_LIST_LABEL, Str::kDlgCmdList},
        {IDC_CMD_DETAIL_LABEL, Str::kDlgCmdDetail},
        {IDOK, Str::kDlgCmdInsert},
        {IDCANCEL, Str::kDlgCmdCancel}}},
      {IDD_KEYS,
       Str::kDlgKeysCaption,
       {{IDC_KEYS_TEXT_LABEL, Str::kDlgKeysText}, {IDCANCEL, Str::kDlgClose}}},
      {IDD_NEW_SESSION,
       Str::kDlgNewCaption,
       {{IDC_NEW_BACKEND_LABEL, Str::kDlgNewBackend},
        {IDC_NEW_MODEL_LABEL, Str::kDlgNewModel},
        {IDC_NEW_RECENT_LABEL, Str::kDlgNewRecent},
        {IDC_NEW_PROJECT_LABEL, Str::kDlgNewProject},
        {IDC_NEW_BROWSE, Str::kDlgNewBrowse},
        {IDC_NEW_CONVERSATION_LABEL, Str::kDlgNewConversation},
        {IDOK, Str::kDlgNewStart},
        {IDCANCEL, Str::kDlgNewCancel}}},
      {IDD_FIND,
       Str::kDlgFindCaption,
       {{IDC_FIND_TEXT_LABEL, Str::kDlgFindText},
        {IDOK, Str::kDlgFindOk},
        {IDCANCEL, Str::kDlgClose}}},
      {IDD_TASKS,
       Str::kDlgTasksCaption,
       {{IDC_TASKS_LIST_LABEL, Str::kDlgTasksList},
        {IDOK, Str::kDlgTasksStop},
        {IDCANCEL, Str::kDlgClose}}},
      {IDD_LINKS,
       Str::kDlgLinksCaption,
       {{IDC_LINKS_LIST_LABEL, Str::kDlgLinksList},
        {IDOK, Str::kDlgLinksOpen},
        {IDCANCEL, Str::kDlgClose}}},
      {IDD_MODELS,
       Str::kDlgModelCaption,
       {{IDC_MODELS_LIST_LABEL, Str::kDlgModelList},
        {IDC_MODELS_EFFORT_LABEL, Str::kDlgEffortList},
        {IDOK, Str::kDlgModelChoose},
        {IDCANCEL, Str::kDlgCmdCancel}}},
      {IDD_PLAN_APPROVAL,
       Str::kDlgPlanCaption,
       {{IDC_PLAN_TEXT_LABEL, Str::kDlgPlanText},
        {IDC_PLAN_MODE_LABEL, Str::kDlgPlanMode},
        {IDOK, Str::kDlgPlanApprove},
        {IDC_PLAN_REVISE, Str::kDlgPlanRevise}}},
      {IDD_FORM_FIELD,
       Str::kDlgFormCaption,
       {{IDC_FORM_MESSAGE_LABEL, Str::kDlgFormMessage},
        {IDC_FORM_BACK, Str::kDlgFormBack},
        {IDOK, Str::kDlgFormNext},
        {IDC_FORM_DECLINE, Str::kDlgFormDecline}}},
      {IDD_FORM_URL,
       Str::kDlgFormUrlCaption,
       {{IDC_FORM_MESSAGE_LABEL, Str::kDlgFormMessage},
        {IDC_FORM_LINK_LABEL, Str::kDlgFormUrlLink},
        {IDOK, Str::kDlgFormUrlOpen},
        {IDC_FORM_DECLINE, Str::kDlgFormDecline}}},
      {IDD_ABOUT,
       Str::kDlgAboutCaption,
       {{IDC_ABOUT_TEXT_LABEL, Str::kDlgAboutText},
        {IDC_ABOUT_PAGE, Str::kDlgAboutPage},
        {IDCANCEL, Str::kDlgClose}}},
      {IDD_SIGN_IN,
       Str::kDlgSignInCaption,
       {{IDC_SIGNIN_STATUS_LABEL, Str::kDlgSignInStatus},
        {IDC_SIGNIN_URL_LABEL, Str::kDlgSignInUrl},
        {IDC_SIGNIN_CODE_LABEL, Str::kDlgSignInCode},
        {IDC_SIGNIN_ANSWER_LABEL, Str::kDlgSignInAnswer},
        {IDC_SIGNIN_OPEN, Str::kDlgSignInOpen},
        {IDC_SIGNIN_COPY, Str::kDlgSignInCopy},
        {IDC_SIGNIN_SUBMIT, Str::kDlgSignInSubmit},
        {IDCANCEL, Str::kDlgSignInCancel}}},
      {IDD_YES_NO,
       Str::kDlgYesNoCaption,
       {{IDOK, Str::kDlgYes}, {IDCANCEL, Str::kDlgNo}}},
  };
  return templates;
}

}  // namespace

void LocalizeDialog(HWND dialog, int templateId) {
  for (const Template& entry : Templates()) {
    if (entry.id != templateId) continue;
    const std::wstring caption =
        std::wstring(L"" APP_NAME L" — ") + i18n::Text(entry.caption);
    SetWindowTextW(dialog, caption.c_str());
    for (const Control& control : entry.controls) {
      SetDlgItemTextW(dialog, control.id, i18n::Text(control.text));
    }
    return;
  }
}

std::wstring RequestCaption(const std::string& by) {
  std::wstring caption = L"" APP_NAME L" — ";
  if (!by.empty()) caption += model::Utf16FromUtf8(by) + L": ";
  return caption;
}

}  // namespace ui
