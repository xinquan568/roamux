// SPDX-License-Identifier: Apache-2.0
#include "roamux/browser/ui/webui/roamux_proxy_handler.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/feature_list.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/memory/weak_ptr.h"
#include "base/strings/string_number_conversions.h"
#include "base/timer/timer.h"
#include "chrome/browser/policy/profile_policy_connector.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/common/pref_names.h"
#include "components/prefs/pref_service.h"
#include "components/proxy_config/pref_proxy_config_tracker_impl.h"
#include "components/proxy_config/proxy_config_dictionary.h"
#include "components/proxy_config/proxy_config_pref_names.h"
#include "components/proxy_config/proxy_prefs.h"
#include "content/public/browser/storage_partition.h"
#include "extensions/browser/extension_pref_value_map.h"
#include "extensions/browser/extension_pref_value_map_factory.h"
#include "extensions/browser/extension_registry.h"
#include "mojo/public/cpp/bindings/pending_remote.h"
#include "mojo/public/cpp/bindings/receiver.h"
#include "net/base/isolation_info.h"
#include "net/base/load_flags.h"
#include "net/base/net_errors.h"
#include "net/base/network_anonymization_key.h"
#include "net/base/proxy_server.h"
#include "net/base/proxy_string_util.h"
#include "net/http/http_response_headers.h"
#include "net/proxy_resolution/proxy_config.h"
#include "net/proxy_resolution/proxy_config_with_annotation.h"
#include "net/proxy_resolution/proxy_info.h"
#include "net/traffic_annotation/network_traffic_annotation.h"
#include "net/url_request/redirect_info.h"
#include "roamux/browser/proxy/proxy_config_builder.h"
#include "roamux/browser/proxy/proxy_diagnostics.h"
#include "roamux/browser/proxy/proxy_kill_switch.h"
#include "roamux/browser/proxy/webrtc_ip_handling.h"
#include "roamux/common/roamux_features.h"
#include "services/network/public/cpp/resource_request.h"
#include "services/network/public/cpp/shared_url_loader_factory.h"
#include "services/network/public/cpp/simple_url_loader.h"
#include "services/network/public/mojom/network_context.mojom.h"
#include "services/network/public/mojom/proxy_lookup_client.mojom.h"
#include "services/network/public/mojom/url_response_head.mojom.h"
#include "third_party/blink/public/common/peerconnection/webrtc_ip_handling_policy.h"
#include "url/origin.h"

namespace roamux {

namespace {

base::TimeDelta g_diagnostics_deadline = base::Seconds(5);

// The page's mode tokens; they are the builder's Mode in string form.
constexpr char kModeSystem[] = "system";
constexpr char kModeDirect[] = "direct";
constexpr char kModeManual[] = "manual";
constexpr char kModePac[] = "pac";

std::string ModeToken(ProxyPrefs::ProxyMode mode) {
  switch (mode) {
    case ProxyPrefs::MODE_DIRECT:
      return kModeDirect;
    case ProxyPrefs::MODE_FIXED_SERVERS:
      return kModeManual;
    case ProxyPrefs::MODE_PAC_SCRIPT:
      return kModePac;
    case ProxyPrefs::MODE_AUTO_DETECT:
      // Not offered by this section (WPAD is a non-goal); report it honestly so
      // the page can say the configuration came from elsewhere.
      return "auto_detect";
    case ProxyPrefs::MODE_SYSTEM:
    case ProxyPrefs::kModeCount:
      return kModeSystem;
  }
  return kModeSystem;
}

base::DictValue Error(std::string field, std::string reason) {
  base::DictValue error;
  error.Set("field", std::move(field));
  error.Set("reason", std::move(reason));
  return error;
}

std::string StringField(const base::DictValue& fields, std::string_view key) {
  const std::string* value = fields.FindString(key);
  return value ? *value : std::string();
}

// A mode we do not recognise is a malformed message, not a request for the
// system configuration: defaulting it to kSystem would let a misspelling (or a
// fields dictionary with no mode at all) silently clear a saved proxy.
[[nodiscard]] std::optional<proxy::Input> ToInput(
    const base::DictValue& fields) {
  proxy::Input input;
  const std::string mode = StringField(fields, "mode");
  if (mode == kModeSystem) {
    input.mode = proxy::Mode::kSystem;
  } else if (mode == kModeDirect) {
    input.mode = proxy::Mode::kDirect;
  } else if (mode == kModeManual) {
    input.mode = proxy::Mode::kManual;
  } else if (mode == kModePac) {
    input.mode = proxy::Mode::kPac;
  } else {
    DVLOG(1) << "Roamux unknown proxy configuration mode";
    return std::nullopt;
  }
  input.scheme = StringField(fields, "scheme");
  input.host = StringField(fields, "host");
  input.port = StringField(fields, "port");
  input.bypass_list = StringField(fields, "bypassList");
  input.pac_url = StringField(fields, "pacUrl");
  input.pac_mandatory = fields.FindBool("pacMandatory").value_or(true);
  return input;
}

}  // namespace

// ---- roam-324: one diagnostics run ----------------------------------------
// Owns the lookup, the fetch and the deadline. Two readouts are answered
// independently and neither is ever merged into the other: the whole point of
// the feature is that "the list resolved" and "the request failed" can be true
// at once. Every terminal state is written once, by the readout's own
// completion; Finalize() may only fill what is still outstanding.
class RoamuxProxyHandler::DiagnosticsRun
    : public network::mojom::ProxyLookupClient {
 public:
  enum class Cause { kComplete, kStopped, kTeardown, kDeadline };

  DiagnosticsRun(int run_id,
                 const GURL& url,
                 int generation_at_start,
                 base::OnceCallback<void(base::DictValue)> done)
      : run_id_(run_id),
        url_(url),
        generation_at_start_(generation_at_start),
        isolation_info_(net::IsolationInfo::CreateForInternalRequest(
            url::Origin::Create(url))),
        done_(std::move(done)) {}

  DiagnosticsRun(const DiagnosticsRun&) = delete;
  DiagnosticsRun& operator=(const DiagnosticsRun&) = delete;

  ~DiagnosticsRun() override = default;

  int run_id() const { return run_id_; }
  const GURL& url() const { return url_; }
  int generation_at_start() const { return generation_at_start_; }
  const net::IsolationInfo& isolation_info() const { return isolation_info_; }

  void Start(network::mojom::NetworkContext* network_context,
             scoped_refptr<network::SharedURLLoaderFactory> factory) {
    StartLookup(network_context);
    StartRequest(std::move(factory));
    // One deadline covers both readouts: the lookup has no timeout of its own,
    // and a PAC script that never answers must not wedge the section.
    deadline_.Start(
        FROM_HERE, g_diagnostics_deadline,
        base::BindOnce(&DiagnosticsRun::Finalize, weak_factory_.GetWeakPtr(),
                       Cause::kDeadline));
  }

  // The only path that settles. Idempotent: after the first call `done_` is
  // null and nothing else is delivered.
  void Finalize(Cause cause) {
    if (!done_) {
      return;
    }
    deadline_.Stop();
    receiver_.reset();
    loader_.reset();
    const proxy::ReadoutState filler = cause == Cause::kDeadline
                                           ? proxy::ReadoutState::kTimedOut
                                           : proxy::ReadoutState::kInterrupted;
    const char* filler_reason =
        cause == Cause::kDeadline ? "timed_out" : "interrupted";
    for (proxy::ReadoutResult* readout : {&lookup_, &request_}) {
      if (!IsTerminal(*readout)) {
        readout->state = filler;
        readout->reason = filler_reason;
      }
    }
    base::DictValue result;
    result.Set("runId", run_id_);
    result.Set("url", url_.spec());
    result.Set("lookup", ToValue(lookup_));
    result.Set("request", ToValue(request_));
    // `freshness` is stamped by the handler, which owns the current generation.
    std::move(done_).Run(std::move(result));
  }

  bool has_response_headers() const { return status_.has_value(); }

  bool settled() const { return !done_; }

  std::string lookup_state_token() const { return StateToken(lookup_.state); }

 private:
  static bool IsTerminal(const proxy::ReadoutResult& readout) {
    return readout.state != proxy::ReadoutState::kIdle &&
           readout.state != proxy::ReadoutState::kRunning;
  }

  static base::DictValue ToValue(const proxy::ReadoutResult& readout) {
    base::DictValue value;
    value.Set("state", StateToken(readout.state));
    value.Set("reason", readout.reason);
    value.Set("detail", readout.detail);
    return value;
  }

  static std::string StateToken(proxy::ReadoutState state) {
    switch (state) {
      case proxy::ReadoutState::kIdle:
        return "idle";
      case proxy::ReadoutState::kRunning:
        return "running";
      case proxy::ReadoutState::kOk:
        return "ok";
      case proxy::ReadoutState::kFailed:
        return "failed";
      case proxy::ReadoutState::kTimedOut:
        return "timed_out";
      case proxy::ReadoutState::kInterrupted:
        return "interrupted";
    }
  }

  void StartLookup(network::mojom::NetworkContext* network_context) {
    lookup_.state = proxy::ReadoutState::kRunning;
    // A disconnect BEFORE the lookup's own completion is the one
    // network-service loss signal we actually have; after completion the
    // receiver is reset by us, so `lookup_completed_` keeps a racing disconnect
    // from re-reporting.
    // Bind first: set_disconnect_handler DCHECKs is_bound() (the ash caller's
    // order too).
    mojo::PendingRemote<network::mojom::ProxyLookupClient> client =
        receiver_.BindNewPipeAndPassRemote();
    receiver_.set_disconnect_handler(base::BindOnce(
        &DiagnosticsRun::OnLookupDisconnected, base::Unretained(this)));
    network_context->LookUpProxyForURL(
        url_, isolation_info_.network_anonymization_key(), std::move(client));
  }

  void StartRequest(scoped_refptr<network::SharedURLLoaderFactory> factory) {
    request_.state = proxy::ReadoutState::kRunning;
    auto resource_request = std::make_unique<network::ResourceRequest>();
    resource_request->url = url_;
    resource_request->method = "GET";
    // No site cookies, no cache in either direction, no login prompt, and the
    // redirect is ours to report rather than to follow.
    resource_request->credentials_mode = network::mojom::CredentialsMode::kOmit;
    resource_request->load_flags =
        net::LOAD_BYPASS_CACHE | net::LOAD_DISABLE_CACHE;
    resource_request->redirect_mode = network::mojom::RedirectMode::kError;
    resource_request->do_not_prompt_for_login = true;
    // The same isolation the lookup's NAK came from, so the two readouts are
    // answers about the same request shape (roam-324 O2).
    resource_request->trusted_params =
        network::ResourceRequest::TrustedParams();
    resource_request->trusted_params->isolation_info = isolation_info_;

    // roam-324 / plan decision D7: this annotation is deliberately NOT mirrored
    // into tools/traffic_annotation/summary/{annotations.xml,grouping.xml}. The
    // auditor that validates those files does not run on this host platform
    // (SUPPORTED_PLATFORMS = ["linux", "windows", "android", "chromeos"]) and
    // no entry there carries `mac` in its os_list, so an entry would be an
    // unvalidated edit to an upstream file. Its correctness is a review
    // obligation instead — see roamux/patches/README.md, row 0076.
    loader_ = network::SimpleURLLoader::Create(
        std::move(resource_request),
        net::DefineNetworkTrafficAnnotation("roamux_proxy_diagnostics",
                                            R"anno(
          semantics {
            sender: "Roamux proxy diagnostics (Settings > System)"
            description:
              "When the user presses Run in the per-profile proxy section, the "
              "browser makes one request to the address the user typed there, "
              "through this profile's own proxy configuration, so the section "
              "can report whether that configuration actually carries a "
              "request. Nothing is fetched when the page is merely opened."
            trigger:
              "The user pressing Run in Settings > System > proxy diagnostics."
            data:
              "The URL the user typed into the diagnostics field, which is sent "
              "to the proxy and to that address exactly as a normal request "
              "would send it (path and query included). No cookies and no site "
              "credentials are attached (credentials_mode is kOmit) and there is "
              "no request body. If this profile already holds proxy "
              "authentication for the configured proxy, the network stack may "
              "still present it to that proxy, exactly as it would for browsing. "
              "The response body is read up to 64 KiB, and is neither shown nor "
              "stored: only the HTTP status and the network result are reported."
            destination: OTHER
            destination_other:
              "The address the user typed, reached through the proxy this "
              "profile is configured to use."
            internal {
      contacts{email : "xinquan568@users.noreply.github.com"}
            }
            # The user-entered address is the data this request carries, and it
            # can be as sensitive as anything they browse to. CREDENTIALS is
            # listed too because the network stack may present this profile's
            # existing proxy authentication to the configured proxy, exactly as
            # it would for browsing.
            user_data {
              type: SENSITIVE_URL
              type: CREDENTIALS
            }
            last_reviewed: "2026-09-21"
  }
          policy {
            cookies_allowed: NO
            setting:
              "This request only happens on an explicit button press in "
              "Settings > System, and the whole section is behind the "
              "RoamuxProxyConfig feature flag, enabled by default."
            policy_exception_justification:
              "Not implemented: the request happens only on an explicit button "
              "press, carries no body and no site credentials, and goes only to "
              "the address the user typed. The ProxyMode, ProxyServer and "
              "ProxyPacUrl policies already govern the proxy it is sent through, "
              "and disabling RoamuxProxyConfig removes the section."
          })anno"));
    loader_->SetTimeoutDuration(g_diagnostics_deadline);
    // Non-2xx bodies are results, not errors to swallow.
    loader_->SetAllowHttpErrorResults(true);
    // The status is captured the moment headers arrive, so an observed
    // 407 survives a later cancellation, timeout or tunnel failure.
    loader_->SetOnResponseStartedCallback(base::BindOnce(
        &DiagnosticsRun::OnResponseStarted, base::Unretained(this)));
    loader_->SetOnRedirectCallback(base::BindRepeating(
        &DiagnosticsRun::OnRedirect, base::Unretained(this)));
    loader_->DownloadToString(factory.get(),
                              base::BindOnce(&DiagnosticsRun::OnRequestComplete,
                                             base::Unretained(this)),
                              kMaxBodyBytes);
  }

  // network::mojom::ProxyLookupClient:
  void OnProxyLookupComplete(
      int32_t net_error,
      const std::optional<net::ProxyInfo>& proxy_info) override {
    lookup_completed_ = true;
    receiver_.reset();
    if (!IsTerminal(lookup_)) {
      lookup_ = proxy::ClassifyLookup(net_error, proxy_info);
    }
    MaybeFinishNormally();
  }

  void OnLookupDisconnected() {
    if (lookup_completed_) {
      return;
    }
    lookup_completed_ = true;
    if (!IsTerminal(lookup_)) {
      lookup_ = proxy::ClassifyLookup(net::ERR_ABORTED, std::nullopt);
    }
    MaybeFinishNormally();
  }

  void OnResponseStarted(const GURL& final_url,
                         const network::mojom::URLResponseHead& head) {
    if (!head.headers) {
      DVLOG(1) << "Roamux proxy test response missing headers";
      return;
    }
    status_ = head.headers->response_code();
    // A 407 becomes TERMINAL here, not merely recorded: Finalize may only fill
    // non-terminal readouts, so this is what makes an observed proxy-auth
    // challenge survive a later Stop, deadline or tunnel failure — which is the
    // one observation roam-324 forbids losing. Nothing else needs the body.
    if (*status_ == 407 && !IsTerminal(request_)) {
      request_ = proxy::ClassifyTestRequest(net::OK, status_, GURL());
      MaybeFinishNormally();
    }
  }

  void OnRedirect(const GURL& url_before_redirect,
                  const net::RedirectInfo& redirect_info,
                  const network::mojom::URLResponseHead& response_head,
                  std::vector<std::string>* to_be_removed_headers) {
    if (response_head.headers) {
      status_ = response_head.headers->response_code();
    }
    // Write the outcome BEFORE dropping the loader: destroying it suppresses
    // its own completion callback, and a follow under kError would come back as
    // a bare ERR_FAILED with the target lost.
    if (!IsTerminal(request_)) {
      request_ =
          proxy::ClassifyTestRequest(net::OK, status_, redirect_info.new_url);
    }
    loader_.reset();
    MaybeFinishNormally();
  }

  void OnRequestComplete(std::optional<std::string> body) {
    int net_error = loader_ ? loader_->NetError() : net::ERR_FAILED;
    if (loader_ && loader_->ResponseInfo() &&
        loader_->ResponseInfo()->headers) {
      status_ = loader_->ResponseInfo()->headers->response_code();
    }
    if (!IsTerminal(request_)) {
      request_ = proxy::ClassifyTestRequest(net_error, status_, GURL());
    }
    MaybeFinishNormally();
  }

  // The ordinary end: both readouts terminal. Forced ends go through Finalize
  // with their own cause and are the only thing that invents a state.
  void MaybeFinishNormally() {
    if (IsTerminal(lookup_) && IsTerminal(request_)) {
      Finalize(Cause::kComplete);
    }
  }

  static constexpr size_t kMaxBodyBytes = 64 * 1024;

  const int run_id_;
  const GURL url_;
  const int generation_at_start_;
  const net::IsolationInfo isolation_info_;
  base::OnceCallback<void(base::DictValue)> done_;

  proxy::ReadoutResult lookup_;
  proxy::ReadoutResult request_;
  std::optional<int> status_;
  bool lookup_completed_ = false;

  mojo::Receiver<network::mojom::ProxyLookupClient> receiver_{this};
  std::unique_ptr<network::SimpleURLLoader> loader_;
  base::OneShotTimer deadline_;
  base::WeakPtrFactory<DiagnosticsRun> weak_factory_{this};
};

RoamuxProxyHandler::RoamuxProxyHandler(Profile* profile) : profile_(profile) {}
RoamuxProxyHandler::~RoamuxProxyHandler() = default;

void RoamuxProxyHandler::RegisterMessages() {
  // SettingsUI constructs the handler even when the section is hidden.
  if (!base::FeatureList::IsEnabled(features::kRoamuxProxyConfig)) {
    return;
  }
  web_ui()->RegisterMessageCallback(
      "roamuxProxyGetState",
      base::BindRepeating(&RoamuxProxyHandler::HandleGetState,
                          base::Unretained(this)));
  web_ui()->RegisterMessageCallback(
      "roamuxProxySet", base::BindRepeating(&RoamuxProxyHandler::HandleSet,
                                            base::Unretained(this)));
  web_ui()->RegisterMessageCallback(
      "roamuxProxyReset", base::BindRepeating(&RoamuxProxyHandler::HandleReset,
                                              base::Unretained(this)));
  web_ui()->RegisterMessageCallback(
      "roamuxProxySetWebRtc",
      base::BindRepeating(&RoamuxProxyHandler::HandleSetWebRtc,
                          base::Unretained(this)));
  web_ui()->RegisterMessageCallback(
      "roamuxProxyRunDiagnostics",
      base::BindRepeating(&RoamuxProxyHandler::HandleRunDiagnostics,
                          base::Unretained(this)));
  web_ui()->RegisterMessageCallback(
      "roamuxProxyCancelDiagnostics",
      base::BindRepeating(&RoamuxProxyHandler::HandleCancelDiagnostics,
                          base::Unretained(this)));
}

void RoamuxProxyHandler::OnJavascriptAllowed() {
  // Attribution has to stay live: the base value and the override rules can
  // change under the open page, and so can the prefs that decide whether those
  // rules are eligible at all.
  pref_change_registrar_.Init(profile_->GetPrefs());
  // WebRTC changes neither invalidate diagnostics nor reset the proxy form.
  pref_change_registrar_.Add(
      ::prefs::kWebRTCIPHandlingPolicy,
      base::BindRepeating(&RoamuxProxyHandler::OnWebRtcPrefChanged,
                          base::Unretained(this)));
  const char* const watched[] = {
      proxy_config::prefs::kProxy,
      proxy_config::prefs::kProxyOverrideRules,
      proxy_config::prefs::kEnableProxyOverrideRulesForAllUsers,
      proxy_config::prefs::kProxyOverrideRulesScope,
  };
  for (const char* pref : watched) {
    if (profile_->GetPrefs()->FindPreference(pref)) {
      pref_change_registrar_.Add(
          pref, base::BindRepeating(&RoamuxProxyHandler::OnProxyPrefsChanged,
                                    base::Unretained(this)));
    }
  }
  // M159 evaluates override-rule affiliation/device-management live via
  // PolicyService rather than a pref, so observe provider updates too (mirroring
  // upstream PrefProxyConfigTrackerImpl).
  if (auto* connector = profile_->GetProfilePolicyConnector();
      connector && connector->policy_service()) {
    policy_service_observation_.Observe(connector->policy_service());
  }
}

void RoamuxProxyHandler::OnJavascriptDisallowed() {
  policy_service_observation_.Reset();
  pref_change_registrar_.RemoveAll();
  // A completion delivered after this point would CHECK inside
  // CallJavascriptFunction, so the run is torn down and delivers nothing.
  run_.reset();
}

void RoamuxProxyHandler::OnProviderUpdatePropagated(
    policy::ConfigurationPolicyProvider* provider) {
  OnProxyPrefsChanged();
}

base::DictValue RoamuxProxyHandler::GetStateForTesting() {
  return BuildState();
}
base::DictValue RoamuxProxyHandler::SetForTesting(
    const base::DictValue& fields) {
  return Commit(fields);
}
base::DictValue RoamuxProxyHandler::ResetForTesting() {
  return ResetToSystem();
}

void RoamuxProxyHandler::StartRun(
    int run_id,
    const std::string& url,
    base::OnceCallback<void(base::DictValue)> done) {
  // A new run replaces any previous one; an in-flight predecessor delivers
  // nothing (its `done_` and our `deliver_` are both dropped), which is what
  // the page's own generation enforces on its side too.
  run_.reset();
  deliver_.Reset();

  const proxy::TestUrlOutcome validated = proxy::ValidateTestUrl(url);
  if (!validated.ok) {
    base::DictValue failed;
    failed.Set("runId", run_id);
    failed.Set("url", url);
    failed.Set("freshness", "fresh_unknown");
    for (const char* key : {"lookup", "request"}) {
      base::DictValue readout;
      readout.Set("state", "failed");
      readout.Set("reason", validated.reason);
      readout.Set("detail", std::string());
      failed.Set(key, std::move(readout));
    }
    std::move(done).Run(std::move(failed));
    return;
  }

  content::StoragePartition* partition = profile_->GetDefaultStoragePartition();
  deliver_ = std::move(done);
  run_ = std::make_unique<DiagnosticsRun>(
      run_id, validated.url, config_generation_,
      base::BindOnce(&RoamuxProxyHandler::OnRunFinished,
                     weak_factory_.GetWeakPtr()));
  last_lookup_nak_ = run_->isolation_info().network_anonymization_key();
  run_->Start(partition->GetNetworkContext(),
              partition->GetURLLoaderFactoryForBrowserProcess());
}

void RoamuxProxyHandler::CancelRun(int run_id) {
  if (!run_ || run_->run_id() != run_id) {
    return;
  }
  run_->Finalize(DiagnosticsRun::Cause::kStopped);
}

void RoamuxProxyHandler::OnRunFinished(base::DictValue result) {
  // Freshness is a statement about what WE know, not about which configuration
  // the network service used — it hands back no identity for that. A generation
  // that moved since the run started means the answer is about a configuration
  // that is no longer the one on screen.
  const bool obsolete =
      !run_ || run_->generation_at_start() != config_generation_;
  result.Set("freshness", obsolete ? "obsolete" : "fresh_unknown");
  // Deliberately NOT resetting `run_` here: this is called from inside the
  // run's own Finalize, and the settled run is what a later pref change marks
  // stale.
  base::OnceCallback<void(base::DictValue)> done = std::move(deliver_);
  if (done) {
    std::move(done).Run(std::move(result));
  }
}

void RoamuxProxyHandler::RunDiagnosticsForTesting(
    int run_id,
    const std::string& url,
    base::OnceCallback<void(base::DictValue)> done) {
  StartRun(run_id, url, std::move(done));
}

void RoamuxProxyHandler::CancelDiagnosticsForTesting(int run_id) {
  CancelRun(run_id);
}

bool RoamuxProxyHandler::HasResponseHeadersForTesting() const {
  return run_ && run_->has_response_headers();
}

// static
base::AutoReset<base::TimeDelta>
RoamuxProxyHandler::SetDiagnosticsDeadlineForTesting(base::TimeDelta deadline) {
  return base::AutoReset(&g_diagnostics_deadline, deadline);
}

int RoamuxProxyHandler::ConfigGenerationForTesting() const {
  return config_generation_;
}

std::string RoamuxProxyHandler::LookupStateForTesting() const {
  return run_ ? run_->lookup_state_token() : std::string("idle");
}

std::optional<net::NetworkAnonymizationKey>
RoamuxProxyHandler::LastLookupNakForTesting() const {
  return last_lookup_nak_;
}

void RoamuxProxyHandler::HandleRunDiagnostics(const base::ListValue& args) {
  AllowJavascript();
  if (args.size() < 3u || !args[0].is_string() || !args[1].is_int() ||
      !args[2].is_string()) {
    DVLOG(1) << "Roamux invalid proxy diagnostics arguments";
    return;
  }
  base::Value callback_id = args[0].Clone();
  StartRun(args[1].GetInt(), args[2].GetString(),
           base::BindOnce(
               [](base::WeakPtr<RoamuxProxyHandler> handler,
                  base::Value callback_id, base::DictValue result) {
                 if (handler && handler->IsJavascriptAllowed()) {
                   handler->ResolveJavascriptCallback(callback_id,
                                                      std::move(result));
                 }
               },
               weak_factory_.GetWeakPtr(), std::move(callback_id)));
}

void RoamuxProxyHandler::HandleCancelDiagnostics(const base::ListValue& args) {
  AllowJavascript();
  if (args.empty() || !args[0].is_int()) {
    DVLOG(1) << "Roamux invalid proxy diagnostics cancellation arguments";
    return;
  }
  CancelRun(args[0].GetInt());
}

void RoamuxProxyHandler::HandleGetState(const base::ListValue& args) {
  AllowJavascript();
  if (args.empty() || !args[0].is_string()) {
    DVLOG(1) << "Roamux invalid proxy state request";
    return;
  }
  ResolveJavascriptCallback(args[0], BuildState());
}

void RoamuxProxyHandler::HandleSet(const base::ListValue& args) {
  AllowJavascript();
  if (args.empty() || !args[0].is_string()) {
    DVLOG(1) << "Roamux invalid proxy settings callback";
    return;
  }
  // A malformed payload still gets an answer: leaving the page's promise
  // pending would strand the section with no error and no state.
  if (args.size() < 2u || !args[1].is_dict()) {
    ResolveJavascriptCallback(args[0], Error("mode", "mode"));
    DVLOG(1) << "Roamux invalid proxy settings payload";
    return;
  }
  ResolveJavascriptCallback(args[0], Commit(args[1].GetDict()));
}

void RoamuxProxyHandler::HandleReset(const base::ListValue& args) {
  AllowJavascript();
  if (args.empty() || !args[0].is_string()) {
    DVLOG(1) << "Roamux invalid proxy reset request";
    return;
  }
  ResolveJavascriptCallback(args[0], ResetToSystem());
}

void RoamuxProxyHandler::HandleSetWebRtc(const base::ListValue& args) {
  AllowJavascript();
  if (args.empty() || !args[0].is_string()) {
    DVLOG(1) << "Roamux invalid WebRTC settings request";
    return;
  }
  if (args.size() == 2u && args[1].is_bool() && !profile_->IsOffTheRecord()) {
    proxy::SetWebRtcUdpRestriction(*profile_->GetPrefs(), args[1].GetBool());
  }
  // Return the winner even if control changed while the message was in flight.
  ResolveJavascriptCallback(args[0], WebRtcState());
}

base::DictValue RoamuxProxyHandler::WebRtcState() const {
  const auto* pref =
      profile_->GetPrefs()->FindPreference(::prefs::kWebRTCIPHandlingPolicy);
  std::string owner = "default";
  if (pref->IsManaged() || pref->IsManagedByCustodian()) {
    owner = "policy";
  } else if (pref->IsExtensionControlled()) {
    owner = "extension";
  } else if (!pref->IsUserModifiable()) {
    owner = "command_line";
  } else if (pref->IsUserControlled()) {
    owner = "user";
  } else if (pref->IsRecommended()) {
    owner = "recommended";
  }

  base::DictValue state;
  state.Set("owner", owner);
  state.Set("enabled", pref->GetValue()->GetString() ==
                           blink::kWebRTCIPHandlingDisableNonProxiedUdp);
  state.Set("canEdit", pref->IsUserModifiable() && !profile_->IsOffTheRecord());
  return state;
}

void RoamuxProxyHandler::OnWebRtcPrefChanged() {
  if (IsJavascriptAllowed()) {
    FireWebUIListener("roamux-proxy-webrtc-changed", WebRtcState());
  }
}

base::DictValue RoamuxProxyHandler::BuildState() {
  PrefService* prefs = profile_->GetPrefs();
  const PrefService::Preference* pref =
      prefs->FindPreference(proxy_config::prefs::kProxy);
  const ProxyConfigDictionary dict(pref->GetValue()->GetDict().Clone());

  base::DictValue state;
  state.Set("webRtc", WebRtcState());
  ProxyPrefs::ProxyMode mode = ProxyPrefs::MODE_SYSTEM;
  dict.GetMode(&mode);
  state.Set("mode", ModeToken(mode));

  std::string servers;
  if (dict.GetProxyServer(&servers) && !servers.empty()) {
    const net::ProxyServer server =
        net::ProxyUriToProxyServer(servers, net::ProxyServer::SCHEME_HTTP);
    if (server.is_valid()) {
      state.Set(
          "scheme",
          server.scheme() == net::ProxyServer::SCHEME_HTTPS
              ? "https"
              : (server.scheme() == net::ProxyServer::SCHEME_SOCKS5 ? "socks5"
                                                                    : "http"));
      state.Set("host", server.GetHost());
      state.Set("port", base::NumberToString(server.GetPort()));
    }
  }
  std::string bypass;
  if (dict.GetBypassList(&bypass)) {
    state.Set("bypassList", bypass);
  }
  std::string pac_url;
  if (dict.GetPacUrl(&pac_url)) {
    state.Set("pacUrl", pac_url);
  }
  // Report the value the network layer will act on, not the presence of the
  // key: ProxyConfigDictionary::GetPacMandatory() (and the conversion to
  // net::ProxyConfig) treat an absent key as false, so an existing PAC
  // configuration without it permits fallback and must not be shown as
  // blocking. (Creating a new PAC configuration still defaults to mandatory —
  // that default lives in the page, not here.)
  if (mode == ProxyPrefs::MODE_PAC_SCRIPT) {
    bool pac_mandatory = false;
    dict.GetPacMandatory(&pac_mandatory);
    state.Set("pacMandatory", pac_mandatory);
  }

  // Who actually controls the BASE configuration. Order matters: the layers
  // above us win, a recommended value that no user value shadows is upstream's
  // CONFIG_FALLBACK case, and our own claim is a user-set value in a mode other
  // than system.
  std::string base_owner = kModeSystem;
  std::string controller_name;
  if (pref->IsManaged()) {
    base_owner = "policy";
  } else if (pref->IsExtensionControlled()) {
    base_owner = "extension";
    ExtensionPrefValueMap* map =
        ExtensionPrefValueMapFactory::GetForBrowserContext(profile_);
    const std::string extension_id =
        map ? map->GetExtensionControllingPref(proxy_config::prefs::kProxy)
            : std::string();
    if (!extension_id.empty()) {
      extensions::ExtensionRegistry* registry =
          extensions::ExtensionRegistry::Get(profile_);
      const extensions::Extension* extension =
          registry ? registry->enabled_extensions().GetByID(extension_id)
                   : nullptr;
      controller_name = extension ? extension->name() : extension_id;
    }
    if (profile_->IsOffTheRecord()) {
      // The regular profile is what the map answers for, so say so rather than
      // implying we resolved the incognito layer.
      state.Set("extensionScope", "regular_profile");
    }
  } else if (!pref->IsUserModifiable()) {
    // Something above the user layer that is neither policy nor an extension —
    // in practice the --proxy-server command line, which lands in the
    // command-line pref store. Saying "this Mac's settings" here would be a
    // plain lie, and "an extension" (the old fallback) a different one.
    base_owner = "command_line";
  } else if (!pref->HasUserSetting() && pref->GetRecommendedValue()) {
    base_owner = "recommended";
  } else if (pref->HasUserSetting() && mode != ProxyPrefs::MODE_SYSTEM) {
    base_owner = "roamux";
  }
  state.Set("baseOwner", base_owner);
  state.Set("controllerName", controller_name);

  // Override rules: configured is not the same as in effect. Whether any rule
  // is actually applied depends on the engine's feature, the policy-affiliation
  // rules, and each rule's schema ("DestinationMatchers"/"ProxyList"/optional
  // "Conditions") — so ask the engine's own reader rather than re-implementing
  // its parser here, which is the only way this cannot drift from it.
  state.Set("overrideRulesConfigured",
            !prefs->GetList(proxy_config::prefs::kProxyOverrideRules).empty());
  net::ProxyConfigWithAnnotation engine_config;
  policy::PolicyService* policy_service =
      profile_->GetProfilePolicyConnector()
          ? profile_->GetProfilePolicyConnector()->policy_service()
          : nullptr;
  PrefProxyConfigTrackerImpl::ReadPrefConfig(prefs, &engine_config,
                                             policy_service);
  state.Set("overrideRulesActive",
            !engine_config.value().proxy_override_rules().empty());
  const PrefService::Preference* rules_pref =
      prefs->FindPreference(proxy_config::prefs::kProxyOverrideRules);
  state.Set(
      "overrideRulesOwner",
      rules_pref && rules_pref->IsManaged()
          ? "policy"
          : (rules_pref && rules_pref->IsExtensionControlled() ? "extension"
                                                               : "user"));

  state.Set("canEdit", pref->IsUserModifiable() && !profile_->IsOffTheRecord());
  // Design §7: Reset stays reachable in a regular profile even when a layer
  // above us controls routing (it removes OUR value); with nothing set it is
  // simply a no-op.
  state.Set("canReset", !profile_->IsOffTheRecord());
  state.Set("hasOurValue", pref->HasUserSetting());
  return state;
}

base::DictValue RoamuxProxyHandler::Commit(const base::DictValue& fields) {
  // Guards live here, not in the page: the testing seams and the message paths
  // share this implementation, so neither can skip them.
  if (profile_->IsOffTheRecord()) {
    DVLOG(1) << "Roamux proxy settings unavailable for this profile";
    return Error("mode", "incognito");
  }
  PrefService* prefs = profile_->GetPrefs();
  const PrefService::Preference* pref =
      prefs->FindPreference(proxy_config::prefs::kProxy);
  if (!pref->IsUserModifiable()) {
    DVLOG(1) << "Roamux proxy preference is externally controlled";
    return Error("mode", pref->IsManaged() ? "policy"
                                           : (pref->IsExtensionControlled()
                                                  ? "extension"
                                                  : "command_line"));
  }

  const std::optional<proxy::Input> input = ToInput(fields);
  if (!input.has_value()) {
    return Error("mode", "mode");
  }
  proxy::Outcome outcome = proxy::Build(*input);
  if (!outcome.ok) {
    DVLOG(1) << "Roamux proxy configuration failed validation";
    return Error(outcome.field, outcome.reason);
  }
  if (outcome.clear_pref) {
    proxy::ResetProxyToSystem(*prefs);
  } else {
    proxy::WriteProxyConfig(*prefs, std::move(*outcome.dict));
  }
  return base::DictValue();
}

base::DictValue RoamuxProxyHandler::ResetToSystem() {
  if (profile_->IsOffTheRecord()) {
    DVLOG(1) << "Roamux proxy reset unavailable for this profile";
    return Error("mode", "incognito");
  }
  // Reset stays available even when a layer above us controls routing: it
  // removes OUR value, and the state then reports whatever still controls it.
  proxy::ResetProxyToSystem(*profile_->GetPrefs());
  return base::DictValue();
}

void RoamuxProxyHandler::OnProxyPrefsChanged() {
  // Any watched change can move what a lookup would answer, so every displayed
  // or in-flight result becomes obsolete from here on.
  ++config_generation_;
  if (IsJavascriptAllowed() && run_) {
    FireWebUIListener("roamux-proxy-diagnostics-stale",
                      base::Value(run_->run_id()));
  }
  if (IsJavascriptAllowed()) {
    FireWebUIListener("roamux-proxy-state-changed", BuildState());
  }
}

}  // namespace roamux
