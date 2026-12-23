// SPDX-License-Identifier: Apache-2.0

#ifndef ROAMUX_BROWSER_TABS_CLOSE_OTHER_GROUPS_H_
#define ROAMUX_BROWSER_TABS_CLOSE_OTHER_GROUPS_H_

#include <vector>

namespace roamux::tabs {

// Snapshot in strip order before any closes. M159 keeps each group's tabs
// contiguous, including collapsed groups and both halves of a split. The
// persistable lookup excludes temporary focus selections, which Close group
// cannot close.
template <typename Model, typename GroupId>
std::vector<GroupId> CollectOtherGroups(const Model& model,
                                        const GroupId& keep) {
  std::vector<GroupId> groups;
  bool found_keep = false;
  for (const auto* tab : model) {
    const auto group = tab->GetGroup();
    if (!group || tab->IsPinned()) {
      continue;
    }
    if (*group == keep) {
      found_keep = true;
    } else if ((groups.empty() || groups.back() != *group) &&
               model.IsPersistableTabGroup(*group)) {
      groups.push_back(*group);
    }
  }
  // A stale editor must never turn this into Close All Groups.
  if (!found_keep) {
    groups.clear();
  }
  return groups;
}

}  // namespace roamux::tabs

#endif  // ROAMUX_BROWSER_TABS_CLOSE_OTHER_GROUPS_H_
