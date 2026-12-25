// SPDX-License-Identifier: Apache-2.0
#include "roamux/browser/proxy/proxy_diagnostics.h"

#include <string>

#include "base/logging.h"
#include "base/strings/escape.h"
#include "base/strings/strcat.h"
#include "base/strings/string_number_conversions.h"
#include "net/base/net_errors.h"
#include "net/proxy_resolution/proxy_info.h"
#include "url/gurl.h"
#include "url/url_constants.h"

namespace roamux::proxy {

namespace {

constexpr char kInvalidUrl[] = "invalid_url";

ReadoutResult Make(ReadoutState state, std::string reason, std::string detail) {
  ReadoutResult result;
  result.state = state;
  result.reason = std::move(reason);
  result.detail = std::move(detail);
  return result;
}

// No ASCII space or control character belongs in a URL the user typed at us; a
// pasted value can carry a trailing CR/LF that GURL would tolerate while the
// field showed something else.
bool HasSpaceOrControl(std::string_view value) {
  for (const char c : value) {
    const unsigned char byte = static_cast<unsigned char>(c);
    if (byte <= ' ' || byte == 0x7f) {
      return true;
    }
  }
  return false;
}

}  // namespace

TestUrlOutcome ValidateTestUrl(std::string_view raw) {
  TestUrlOutcome outcome;
  outcome.reason = kInvalidUrl;
  const std::string decoded = base::UnescapeBinaryURLComponent(raw);
  if (raw.empty() || HasSpaceOrControl(raw) || HasSpaceOrControl(decoded)) {
    DVLOG(1) << "Roamux proxy test URL empty or contains invalid bytes";
    return outcome;
  }
  const GURL url(raw);
  // Only what the fetcher can actually request, and nothing carrying
  // credentials: the proxy password path is upstream's prompt (roam-323's
  // note), not a URL field.
  if (!url.is_valid() || !url.has_host() || url.host().empty() ||
      !(url.SchemeIs(url::kHttpScheme) || url.SchemeIs(url::kHttpsScheme)) ||
      url.has_username() || url.has_password()) {
    DVLOG(1) << "Roamux proxy test URL rejected";
    return outcome;
  }
  outcome.ok = true;
  outcome.reason.clear();
  outcome.url = url;
  return outcome;
}

ReadoutResult ClassifyLookup(int net_error,
                             const std::optional<net::ProxyInfo>& info) {
  if (net_error == net::ERR_ABORTED) {
    // What ProxyLookupRequest's destructor delivers on a graceful
    // network-service teardown, and what our own disconnect handler reports:
    // not a statement about the proxy configuration.
    return Make(ReadoutState::kInterrupted, "interrupted", std::string());
  }
  if (net_error != net::OK || !info.has_value()) {
    LOG(WARNING) << "Roamux proxy lookup failed with code " << net_error;
    return Make(ReadoutState::kFailed, "failed_generic",
                net::ErrorToShortString(net_error));
  }
  if (info->ContainsMultiProxyChain()) {
    // A chain of more than one proxy cannot be written as a PAC string, so it
    // gets its own answer rather than a flattened one that would read as a
    // different configuration.
    return Make(ReadoutState::kOk, "multi_proxy_chain", std::string());
  }
  if (info->is_empty()) {
    LOG(WARNING) << "Roamux proxy lookup returned no routes";
    return Make(ReadoutState::kFailed, "no_response", std::string());
  }
  const std::string pac_string = info->ToPacString();
  if (info->is_direct_only()) {
    return Make(ReadoutState::kOk, "direct", pac_string);
  }
  // Deliberately the whole list, fallback entries included: which entry gets
  // used can change.
  return Make(ReadoutState::kOk, "ok", pac_string);
}

ReadoutResult ClassifyTestRequest(int net_error,
                                  std::optional<int> http_status_code,
                                  const GURL& redirect_target) {
  // The rules are precedence-ordered (roam-324's plan, twelve rows); the first
  // match wins, and the order is the substance — a 407 must survive anything
  // that happens afterwards, and a transport error must not be hidden by a
  // status that arrived before it.
  // net::ErrorToShortString hits DUMP_WILL_BE_NOTREACHED (fatal in a DCHECK
  // build) for a value it has no name for, so it must be GUARDED rather than
  // called and then second-guessed: net::IsOkOrDefinedError is the non-fatal
  // predicate for that. An undefined code then still gets something a user can
  // report — its number — instead of crashing us or printing "<unknown>".
  const std::string error_name = net::IsOkOrDefinedError(net_error)
                                     ? net::ErrorToShortString(net_error)
                                     : base::NumberToString(net_error);

  // 1. An observed 407 is the one observation the issue forbids losing.
  if (http_status_code == 407) {
    DVLOG(1) << "Roamux proxy test requires authentication";
    return Make(ReadoutState::kFailed, "auth_required", error_name);
  }
  // 2-4. Transport outcomes that beat any status.
  if (net_error == net::ERR_INSUFFICIENT_RESOURCES) {
    DVLOG(1) << "Roamux proxy test response exceeds size limit";
    return Make(ReadoutState::kFailed, "body_too_large", error_name);
  }
  if (net_error == net::ERR_TIMED_OUT) {
    DVLOG(1) << "Roamux proxy test timed out";
    return Make(ReadoutState::kTimedOut, "timed_out", error_name);
  }
  if (net_error == net::ERR_ABORTED) {
    return Make(ReadoutState::kInterrupted, "interrupted", error_name);
  }
  // 5. A redirect we intercepted, always with its target (the copy interpolates
  // it).
  if (!redirect_target.is_empty()) {
    DVLOG(1) << "Roamux proxy test stopped at redirect";
    return Make(ReadoutState::kFailed, "redirected", redirect_target.spec());
  }
  if (http_status_code.has_value()) {
    const int status = *http_status_code;
    const std::string status_text = base::NumberToString(status);
    // 8 precedes 9: a status that arrived alongside an error is a failure that
    // keeps BOTH, whatever the status was.
    if (net_error != net::OK) {
      LOG(WARNING) << "Roamux proxy response failed with code " << net_error;
      return Make(ReadoutState::kFailed, "failed_generic",
                  base::StrCat({status_text, " ", error_name}));
    }
    // 9. Outside the HTTP range there is nothing to report as a result.
    if (status < 100 || status > 599) {
      LOG(WARNING) << "Roamux proxy test returned invalid HTTP status";
      return Make(ReadoutState::kFailed, "no_response", status_text);
    }
    {
      // 6/7. The transport completed; the status is shown as itself. A 3xx with
      // no usable target lands here rather than being mislabelled a redirect.
      if (status >= 200 && status < 300) {
        return Make(ReadoutState::kOk, "ok", status_text);
      }
      return Make(ReadoutState::kOk, "ok_with_status", status_text);
    }
  }
  // 11. Neither a status nor an error to name.
  if (net_error == net::OK) {
    LOG(WARNING) << "Roamux proxy test received no response";
    return Make(ReadoutState::kFailed, "no_response", std::string());
  }
  // 10. The proxy-path errors collapse onto one neutral reason, with the name
  // kept beside it.
  if (net_error == net::ERR_PROXY_CONNECTION_FAILED ||
      net_error == net::ERR_PROXY_AUTH_UNSUPPORTED ||
      net_error == net::ERR_TUNNEL_CONNECTION_FAILED) {
    LOG(WARNING) << "Roamux proxy unreachable with code " << net_error;
    return Make(ReadoutState::kFailed, "proxy_unreachable", error_name);
  }
  // 12. Anything else, including ERR_FAILED — which is what a dead
  // network-service pipe produces and is not attributable to the proxy
  // configuration.
  LOG(WARNING) << "Roamux proxy test failed with code " << net_error;
  return Make(ReadoutState::kFailed, "failed_generic", error_name);
}

}  // namespace roamux::proxy
