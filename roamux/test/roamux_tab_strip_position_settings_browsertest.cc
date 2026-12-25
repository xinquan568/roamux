// SPDX-License-Identifier: Apache-2.0
// roam-6 (I-1.1) WB-T4: the settings DOM surface — the Appearance "Tab strip
// position (Roamux)" row is flag-gated and live-bound (both directions) to
// roamux.tabs.strip_position (TDD/P6: written RED before patch 0006).

#include "base/strings/stringprintf.h"
#include "base/test/run_until.h"
#include "base/test/scoped_feature_list.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/ui/browser.h"
#include "chrome/browser/ui/tabs/organizer/organizer_panel_utils.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/common/pref_names.h"
#include "chrome/test/base/in_process_browser_test.h"
#include "chrome/test/base/ui_test_utils.h"
#include "components/prefs/pref_service.h"
#include "content/public/test/browser_test.h"
#include "content/public/test/browser_test_utils.h"
#include "roamux/common/roamux_features.h"
#include "roamux/common/roamux_prefs.h"
#include "roamux/test/support/roamux_browser_test.h"

namespace roamux {
namespace {

// Hidden containers leave their children in the DOM.
std::string WaitForVisibleIdScript(std::string_view id) {
  return test::WebUiScript(content::JsReplace(R"(
      return waitUntil(() => !!deepQuery('#' + $1)?.offsetParent);
  )",
                                              id));
}

std::string WaitUntilHiddenIdScript(std::string_view id) {
  return test::WebUiScript(content::JsReplace(R"(
      return waitUntil(() => !deepQuery('#' + $1)?.offsetParent);
  )",
                                              id));
}

// Runs `body` with `el` bound to the deep-queried #roamuxTabStripPosition
// element (assumes it exists).
std::string WithRowScript(const std::string& body) {
  return test::WebUiScript(R"(
        const el = deepQuery('#roamuxTabStripPosition');
        if (!el) return 'missing';
  )" + body);
}

class RoamuxTabStripPositionSettingsTest
    : public roamux::test::RoamuxBrowserTest {
 public:
  RoamuxTabStripPositionSettingsTest() {
    features_.InitAndEnableFeature(features::kTabStripPosition);
  }

 protected:
  content::WebContents* NavigateToAppearance() {
    EXPECT_TRUE(ui_test_utils::NavigateToURL(
        browser(), GURL("chrome://settings/appearance")));
    content::WebContents* web_contents =
        browser()->tab_strip_model()->GetActiveWebContents();
    // The page is interactive once a stock Appearance anchor is stamped.
    EXPECT_EQ(true,
              content::EvalJs(web_contents, test::WaitForIdScript("themeRow")));
    return web_contents;
  }

  base::test::ScopedFeatureList features_;
};

IN_PROC_BROWSER_TEST_F(RoamuxTabStripPositionSettingsTest,
                       RowPresentAndLiveBoundWhenFlagOn) {
  content::WebContents* web_contents = NavigateToAppearance();

  // The roamux row is stamped.
  EXPECT_EQ(true, content::EvalJs(web_contents, test::WaitForIdScript(
                                                    "roamuxTabStripPosition")));

  // JS -> pref: pick "Bottom" (value 1) in the dropdown.
  EXPECT_EQ("ok", content::EvalJs(web_contents, WithRowScript(R"(
        const select = el.shadowRoot.querySelector('select');
        if (!select) return 'no-select';
        select.value = '1';
        select.dispatchEvent(new Event('change'));
        return 'ok';
  )")));
  PrefService* prefs = browser()->GetProfile()->GetPrefs();
  ASSERT_TRUE(base::test::RunUntil(
      [&] { return prefs->GetInteger(prefs::kTabStripPosition) == 1; }));
  EXPECT_EQ(1, prefs->GetInteger(prefs::kTabStripPosition));

  // Pref -> JS: a C++ pref write must reflect back into the dropdown live.
  prefs->SetInteger(prefs::kTabStripPosition, 3);
  EXPECT_EQ("3", content::EvalJs(web_contents, WithRowScript(R"(
        const select = el.shadowRoot.querySelector('select');
        if (!select) return 'no-select';
        await waitUntil(() => select.value === '3');
        return select.value;
  )")));
}

class RoamuxTabStripPositionSettingsFlagOffTest
    : public roamux::test::RoamuxBrowserTest {
 public:
  RoamuxTabStripPositionSettingsFlagOffTest() {
    features_.InitAndDisableFeature(features::kTabStripPosition);
  }

 protected:
  base::test::ScopedFeatureList features_;
};

IN_PROC_BROWSER_TEST_F(RoamuxTabStripPositionSettingsFlagOffTest,
                       RowAbsentWhenFlagOff) {
  EXPECT_TRUE(ui_test_utils::NavigateToURL(
      browser(), GURL("chrome://settings/appearance")));
  content::WebContents* web_contents =
      browser()->tab_strip_model()->GetActiveWebContents();
  // Wait for the page to be interactive via a stock anchor…
  EXPECT_EQ(true,
            content::EvalJs(web_contents, test::WaitForIdScript("themeRow")));
  // …then assert the roamux row was never stamped (single settle pass).
  EXPECT_EQ(false,
            content::EvalJs(web_contents,
                            test::HasIdScript("roamuxTabStripPosition")));
}

// roam-183: the upstream #tabStripPosition row is gated on
// showVerticalTabsEnabled = tabs::IsVerticalTabsFeatureEnabled(), so these
// fixtures enable the upstream feature to make the row present-by-default; the
// guard's job is to hide it when the roamux flag is also on.

// Flag ON: the roamux row is present and the upstream row is suppressed
// (roam-183; vertical tabs are unconditionally enabled in M159).
class RoamuxHideUpstreamRowTest : public roamux::test::RoamuxBrowserTest {
 public:
  RoamuxHideUpstreamRowTest() {
    features_.InitWithFeatures({features::kTabStripPosition}, {});
  }

 protected:
  base::test::ScopedFeatureList features_;
};

IN_PROC_BROWSER_TEST_F(RoamuxHideUpstreamRowTest,
                       UpstreamRowHiddenWhileRoamuxRowShown) {
  ASSERT_TRUE(ui_test_utils::NavigateToURL(
      browser(), GURL("chrome://settings/appearance")));
  content::WebContents* web_contents =
      browser()->tab_strip_model()->GetActiveWebContents();
  EXPECT_EQ(true,
            content::EvalJs(web_contents, test::WaitForIdScript("themeRow")));
  // The roamux row is present…
  EXPECT_EQ(true, content::EvalJs(web_contents, test::WaitForIdScript(
                                                    "roamuxTabStripPosition")));
  // …and the upstream Vertical/Horizontal row is suppressed.
  EXPECT_EQ(false, content::EvalJs(web_contents,
                                   test::HasIdScript("tabStripPosition")));
}

// Flag OFF + upstream vertical-tabs feature ON: stock — the upstream row is
// present and the roamux row absent.
// roam-184: end-user copy — the roamux row label drops the "(Roamux)" suffix.
IN_PROC_BROWSER_TEST_F(RoamuxTabStripPositionSettingsTest,
                       RowLabelIsEndUserCopy) {
  content::WebContents* web_contents = NavigateToAppearance();
  EXPECT_EQ(true, content::EvalJs(web_contents, test::WaitForIdScript(
                                                    "roamuxTabStripPosition")));
  // The visible row label reads "Tab strip position" with no "(Roamux)".
  EXPECT_EQ("Tab strip position",
            content::EvalJs(web_contents, WithRowScript(R"(
        const row = el.closest('.cr-row');
        const text = row ? row.querySelector('.cr-padded-text') : null;
        return text ? text.textContent.trim() : 'no-label';
  )")));
}

// roam-184: the two sub-toggles ride under the roamux row for Left/Right. In
// M159 expand-on-hover is unconditionally enabled and the everything-menu
// button toggle is gated on !organizer_panel::kOrganizerPanel.
class RoamuxSubTogglesTest : public roamux::test::RoamuxBrowserTest {
 public:
  RoamuxSubTogglesTest() {
    features_.InitWithFeatures({features::kTabStripPosition},
                               {organizer_panel::kOrganizerPanel});
  }

 protected:
  content::WebContents* NavigateToAppearance() {
    EXPECT_TRUE(ui_test_utils::NavigateToURL(
        browser(), GURL("chrome://settings/appearance")));
    content::WebContents* web_contents =
        browser()->tab_strip_model()->GetActiveWebContents();
    EXPECT_EQ(true,
              content::EvalJs(web_contents, test::WaitForIdScript("themeRow")));
    return web_contents;
  }

  base::test::ScopedFeatureList features_;
};

IN_PROC_BROWSER_TEST_F(RoamuxSubTogglesTest,
                       HiddenForHorizontalShownForVerticalLive) {
  content::WebContents* web_contents = NavigateToAppearance();
  PrefService* prefs = browser()->GetProfile()->GetPrefs();

  // Top: sub-toggles hidden (present in DOM but not visible).
  prefs->SetInteger(prefs::kTabStripPosition, 0);
  EXPECT_EQ(true, content::EvalJs(web_contents, WaitUntilHiddenIdScript(
                                                    "roamuxExpandOnHover")));

  // Left: sub-toggles shown (live, no reload).
  prefs->SetInteger(prefs::kTabStripPosition, 2);
  EXPECT_EQ(true, content::EvalJs(web_contents, WaitForVisibleIdScript(
                                                    "roamuxExpandOnHover")));
  EXPECT_EQ(true, content::EvalJs(web_contents, WaitForVisibleIdScript(
                                                    "roamuxShowOrganizer")));

  // Bottom: hidden again (live) — wait for the async pref/Polymer update.
  prefs->SetInteger(prefs::kTabStripPosition, 1);
  EXPECT_EQ(true, content::EvalJs(web_contents, WaitUntilHiddenIdScript(
                                                    "roamuxExpandOnHover")));
}

IN_PROC_BROWSER_TEST_F(RoamuxSubTogglesTest, TogglesRoundTripUpstreamPrefs) {
  content::WebContents* web_contents = NavigateToAppearance();
  PrefService* prefs = browser()->GetProfile()->GetPrefs();
  prefs->SetInteger(prefs::kTabStripPosition, 2);  // Left.
  ASSERT_EQ(true, content::EvalJs(web_contents, WaitForVisibleIdScript(
                                                    "roamuxExpandOnHover")));

  auto click = [&](const std::string& id) {
    return content::EvalJs(web_contents, base::StringPrintf(R"(
        (async () => {
          const deep = (r, id) => {
            const d = r.querySelector('#' + id);
            if (d) return d;
            for (const el of r.querySelectorAll('*'))
              if (el.shadowRoot) { const h = deep(el.shadowRoot, id); if (h) return h; }
            return null;
          };
          const el = deep(document, '%s');
          if (!el) return 'missing';
          el.click();
          return 'ok';
        })();
      )",
                                                            id.c_str()));
  };
  // M159 registers kVerticalTabsExpandOnHoverEnabled with default=true; assert
  // the click toggles whatever the initial value is so the test proves the
  // Settings toggle round-trips the upstream pref regardless of default.
  const bool hover_before =
      prefs->GetBoolean(::prefs::kVerticalTabsExpandOnHoverEnabled);
  EXPECT_EQ("ok", click("roamuxExpandOnHover"));
  ASSERT_TRUE(base::test::RunUntil([&] {
    return prefs->GetBoolean(::prefs::kVerticalTabsExpandOnHoverEnabled) !=
           hover_before;
  }));
  EXPECT_EQ(!hover_before,
            prefs->GetBoolean(::prefs::kVerticalTabsExpandOnHoverEnabled));

  EXPECT_EQ("ok", click("roamuxShowOrganizer"));
  ASSERT_TRUE(base::test::RunUntil([&] {
    return !prefs->GetBoolean(::prefs::kEverythingMenuPinnedToTabstrip);
  }));
  EXPECT_FALSE(prefs->GetBoolean(::prefs::kEverythingMenuPinnedToTabstrip));
}

// Guard-off: roamux flag on, upstream organizer_panel::kOrganizerPanel ON →
// showEverythingMenuToggle_() is false so #roamuxShowOrganizer stays hidden
// even for Left (the upstream feature guard is preserved).
class RoamuxSubTogglesGuardOffTest : public roamux::test::RoamuxBrowserTest {
 public:
  RoamuxSubTogglesGuardOffTest() {
    features_.InitWithFeatures(
        {features::kTabStripPosition, organizer_panel::kOrganizerPanel}, {});
  }

 protected:
  base::test::ScopedFeatureList features_;
};

IN_PROC_BROWSER_TEST_F(RoamuxSubTogglesGuardOffTest,
                       SubTogglesHiddenWhenUpstreamFeaturesOff) {
  EXPECT_TRUE(ui_test_utils::NavigateToURL(
      browser(), GURL("chrome://settings/appearance")));
  content::WebContents* web_contents =
      browser()->tab_strip_model()->GetActiveWebContents();
  EXPECT_EQ(true,
            content::EvalJs(web_contents, test::WaitForIdScript("themeRow")));
  browser()->GetProfile()->GetPrefs()->SetInteger(prefs::kTabStripPosition, 2);
  // Proves the upstream showEverythingMenuToggle_() guard is preserved.
  EXPECT_EQ(true, content::EvalJs(web_contents, WaitUntilHiddenIdScript(
                                                    "roamuxShowOrganizer")));
}

class RoamuxUpstreamRowStockTest : public roamux::test::RoamuxBrowserTest {
 public:
  RoamuxUpstreamRowStockTest() {
    features_.InitWithFeatures({}, {features::kTabStripPosition});
  }

 protected:
  base::test::ScopedFeatureList features_;
};

IN_PROC_BROWSER_TEST_F(RoamuxUpstreamRowStockTest, UpstreamRowPresentStock) {
  ASSERT_TRUE(ui_test_utils::NavigateToURL(
      browser(), GURL("chrome://settings/appearance")));
  content::WebContents* web_contents =
      browser()->tab_strip_model()->GetActiveWebContents();
  EXPECT_EQ(true,
            content::EvalJs(web_contents, test::WaitForIdScript("themeRow")));
  EXPECT_EQ(true, content::EvalJs(web_contents,
                                  test::WaitForIdScript("tabStripPosition")));
  EXPECT_EQ(false,
            content::EvalJs(web_contents,
                            test::HasIdScript("roamuxTabStripPosition")));
}

}  // namespace
}  // namespace roamux
