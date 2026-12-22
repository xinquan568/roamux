// SPDX-License-Identifier: Apache-2.0
// roam-324: the pure half of the Settings > System proxy diagnostics — validate
// the destination the user typed, render the RESOLVED PROXY LIST the browser
// reports (plural by design: a lookup returns alternatives and fallback can
// change which one is used), and classify the TEST REQUEST's outcome. Nothing
// here touches a PrefService, a network context or a WebUI: the handler does
// the mojo work and hands the numbers in, so every rule below is unit-testable
// without a browser.

#ifndef ROAMUX_BROWSER_PROXY_PROXY_DIAGNOSTICS_H_
#define ROAMUX_BROWSER_PROXY_PROXY_DIAGNOSTICS_H_

#include <optional>
#include <string>
#include <string_view>

#include "url/gurl.h"

namespace net {
class ProxyInfo;
}

namespace roamux::proxy {

// The destination for one diagnostics run.
struct TestUrlOutcome {
  bool ok = false;
  std::string reason;  // "invalid_url" when !ok
  GURL url;
};

// http/https only, no credentials, no whitespace or control characters (raw or
// percent-decoded).
TestUrlOutcome ValidateTestUrl(std::string_view raw);

enum class ReadoutState {
  kIdle,
  kRunning,
  kOk,
  kFailed,
  kTimedOut,
  kInterrupted,
};

// One readout. `reason` is one of the thirteen tokens the page has copy for;
// `detail` carries the contextual value that copy interpolates (a proxy list, a
// status code, a net-error name, a redirect target) and is never a substitute
// for the reason.
struct ReadoutResult {
  ReadoutState state = ReadoutState::kIdle;
  std::string detail;
  std::string reason;
};

// Readout 1. `info` is present iff `net_error == net::OK` (the mojo contract).
ReadoutResult ClassifyLookup(int net_error,
                             const std::optional<net::ProxyInfo>& info);

// Readout 2, precedence-ordered and total: the first matching rule of the
// twelve in roam-324's plan wins. `redirect_target` is empty unless the
// redirect callback recorded one.
ReadoutResult ClassifyTestRequest(int net_error,
                                  std::optional<int> http_status_code,
                                  const GURL& redirect_target);

}  // namespace roamux::proxy

#endif  // ROAMUX_BROWSER_PROXY_PROXY_DIAGNOSTICS_H_
