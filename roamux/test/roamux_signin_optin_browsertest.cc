// SPDX-License-Identifier: Apache-2.0
// roam-31 (I-5.3): the opt-in entry point + three-build-state honesty.
// Flag-on + --roamux-signin-opt-in re-exposes on startup (the flags mirror);
// the settings toggle row is visible while suppressed and writes the pref;
// on this keyless reference build every sign-in initiation path is
// intercepted with the explanation (never a Gaia tab); flag-off untouched.
// TDD/P6: authored and run RED against the unpatched tree before patch 0024.

#include <string>

#include "base/run_loop.h"
#include "base/test/run_until.h"
#include "base/test/scoped_feature_list.h"
#include "chrome/browser/browser_process.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/profiles/profile_manager.h"
#include "chrome/browser/profiles/profile_test_util.h"
#include "chrome/browser/signin/signin_ui_util.h"
#include "chrome/browser/ui/browser.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/test/base/in_process_browser_test.h"
#include "chrome/test/base/ui_test_utils.h"
#include "components/prefs/pref_service.h"
#include "components/signin/public/base/signin_metrics.h"
#include "components/signin/public/base/signin_pref_names.h"
#include "components/signin/public/identity_manager/account_info.h"
#include "content/public/test/browser_test.h"
#include "content/public/test/browser_test_utils.h"
#include "roamux/browser/signin/signin_inert.h"
#include "roamux/common/roamux_features.h"
#include "roamux/common/roamux_prefs.h"
#include "roamux/common/roamux_switches.h"
#include "roamux/test/support/roamux_browser_test.h"
#include "ui/views/widget/any_widget_observer.h"
#include "ui/views/widget/widget.h"
#include "url/gurl.h"

namespace roamux {
namespace {

constexpr char kFlagsEntryListedScript[] = R"(
    (async () => {
      const app = document.querySelector('flags-app');
      await app.experimentalFeaturesReadyForTesting();
      const deepText = root => {
        let text = root.textContent || '';
        for (const el of root.querySelectorAll('*')) {
          if (el.shadowRoot) text += deepText(el.shadowRoot);
        }
        return text;
      };
      return deepText(document).includes('roamux-signin-opt-in');
    })();
)";

class RoamuxSigninOptInTest : public roamux::test::RoamuxBrowserTest {
 public:
  RoamuxSigninOptInTest() {
    features_.InitAndEnableFeature(roamux::features::kBraveStyleProfiles);
  }

  void SetUpCommandLine(base::CommandLine* command_line) override {
    roamux::test::RoamuxBrowserTest::SetUpCommandLine(command_line);
    command_line->AppendSwitch(roamux::switches::kSigninOptIn);
  }

  void SetUpOnMainThread() override {
    InProcessBrowserTest::SetUpOnMainThread();
    roamux::signin::SuppressInertExplanationDialogForTesting();
    roamux::signin::ResetInertSigninTestState();
  }

 private:
  base::test::ScopedFeatureList features_;
};

// Flag on, NO opt-in switch — the toggle row must be reachable while
// suppression is active.
class RoamuxSigninOptInSuppressedTest : public roamux::test::RoamuxBrowserTest {
 public:
  RoamuxSigninOptInSuppressedTest() {
    features_.InitAndEnableFeature(roamux::features::kBraveStyleProfiles);
  }

 private:
  base::test::ScopedFeatureList features_;
};

class RoamuxSigninOptInFlagOffTest : public roamux::test::RoamuxBrowserTest {
 public:
  RoamuxSigninOptInFlagOffTest() {
    features_.InitAndDisableFeature(roamux::features::kBraveStyleProfiles);
  }

 private:
  base::test::ScopedFeatureList features_;
};

// The flags mirror re-exposes at startup: the switch acts as the opt-in.
IN_PROC_BROWSER_TEST_F(RoamuxSigninOptInTest, SwitchReexposesOnStartup) {
  EXPECT_TRUE(
      browser()->GetProfile()->GetPrefs()->GetBoolean(::prefs::kSigninAllowed));
}

IN_PROC_BROWSER_TEST_F(RoamuxSigninOptInSuppressedTest,
                       NoOptInStaysSuppressed) {
  EXPECT_FALSE(
      browser()->GetProfile()->GetPrefs()->GetBoolean(::prefs::kSigninAllowed));
}

// The settings toggle row is present while suppressed, and clicking it writes
// roamux.signin.optional_entry_point_enabled.
IN_PROC_BROWSER_TEST_F(RoamuxSigninOptInSuppressedTest,
                       SettingsToggleWritesOptInPref) {
  PrefService* prefs = browser()->GetProfile()->GetPrefs();
  ASSERT_FALSE(prefs->GetBoolean(roamux::prefs::kSigninOptionalEntryPoint));

  ASSERT_TRUE(ui_test_utils::NavigateToURL(
      browser(), GURL("chrome://settings/appearance")));
  content::WebContents* settings =
      browser()->tab_strip_model()->GetActiveWebContents();

  ASSERT_EQ(true, content::EvalJs(settings, test::WebUiScript(R"(
      if (!await waitUntil(() => deepQuery('#roamuxSigninOptIn'))) return false;
      deepQuery('#roamuxSigninOptIn').click();
      return true;
  )")));
  // The settings-prefs binding commits asynchronously.
  ASSERT_TRUE(base::test::RunUntil([&] {
    return prefs->GetBoolean(roamux::prefs::kSigninOptionalEntryPoint);
  }));
}

// Real Settings People path: the page's start-sign-in message (the exact
// handler the sign-in button posts) must be intercepted on this keyless
// build — no Gaia tab, explanation recorded.
IN_PROC_BROWSER_TEST_F(RoamuxSigninOptInTest,
                       SettingsPeopleStartSigninIsIntercepted) {
  ASSERT_TRUE(ui_test_utils::NavigateToURL(browser(),
                                           GURL("chrome://settings/people")));
  content::WebContents* settings =
      browser()->tab_strip_model()->GetActiveWebContents();
  const int tabs_before = browser()->tab_strip_model()->count();

  // The handler takes one arg: the page's ChromeSigninAccessPoint (0 =
  // settings), exactly what the sign-in button posts.
  ASSERT_TRUE(
      content::ExecJs(settings, "chrome.send('SyncSetupStartSignIn', [0]);"));
  base::RunLoop().RunUntilIdle();

  EXPECT_EQ(browser()->tab_strip_model()->count(), tabs_before);
  EXPECT_TRUE(roamux::signin::WasInertExplanationShownForTesting());
}

// The profile-menu invocation (its exact call + access point) and the direct
// multi-account entry are intercepted too.
IN_PROC_BROWSER_TEST_F(RoamuxSigninOptInTest, FunnelEntriesAreIntercepted) {
  Profile* profile = browser()->GetProfile();
  const int tabs_before = browser()->tab_strip_model()->count();

  roamux::signin::ResetInertSigninTestState();
  signin_ui_util::EnableHistorySyncFromSingleAccountPromo(
      profile, CoreAccountInfo(),
      signin_metrics::AccessPoint::kProfileMenuPrimaryButton);
  EXPECT_TRUE(roamux::signin::WasInertExplanationShownForTesting());

  roamux::signin::ResetInertSigninTestState();
  signin_ui_util::EnableHistorySyncFromMultiAccountPromo(
      profile, CoreAccountInfo(), signin_metrics::AccessPoint::kSettings,
      /*is_default_promo_account=*/false);
  EXPECT_TRUE(roamux::signin::WasInertExplanationShownForTesting());

  roamux::signin::ResetInertSigninTestState();
  signin_ui_util::SignInFromSingleAccountPromo(
      profile, CoreAccountInfo(), signin_metrics::AccessPoint::kBookmarkBubble);
  EXPECT_TRUE(roamux::signin::WasInertExplanationShownForTesting());

  // The remaining patched entries (all six surviving M159 entries are gated;
  // ShowExtensionSigninPrompt and ShowSigninPromptFromPromo were removed
  // upstream in M159).
  roamux::signin::ResetInertSigninTestState();
  signin_ui_util::ShowReauthForAccount(profile, "user@example.com",
                                       signin_metrics::AccessPoint::kSettings);
  EXPECT_TRUE(roamux::signin::WasInertExplanationShownForTesting());

  roamux::signin::ResetInertSigninTestState();
  signin_ui_util::ShowReauthForPrimaryAccountWithAuthError(
      profile, signin_metrics::AccessPoint::kSettings);
  EXPECT_TRUE(roamux::signin::WasInertExplanationShownForTesting());

  roamux::signin::ResetInertSigninTestState();
  signin_ui_util::SignInAndEnableHistorySync(
      browser(), profile, signin_metrics::AccessPoint::kSettings);
  EXPECT_TRUE(roamux::signin::WasInertExplanationShownForTesting());

  EXPECT_EQ(browser()->tab_strip_model()->count(), tabs_before);
}

// Unsuppressed: the explanation dialog actually shows, anchored to the
// initiating profile's browser window.
IN_PROC_BROWSER_TEST_F(RoamuxSigninOptInTest, ExplanationDialogShows) {
  views::NamedWidgetShownWaiter waiter(views::test::AnyWidgetTestPasskey{},
                                       "RoamuxSigninInertDialog");
  roamux::signin::ResetInertSigninTestState();
  roamux::signin::UnsuppressInertExplanationDialogForTesting();
  signin_ui_util::SignInFromSingleAccountPromo(
      browser()->GetProfile(), CoreAccountInfo(),
      signin_metrics::AccessPoint::kBookmarkBubble);
  views::Widget* dialog = waiter.WaitIfNeededAndGet();
  ASSERT_NE(dialog, nullptr);
  EXPECT_TRUE(roamux::signin::WasInertExplanationShownForTesting());
  dialog->CloseNow();
  roamux::signin::SuppressInertExplanationDialogForTesting();
}

// A windowless (programmatic) initiation for a profile with no browser is
// still intercepted — no dialog, no crash, no cross-profile anchoring.
IN_PROC_BROWSER_TEST_F(RoamuxSigninOptInTest,
                       WindowlessProfileInterceptedWithoutDialog) {
  ProfileManager* profile_manager = g_browser_process->profile_manager();
  Profile& windowless = profiles::testing::CreateProfileSync(
      profile_manager,
      profile_manager->user_data_dir().AppendASCII("RoamuxOptInNoBrowser"));

  roamux::signin::ResetInertSigninTestState();
  roamux::signin::UnsuppressInertExplanationDialogForTesting();
  signin_ui_util::SignInFromSingleAccountPromo(
      &windowless, CoreAccountInfo(),
      signin_metrics::AccessPoint::kBookmarkBubble);
  EXPECT_TRUE(roamux::signin::WasInertSigninInterceptedForTesting());
  EXPECT_FALSE(roamux::signin::WasInertExplanationShownForTesting());
  roamux::signin::SuppressInertExplanationDialogForTesting();
}

// The flags mirror is itself flag-gated: the entry is listed while
// kBraveStyleProfiles is on (opt-in state irrelevant).
IN_PROC_BROWSER_TEST_F(RoamuxSigninOptInSuppressedTest, FlagsEntryListed) {
  ASSERT_TRUE(ui_test_utils::NavigateToURL(browser(), GURL("chrome://flags")));
  content::WebContents* flags =
      browser()->tab_strip_model()->GetActiveWebContents();
  EXPECT_EQ(true, content::EvalJs(flags, kFlagsEntryListedScript));
}

// Flag off: no interception, no settings row.
IN_PROC_BROWSER_TEST_F(RoamuxSigninOptInFlagOffTest, NoRowNoInterception) {
  EXPECT_FALSE(roamux::signin::ShouldInterceptInertSignin());

  ASSERT_TRUE(ui_test_utils::NavigateToURL(
      browser(), GURL("chrome://settings/appearance")));
  content::WebContents* settings =
      browser()->tab_strip_model()->GetActiveWebContents();
  // The stock row and the opt-in toggle share the same Lit render.
  ASSERT_EQ(true, content::EvalJs(settings, test::WaitForIdScript("themeRow")));
  EXPECT_EQ(false,
            content::EvalJs(settings, test::HasIdScript("roamuxSigninOptIn")));

  ASSERT_TRUE(ui_test_utils::NavigateToURL(browser(), GURL("chrome://flags")));
  content::WebContents* flags =
      browser()->tab_strip_model()->GetActiveWebContents();
  EXPECT_EQ(false, content::EvalJs(flags, kFlagsEntryListedScript));
}

}  // namespace
}  // namespace roamux
