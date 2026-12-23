// SPDX-License-Identifier: Apache-2.0
#ifndef ROAMUX_BROWSER_PROXY_PROXY_KILL_SWITCH_H_
#define ROAMUX_BROWSER_PROXY_PROXY_KILL_SWITCH_H_

#include "base/values.h"

class PrefService;

namespace roamux::proxy {

// Called after the settings handler's validation and editability checks.
void WriteProxyConfig(PrefService& service, base::DictValue config);
// An explicit System choice discards the proxy restore point.
void ResetProxyToSystem(PrefService& service);

// The WebRTC toggle has its own restore point, independent of routing mode.
void WriteWebRtcRestriction(PrefService& service);
void ReleaseWebRtcRestriction(PrefService& service);

// Called for each profile before the proxy tracker takes its first snapshot.
void RestoreIfFlagDisabled(PrefService* service);

}  // namespace roamux::proxy

#endif  // ROAMUX_BROWSER_PROXY_PROXY_KILL_SWITCH_H_
