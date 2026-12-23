// SPDX-License-Identifier: Apache-2.0

#ifndef ROAMUX_BROWSER_TABS_CLOSE_TABS_BELOW_IN_GROUP_H_
#define ROAMUX_BROWSER_TABS_CLOSE_TABS_BELOW_IN_GROUP_H_

#include <vector>

#include "components/tabs/public/tab_context_menu_command.h"

namespace roamux::tabs {

// M159 TabStripModel::GetTabsClosedByCommand uses tab handles in strip order.
// Keep the iteration independent of the browser layer so the same code can
// run against lightweight tab and selection fixtures.
template <typename Iterator, typename Selection, typename OptionalGroup>
auto CollectTabsToClose(::tabs::TabContextMenuCommand command,
                        Iterator first,
                        Iterator context,
                        Iterator end,
                        const Selection& selection,
                        OptionalGroup focused_group) {
  auto* invoked = *context;
  std::vector<decltype(invoked->GetHandle())> result;
  const bool in_group = command == ::tabs::CommandCloseTabsToRightInGroup;
  const auto group = invoked->GetGroup();
  if (in_group && !group) {
    return result;
  }

  const bool invoked_selected = selection.IsSelected(invoked);
  const auto split = invoked->GetSplit();
  auto it = command == ::tabs::CommandCloseOtherTabs ? first : context;
  for (; it != end; ++it) {
    auto* tab = *it;
    if ((in_group || invoked_selected) && selection.IsSelected(tab)) {
      // A later selection (even in another group) moves the boundary past
      // every candidate so far. The upstream commands keep gaps eligible.
      if (in_group && invoked_selected) {
        result.clear();
      }
      continue;
    }
    if (tab == invoked || tab->IsPinned() ||
        (focused_group && tab->GetGroup() != focused_group) ||
        (in_group && tab->GetGroup() != group)) {
      continue;
    }
    // A selected split is selected as a whole. Otherwise protect its peers.
    if (!invoked_selected && split && tab->GetSplit() == split) {
      continue;
    }
    result.push_back(tab->GetHandle());
  }
  return result;
}

}  // namespace roamux::tabs

#endif  // ROAMUX_BROWSER_TABS_CLOSE_TABS_BELOW_IN_GROUP_H_
