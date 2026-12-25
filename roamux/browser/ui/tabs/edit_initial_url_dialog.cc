// SPDX-License-Identifier: Apache-2.0
#include "roamux/browser/ui/tabs/edit_initial_url_dialog.h"

#include <memory>
#include <string>
#include <utility>

#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "components/constrained_window/constrained_window_views.h"
#include "components/url_formatter/url_fixer.h"
#include "content/public/browser/web_contents.h"
#include "roamux/browser/tabs/tab_initial_url_helper.h"
#include "ui/base/interaction/element_identifier.h"
#include "ui/base/models/dialog_model.h"
#include "url/gurl.h"

namespace roamux::tabs {

namespace {

DEFINE_LOCAL_ELEMENT_IDENTIFIER_VALUE(kRoamuxInitialUrlField);

// Validates + writes. Shared by the dialog accept and the testing seam. The
// dialog is v1-simple (no inline error state): anything refused is a no-op.
// roam-289 (grill M18): (1) trim ASCII whitespace and refuse any left INSIDE —
// free text such as "not a url" must never reach fix-up, which would rescue
// it as http://not%20a%20url/; (2) fix the text up the way the omnibox does
// (bare host -> http://); (3) the helper's allowlist (http/https/about:blank)
// decides — a javascript:/data:/file:/chrome: value is refused there.
bool CommitEdit(content::WebContents* contents, const std::string& text) {
  std::string trimmed;
  base::TrimWhitespaceASCII(text, base::TRIM_ALL, &trimmed);
  if (trimmed.empty() ||
      trimmed.find_first_of(base::kWhitespaceASCII) != std::string::npos) {
    DVLOG(1) << "Roamux initial URL edit empty or contains whitespace";
    return false;
  }
  const GURL url = url_formatter::FixupURL(trimmed, std::string());
  if (!url.is_valid()) {
    DVLOG(1) << "Roamux invalid initial URL after fixup";
    return false;
  }
  TabInitialUrlHelper::MaybeCreateForWebContents(contents);
  TabInitialUrlHelper* helper = TabInitialUrlHelper::FromWebContents(contents);
  if (!helper) {
    DVLOG(1) << "Roamux initial URL helper unavailable for edit";
    return false;
  }
  return helper->SetUserInitialUrl(url);
}

class EditInitialUrlDelegate : public ui::DialogModelDelegate {
 public:
  explicit EditInitialUrlDelegate(content::WebContents* contents)
      : contents_(contents) {}

  void OnAccept() {
    CommitEdit(
        contents_,
        base::UTF16ToUTF8(dialog_model()
                              ->GetTextfieldByUniqueId(kRoamuxInitialUrlField)
                              ->text()));
  }

 private:
  const raw_ptr<content::WebContents> contents_;
};

}  // namespace

void ShowEditInitialUrlDialog(content::WebContents* contents) {
  TabInitialUrlHelper* helper = TabInitialUrlHelper::FromWebContents(contents);
  const std::u16string initial_text =
      helper && helper->has_initial_url()
          ? base::UTF8ToUTF16(helper->initial_url().spec())
          : std::u16string();
  auto delegate = std::make_unique<EditInitialUrlDelegate>(contents);
  EditInitialUrlDelegate* delegate_ptr = delegate.get();
  ui::DialogModel::Builder builder(std::move(delegate));
  builder.SetTitle(u"Edit initial URL")
      .AddTextfield(kRoamuxInitialUrlField, u"URL", initial_text)
      .AddOkButton(base::BindOnce(&EditInitialUrlDelegate::OnAccept,
                                  base::Unretained(delegate_ptr)),
                   ui::DialogModel::Button::Params().SetLabel(u"Save"))
      .AddCancelButton(base::DoNothing());
  constrained_window::ShowWebModal(builder.Build(), contents);
}

bool SubmitEditInitialUrlForTesting(content::WebContents* contents,
                                    const std::string& text) {
  return CommitEdit(contents, text);
}

}  // namespace roamux::tabs
