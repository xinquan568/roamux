// SPDX-License-Identifier: Apache-2.0

#include "roamux/browser/tabs/close_tabs_below_in_group.h"

#include <optional>
#include <vector>

#include "testing/gtest/include/gtest/gtest.h"

namespace roamux::tabs {
namespace {

struct Tab {
  int index;
  std::optional<int> group;
  std::optional<int> split = std::nullopt;
  bool pinned = false;
  bool selected = false;

  int GetHandle() const { return index; }
  std::optional<int> GetGroup() const { return group; }
  std::optional<int> GetSplit() const { return split; }
  bool IsPinned() const { return pinned; }
};

struct Selection {
  bool IsSelected(const Tab* tab) const { return tab->selected; }
};

class CloseTabsBelowInGroupTest : public testing::Test {
 protected:
  std::vector<int> Targets(int index,
                           ::tabs::TabContextMenuCommand command =
                               ::tabs::CommandCloseTabsToRightInGroup) {
    std::vector<Tab*> strip;
    for (auto& tab : tabs_) {
      strip.push_back(&tab);
    }
    return CollectTabsToClose(command, strip.begin(), strip.begin() + index,
                              strip.end(), Selection(), focus_);
  }

  std::optional<int> focus_;
  std::vector<Tab> tabs_ = {{0, std::nullopt}, {1, 1}, {2, 1}, {3, 1}, {4, 1},
                            {5, std::nullopt}, {6, 2}, {7, 2}};
};

TEST_F(CloseTabsBelowInGroupTest, OnlyRestOfMiddleGroup) {
  EXPECT_EQ((std::vector<int>{2, 3, 4}), Targets(1));
}

TEST_F(CloseTabsBelowInGroupTest, LastInGroupDisabled) {
  EXPECT_TRUE(Targets(4).empty());
}

TEST_F(CloseTabsBelowInGroupTest, UngroupedDisabled) {
  EXPECT_TRUE(Targets(0).empty());
}

TEST_F(CloseTabsBelowInGroupTest, StartsAfterLastSelectionAndPreservesGap) {
  tabs_[1].selected = tabs_[3].selected = true;
  EXPECT_EQ((std::vector<int>{4}), Targets(1));
  EXPECT_EQ((std::vector<int>{4}), Targets(3));
}

TEST_F(CloseTabsBelowInGroupTest,
       UnselectedContextKeepsSelectionAndUsesOwnStart) {
  tabs_[3].selected = true;
  EXPECT_EQ((std::vector<int>{2, 4}), Targets(1));
}

TEST_F(CloseTabsBelowInGroupTest, SelectionBeyondGroupLeavesNothing) {
  tabs_[1].selected = tabs_[6].selected = true;
  EXPECT_TRUE(Targets(1).empty());
}

TEST_F(CloseTabsBelowInGroupTest, SkipsInvokedSplitAndPinnedTabs) {
  tabs_[1].split = tabs_[2].split = 10;
  tabs_[3].pinned = true;
  EXPECT_EQ((std::vector<int>{4}), Targets(1));
}

TEST_F(CloseTabsBelowInGroupTest, RespectsFocusedGroup) {
  focus_ = 2;
  EXPECT_TRUE(Targets(1).empty());
  EXPECT_EQ((std::vector<int>{7}), Targets(6));
}

TEST_F(CloseTabsBelowInGroupTest, CloseTabsToRightStillCrossesGroupBoundaries) {
  EXPECT_EQ((std::vector<int>{2, 3, 4, 5, 6, 7}),
            Targets(1, ::tabs::CommandCloseTabsToRight));
  tabs_[1].selected = tabs_[3].selected = true;
  EXPECT_EQ((std::vector<int>{2, 4, 5, 6, 7}),
            Targets(1, ::tabs::CommandCloseTabsToRight));
}

TEST_F(CloseTabsBelowInGroupTest, CloseOtherTabsStillIncludesEarlierTabs) {
  tabs_[0].pinned = true;
  tabs_[2].selected = tabs_[3].selected = true;
  EXPECT_EQ((std::vector<int>{1, 4, 5, 6, 7}),
            Targets(3, ::tabs::CommandCloseOtherTabs));
}

}  // namespace
}  // namespace roamux::tabs
