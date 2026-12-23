// SPDX-License-Identifier: Apache-2.0
#ifndef ROAMUX_BROWSER_PROXY_WEBRTC_IP_HANDLING_H_
#define ROAMUX_BROWSER_PROXY_WEBRTC_IP_HANDLING_H_

class PrefService;

namespace roamux::proxy {

// Applies the explicit WebRTC choice for a regular profile. Independent of
// routing mode. Repeated requests leave the original restore point intact.
void SetWebRtcUdpRestriction(PrefService& service, bool enabled);

}  // namespace roamux::proxy

#endif  // ROAMUX_BROWSER_PROXY_WEBRTC_IP_HANDLING_H_
