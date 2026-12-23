// SPDX-License-Identifier: Apache-2.0
#include "roamux/browser/proxy/webrtc_ip_handling.h"

#include <string>
#include <utility>

#include "base/values.h"
#include "chrome/common/pref_names.h"
#include "components/prefs/pref_service.h"
#include "roamux/common/roamux_prefs.h"
#include "third_party/blink/public/common/peerconnection/webrtc_ip_handling_policy.h"

namespace roamux::proxy {

void SetWebRtcUdpRestriction(PrefService& service, bool enabled) {
  const auto* pref = service.FindPreference(::prefs::kWebRTCIPHandlingPolicy);
  if (!pref->IsUserModifiable()) {
    return;
  }

  const base::Value* user =
      service.GetUserPrefValue(::prefs::kWebRTCIPHandlingPolicy);
  const bool restricted =
      user && user->GetString() == blink::kWebRTCIPHandlingDisableNonProxiedUdp;
  if (enabled) {
    if (restricted) {
      return;
    }
    // Keep an explicit marker even for absence. A user string may be empty
    // or equal to the registered default, and must survive a restart as-is.
    base::DictValue backup;
    if (user) {
      backup.Set("previous", user->GetString());
    } else {
      backup.Set("absent", true);
    }
    service.SetDict(prefs::kWebRtcIpHandlingBackup, std::move(backup));
    service.SetString(::prefs::kWebRTCIPHandlingPolicy,
                      blink::kWebRTCIPHandlingDisableNonProxiedUdp);
    return;
  }

  // A stale Off request must never overwrite a newer choice from elsewhere.
  if (restricted) {
    const std::string* previous =
        service.GetDict(prefs::kWebRtcIpHandlingBackup).FindString("previous");
    if (previous) {
      service.SetString(::prefs::kWebRTCIPHandlingPolicy, *previous);
    } else {
      service.ClearPref(::prefs::kWebRTCIPHandlingPolicy);
    }
  }
  service.ClearPref(prefs::kWebRtcIpHandlingBackup);
}

}  // namespace roamux::proxy
