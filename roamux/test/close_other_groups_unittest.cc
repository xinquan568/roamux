// SPDX-License-Identifier: Apache-2.0

#include "roamux/browser/tabs/close_other_groups.h"

#include <initializer_list>
#include <optional>
#include <vector>

#include "testing/gtest/include/gtest/gtest.h"

namespace roamux::tabs {
namespace {

struct Tab {
  std::optional<char> group;
  bool pinned = false;
  bool collapsed = false;

  std::optional<char> GetGroup() const { return group; }
  bool IsPinned() const { return pinned; }
};

struct Strip {
  std::vector<const Tab*> tabs;

  auto begin() const { return tabs.begin(); }
  auto end() const { return tabs.end(); }
  bool IsPersistableTabGroup(char id) const { return id != 'E'; }
};

std::vector<char> Targets(std::initializer_list<Tab> tabs) {
  Strip strip;
  for (const auto& tab : tabs) {
    strip.tabs.push_back(&tab);
  }
  return CollectOtherGroups(strip, 'B');
}

TEST(CloseOtherGroupsTest, ExcludesClickedGroupPinnedAndUngroupedTabs) {
  EXPECT_EQ((std::vector<char>{'A', 'C'}),
            Targets({{std::nullopt, true}, {'A'}, {'A'}, {std::nullopt},
                     {'B'}, {'B'}, {'C'}, {std::nullopt}}));
}

TEST(CloseOtherGroupsTest, OnlyGroupDisabled) {
  EXPECT_TRUE(Targets({{std::nullopt}, {'B'}, {'B'}}).empty());
}

TEST(CloseOtherGroupsTest, IncludesCollapsedGroupOnce) {
  EXPECT_EQ((std::vector<char>{'C'}),
            Targets({{'B'}, {'C', false, true}, {'C', false, true}}));
}

TEST(CloseOtherGroupsTest, StableStripOrderRegardlessOfGroupId) {
  const std::initializer_list<Tab> strip = {{'C'}, {'B'}, {'A'}, {'A'}};
  const std::vector<char> expected{'C', 'A'};
  EXPECT_EQ(expected, Targets(strip));
  EXPECT_EQ(expected, Targets(strip));
}

TEST(CloseOtherGroupsTest, MissingClickedGroupDoesNothing) {
  EXPECT_TRUE(Targets({{'A'}, {'C'}}).empty());
}

TEST(CloseOtherGroupsTest, IgnoresEphemeralFocusSelection) {
  EXPECT_TRUE(Targets({{'B'}, {'E'}}).empty());
}

}  // namespace
}  // namespace roamux::tabs
