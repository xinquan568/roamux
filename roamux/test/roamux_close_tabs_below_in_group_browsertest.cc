// SPDX-License-Identifier: Apache-2.0

#include <string_view>

#include "base/command_line.h"
#include "base/i18n/base_i18n_switches.h"
#include "base/test/scoped_feature_list.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/ui/browser.h"
#include "chrome/browser/ui/browser_tabstrip.h"
#include "chrome/browser/ui/tabs/tab_menu_model.h"
#include "chrome/browser/ui/tabs/tab_menu_model_delegate.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/browser/ui/views/frame/browser_view.h"
#include "chrome/browser/ui/views/frame/vertical_tab_strip_region_view.h"
#include "chrome/browser/ui/views/tabs/browser_tab_strip_controller.h"
#include "chrome/browser/ui/views/tabs/common/tab_strip_collection_controller.h"
#include "chrome/browser/ui/views/tabs/tab/tab_context_menu_controller.h"
#include "chrome/browser/ui/views/tabs/tab_strip.h"
#include "content/public/test/browser_test.h"
#include "roamux/common/roamux_features.h"
#include "roamux/common/tab_strip_placement.h"
#include "roamux/test/support/roamux_browser_test.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace roamux::test {
namespace {

constexpr auto kCloseInGroup = TabStripModel::CommandCloseTabsToRightInGroup;

class RoamuxCloseTabsBelowInGroupTest : public RoamuxBrowserTest {
 protected:
  RoamuxCloseTabsBelowInGroupTest() {
    features_.InitAndEnableFeature(features::kTabStripPosition);
  }

  void CheckMenu(TabStripPlacement placement, std::u16string_view label) {
    SetTabStripPlacement(browser()->GetProfile()->GetPrefs(), placement);
    auto* window = CreateBrowser(browser()->GetProfile());
    auto* view = BrowserView::GetBrowserViewForBrowser(window);
    ASSERT_TRUE(view);
    TabContextMenuController::Delegate* delegate = nullptr;
    if (placement == TabStripPlacement::kLeft) {
      auto* region = view->vertical_tab_strip_region_view_for_testing();
      ASSERT_TRUE(region);
      delegate = region->GetTabStripCollectionController();
    } else {
      auto* strip = view->horizontal_tab_strip_for_testing();
      ASSERT_TRUE(strip);
      delegate = static_cast<BrowserTabStripController*>(strip->controller());
    }
    ASSERT_TRUE(delegate);

    auto* model = window->GetTabStripModel();
    for (int i = 0; i < 6; ++i) {
      chrome::AddTabAt(window, GURL("about:blank"), -1, /*foreground=*/false);
    }
    ASSERT_EQ(7, model->count());
    const auto first = model->AddToNewGroup({1, 2, 3});
    const auto second = model->AddToNewGroup({5, 6});
    auto* menu_delegate = TabMenuModelDelegate::From(window);
    {
      auto tab = model->GetTabAtIndex(0)->GetHandle();
      TabContextMenuController controller(tab, delegate);
      TabMenuModel menu(&controller, menu_delegate, model, tab);
      EXPECT_FALSE(menu.GetIndexOfCommandId(kCloseInGroup));
      EXPECT_FALSE(model->IsContextMenuCommandEnabled(tab, kCloseInGroup));
    }
    {
      auto tab = model->GetTabAtIndex(3)->GetHandle();
      TabContextMenuController controller(tab, delegate);
      TabMenuModel menu(&controller, menu_delegate, model, tab);
      const auto item = menu.GetIndexOfCommandId(kCloseInGroup);
      ASSERT_TRUE(item);
      EXPECT_FALSE(menu.IsEnabledAt(*item));
      EXPECT_TRUE(model->IsContextMenuCommandEnabled(
          tab, TabStripModel::CommandCloseTabsToRight));
    }

    const auto before = model->GetTabAtIndex(0)->GetHandle();
    const auto after = model->GetTabAtIndex(4)->GetHandle();
    const auto tab = model->GetTabAtIndex(1)->GetHandle();
    TabContextMenuController controller(tab, delegate);
    TabMenuModel menu(&controller, menu_delegate, model, tab);
    const auto original =
        menu.GetIndexOfCommandId(TabStripModel::CommandCloseTabsToRight);
    const auto item = menu.GetIndexOfCommandId(kCloseInGroup);
    ASSERT_TRUE(original);
    ASSERT_TRUE(item);
    EXPECT_EQ(*original + 1, *item);
    EXPECT_EQ(label, menu.GetLabelAt(*item));
    ASSERT_TRUE(menu.IsEnabledAt(*item));
    menu.ActivatedAt(*item);

    ASSERT_EQ(5, model->count());
    EXPECT_EQ(before, model->GetTabAtIndex(0)->GetHandle());
    EXPECT_EQ(tab, model->GetTabAtIndex(1)->GetHandle());
    EXPECT_EQ(first, model->GetTabGroupForTab(1));
    EXPECT_EQ(after, model->GetTabAtIndex(2)->GetHandle());
    EXPECT_FALSE(model->GetTabGroupForTab(2));
    EXPECT_EQ(second, model->GetTabGroupForTab(3));
    EXPECT_EQ(second, model->GetTabGroupForTab(4));
  }

 private:
  base::test::ScopedFeatureList features_;
};

IN_PROC_BROWSER_TEST_F(RoamuxCloseTabsBelowInGroupTest, Horizontal) {
  CheckMenu(TabStripPlacement::kTop, u"Close Tabs to the Right in Group");
}

IN_PROC_BROWSER_TEST_F(RoamuxCloseTabsBelowInGroupTest, Vertical) {
  CheckMenu(TabStripPlacement::kLeft, u"Close Tabs Below in Group");
}

class RoamuxCloseTabsBelowInGroupRTLTest
    : public RoamuxCloseTabsBelowInGroupTest {
 public:
  void SetUpCommandLine(base::CommandLine* command_line) override {
    RoamuxCloseTabsBelowInGroupTest::SetUpCommandLine(command_line);
    command_line->AppendSwitchASCII(::switches::kForceUIDirection,
                                    ::switches::kForceDirectionRTL);
  }
};

IN_PROC_BROWSER_TEST_F(RoamuxCloseTabsBelowInGroupRTLTest, Horizontal) {
  CheckMenu(TabStripPlacement::kTop, u"Close Tabs to the Left in Group");
}

}  // namespace
}  // namespace roamux::test
