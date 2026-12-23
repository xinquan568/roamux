// SPDX-License-Identifier: Apache-2.0
#include "roamux/browser/proxy/webrtc_ip_handling.h"

#include "base/values.h"
#include "chrome/common/pref_names.h"
#include "components/prefs/pref_service.h"
#include "roamux/browser/proxy/proxy_kill_switch.h"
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
  if (!enabled) {
    ReleaseWebRtcRestriction(service);
  } else if (!restricted) {
    WriteWebRtcRestriction(service);
  }
}

}  // namespace roamux::proxy
