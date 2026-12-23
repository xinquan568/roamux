// SPDX-License-Identifier: Apache-2.0

#include <string>
#include <vector>

#include "base/memory/raw_ptr.h"
#include "base/test/run_until.h"
#include "base/test/scoped_feature_list.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/tab_group_sync/tab_group_sync_service_factory.h"
#include "chrome/browser/ui/browser.h"
#include "chrome/browser/ui/browser_tabstrip.h"
#include "chrome/browser/ui/tabs/split_tab_metrics.h"
#include "chrome/browser/ui/tabs/tab_group_model.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/browser/ui/views/frame/browser_view.h"
#include "chrome/browser/ui/views/frame/vertical_tab_strip_region_view.h"
#include "chrome/browser/ui/views/tabs/groups/tab_group_editor_bubble_view.h"
#include "chrome/browser/ui/views/tabs/tab_strip.h"
#include "components/saved_tab_groups/public/saved_tab_group.h"
#include "components/saved_tab_groups/public/tab_group_sync_service.h"
#include "components/split_tabs/split_tab_visual_data.h"
#include "components/tab_groups/tab_group_color.h"
#include "components/tab_groups/tab_group_id.h"
#include "components/tab_groups/tab_group_visual_data.h"
#include "components/tabs/public/tab_interface.h"
#include "content/public/test/browser_test.h"
#include "roamux/common/roamux_features.h"
#include "roamux/common/tab_strip_placement.h"
#include "roamux/test/support/roamux_browser_test.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "ui/views/controls/button/label_button.h"
#include "ui/views/interaction/element_tracker_views.h"
#include "ui/views/test/button_test_api.h"
#include "ui/views/view_utils.h"
#include "ui/views/widget/widget.h"
#include "url/gurl.h"

namespace roamux::test {
namespace {

using Bubble = TabGroupEditorBubbleView;
using tab_groups::TabGroupId;

class RoamuxCloseOtherGroupsTest
    : public RoamuxBrowserTest,
      public testing::WithParamInterface<TabStripPlacement> {
 protected:
  RoamuxCloseOtherGroupsTest() {
    features_.InitAndEnableFeature(features::kTabStripPosition);
  }

  void SetUpOnMainThread() override {
    RoamuxBrowserTest::SetUpOnMainThread();
    SetTabStripPlacement(browser()->GetProfile()->GetPrefs(), GetParam());
    auto* window = CreateBrowser(browser()->GetProfile());
    auto* view = BrowserView::GetBrowserViewForBrowser(window);
    ASSERT_TRUE(view);
    if (GetParam() == TabStripPlacement::kLeft) {
      ASSERT_TRUE(view->vertical_tab_strip_region_view_for_testing());
      ASSERT_TRUE(view->vertical_tab_strip_region_view_for_testing()
                      ->GetVisible());
    } else {
      ASSERT_TRUE(view->horizontal_tab_strip_for_testing());
      ASSERT_TRUE(view->horizontal_tab_strip_for_testing()->GetVisible());
    }

    // Pinned, ungrouped, A A, B B, C C. Start with only B grouped.
    model_ = window->GetTabStripModel();
    for (int i = 0; i < 7; ++i) {
      chrome::AddTabAt(window, GURL("about:blank"), -1, /*foreground=*/false);
    }
    ASSERT_EQ(8, model_->count());
    model_->SetTabPinned(0, true);
    b_ = model_->AddToNewGroup({4, 5});
    model_->ActivateTabAt(4);
  }

  void TearDownOnMainThread() override {
    model_ = nullptr;
    RoamuxBrowserTest::TearDownOnMainThread();
  }

  void CheckMenu(bool enabled) {
    model_->OpenTabGroupEditor(b_);
    auto visible_bubbles = [] {
      return views::ElementTrackerViews::GetInstance()
          ->GetAllMatchingViewsInAnyContext(Bubble::kTabGroupEditorBubbleViewId,
                                            /*require_visible=*/true);
    };
    ASSERT_TRUE(
        base::test::RunUntil([&] { return !visible_bubbles().empty(); }));
    const auto bubbles = visible_bubbles();
    ASSERT_EQ(1u, bubbles.size());
    auto* bubble = bubbles.front();
    auto* close =
        bubble->GetViewByID(Bubble::TAB_GROUP_HEADER_CXMENU_CLOSE_GROUP);
    auto* button = views::AsViewClass<views::LabelButton>(bubble->GetViewByID(
        Bubble::TAB_GROUP_HEADER_CXMENU_CLOSE_OTHER_GROUPS));
    ASSERT_TRUE(close);
    ASSERT_TRUE(button);
    ASSERT_TRUE(bubble->GetIndexOf(close));
    EXPECT_EQ(*bubble->GetIndexOf(close) + 1, bubble->GetIndexOf(button));
    EXPECT_TRUE(button->GetVisible());
    EXPECT_EQ(u"Close Other Groups", button->GetText());
    ASSERT_EQ(enabled, button->GetEnabled());

    auto widget = bubble->GetWidget()->GetWeakPtr();
    if (enabled) {
      views::test::ButtonTestApi(button).NotifyDefaultMouseClick();
    } else {
      widget->Close();
    }
    EXPECT_TRUE(base::test::RunUntil(
        [&] { return !widget || widget->IsClosed(); }));
  }

  void CloseAndCheckSurvivors() {
    const auto pinned = model_->GetTabAtIndex(0)->GetHandle();
    const auto ungrouped = model_->GetTabAtIndex(1)->GetHandle();
    const auto first = model_->GetTabAtIndex(4)->GetHandle();
    const auto second = model_->GetTabAtIndex(5)->GetHandle();

    ASSERT_NO_FATAL_FAILURE(CheckMenu(/*enabled=*/true));

    ASSERT_EQ(4, model_->count());
    EXPECT_EQ(std::vector<TabGroupId>{b_},
              model_->group_model()->ListTabGroups());
    EXPECT_EQ(pinned, model_->GetTabAtIndex(0)->GetHandle());
    EXPECT_TRUE(model_->IsTabPinned(0));
    EXPECT_FALSE(model_->GetTabGroupForTab(0));
    EXPECT_EQ(ungrouped, model_->GetTabAtIndex(1)->GetHandle());
    EXPECT_FALSE(model_->IsTabPinned(1));
    EXPECT_FALSE(model_->GetTabGroupForTab(1));
    EXPECT_EQ(first, model_->GetTabAtIndex(2)->GetHandle());
    EXPECT_EQ(second, model_->GetTabAtIndex(3)->GetHandle());
    EXPECT_EQ(b_, model_->GetTabGroupForTab(2));
    EXPECT_EQ(b_, model_->GetTabGroupForTab(3));
    ASSERT_TRUE(model_->ContainsIndex(model_->active_index()));
    EXPECT_EQ(model_->GetTabAtIndex(model_->active_index()),
              model_->GetActiveTab());
  }

  base::test::ScopedFeatureList features_;
  raw_ptr<TabStripModel> model_ = nullptr;
  TabGroupId b_ = TabGroupId::GenerateNew();
};

INSTANTIATE_TEST_SUITE_P(
    Strips,
    RoamuxCloseOtherGroupsTest,
    testing::Values(TabStripPlacement::kTop, TabStripPlacement::kLeft),
    [](const testing::TestParamInfo<TabStripPlacement>& info) {
      return info.param == TabStripPlacement::kLeft ? std::string("Vertical")
                                                    : std::string("Horizontal");
    });

IN_PROC_BROWSER_TEST_P(RoamuxCloseOtherGroupsTest, OnlyGroupDisabled) {
  CheckMenu(/*enabled=*/false);
}

IN_PROC_BROWSER_TEST_P(RoamuxCloseOtherGroupsTest, KeepsActiveGroup) {
  model_->AddToNewGroup({2, 3});
  model_->AddToNewGroup({6, 7});
  const auto active = model_->GetActiveTab()->GetHandle();
  ASSERT_NO_FATAL_FAILURE(CloseAndCheckSurvivors());
  EXPECT_EQ(active, model_->GetActiveTab()->GetHandle());
}

IN_PROC_BROWSER_TEST_P(RoamuxCloseOtherGroupsTest, ActiveAndCollapsedGroups) {
  const auto a = model_->AddToNewGroup({2, 3});
  const auto c = model_->AddToNewGroup({6, 7});
  model_->ActivateTabAt(2);
  model_->ChangeTabGroupVisuals(
      c, tab_groups::TabGroupVisualData(
             u"C", tab_groups::TabGroupColorId::kBlue, /*is_collapsed=*/true));
  ASSERT_TRUE(model_->IsGroupCollapsed(c));
  ASSERT_EQ(a, model_->GetActiveTab()->GetGroup());
  CloseAndCheckSurvivors();
}

IN_PROC_BROWSER_TEST_P(RoamuxCloseOtherGroupsTest, SplitInOtherGroup) {
  const auto a = model_->AddToNewGroup({2, 3});
  model_->AddToNewGroup({6, 7});
  model_->ActivateTabAt(2);
  const auto split = model_->AddToNewSplit(
      {3}, split_tabs::SplitTabVisualData(),
      split_tabs::SplitTabCreatedSource::kToolbarButton);
  ASSERT_EQ(split, model_->GetSplitForTab(2));
  ASSERT_EQ(split, model_->GetSplitForTab(3));
  ASSERT_EQ(a, model_->GetTabGroupForTab(2));
  ASSERT_EQ(a, model_->GetTabGroupForTab(3));
  ASSERT_NO_FATAL_FAILURE(CloseAndCheckSurvivors());
  for (int i = 0; i < model_->count(); ++i) {
    EXPECT_FALSE(model_->GetSplitForTab(i));
  }
}

IN_PROC_BROWSER_TEST_P(RoamuxCloseOtherGroupsTest, SavedGroupStaysSaved) {
  auto* service = tab_groups::TabGroupSyncServiceFactory::GetForProfile(
      browser()->GetProfile());
  if (!service) {
    GTEST_SKIP() << "Tab group sync service unavailable in this profile";
  }
  const auto a = model_->AddToNewGroup({2, 3});
  model_->AddToNewGroup({6, 7});
  ASSERT_TRUE(base::test::RunUntil([&] {
    auto group = service->GetGroup(a);
    return group && group->saved_tabs().size() == 2;
  }));
  const auto guid = service->GetGroup(a)->saved_guid();

  ASSERT_NO_FATAL_FAILURE(CloseAndCheckSurvivors());

  const auto saved = service->GetGroup(guid);
  ASSERT_TRUE(saved);
  EXPECT_FALSE(saved->local_group_id());
  EXPECT_EQ(2u, saved->saved_tabs().size());
}

}  // namespace
}  // namespace roamux::test
