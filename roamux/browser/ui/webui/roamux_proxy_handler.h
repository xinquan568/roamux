// SPDX-License-Identifier: Apache-2.0
// roam-323: the browser-side seam for the Settings > System per-profile proxy
// section. All validation is C++-side (roamux/browser/proxy) and every mutation
// is re-checked here, so the page can only submit raw fields — it can neither
// bypass a guard nor write a partial dictionary. Registered at the settings
// handler registration point by patch 0076, the §12.2-declared additive roamux
// WebUI handler (the roam-13 shortcuts-handler precedent).

#ifndef ROAMUX_BROWSER_UI_WEBUI_ROAMUX_PROXY_HANDLER_H_
#define ROAMUX_BROWSER_UI_WEBUI_ROAMUX_PROXY_HANDLER_H_

#include <memory>
#include <optional>
#include <string>

#include "base/auto_reset.h"
#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/scoped_observation.h"
#include "base/time/time.h"
#include "base/values.h"
#include "chrome/browser/ui/webui/settings/settings_page_ui_handler.h"
#include "components/policy/core/common/policy_service.h"
#include "components/prefs/pref_change_registrar.h"
// std::optional needs the complete type, so this cannot be a forward
// declaration.
#include "net/base/network_anonymization_key.h"

class Profile;

namespace roamux {

class RoamuxProxyHandler : public settings::SettingsPageUIHandler,
                           public policy::PolicyService::ProviderUpdateObserver {
 public:
  explicit RoamuxProxyHandler(Profile* profile);
  RoamuxProxyHandler(const RoamuxProxyHandler&) = delete;
  RoamuxProxyHandler& operator=(const RoamuxProxyHandler&) = delete;
  ~RoamuxProxyHandler() override;

  // SettingsPageUIHandler:
  void RegisterMessages() override;
  void OnJavascriptAllowed() override;
  void OnJavascriptDisallowed() override;

  // Testing seams — they call the same guarded implementations as the message
  // paths.
  base::DictValue GetStateForTesting();
  [[nodiscard]] base::DictValue SetForTesting(const base::DictValue& fields);
  [[nodiscard]] base::DictValue ResetForTesting();
  // roam-324: drives a diagnostics run without a page. `done` receives exactly
  // what the page would have been resolved with.
  void RunDiagnosticsForTesting(int run_id,
                                const std::string& url,
                                base::OnceCallback<void(base::DictValue)> done);
  void CancelDiagnosticsForTesting(int run_id);
  bool HasResponseHeadersForTesting() const;
  // Scoped on the UI thread, including handlers created by Settings.
  static base::AutoReset<base::TimeDelta> SetDiagnosticsDeadlineForTesting(
      base::TimeDelta deadline);
  int ConfigGenerationForTesting() const;
  // "idle" when no run exists; otherwise the run's current lookup state, so a
  // test can act at a known point in the sequence instead of sleeping.
  std::string LookupStateForTesting() const;
  // The NAK the run passed to LookUpProxyForURL; the fetch's isolation is
  // observed separately, on the wire (see the browsertest).
  std::optional<net::NetworkAnonymizationKey> LastLookupNakForTesting() const;

 private:
  // roam-324: one run at a time; it owns the lookup, the fetch and the
  // deadline.
  class DiagnosticsRun;

  void HandleGetState(const base::ListValue& args);
  void HandleRunDiagnostics(const base::ListValue& args);
  void HandleCancelDiagnostics(const base::ListValue& args);
  void HandleSet(const base::ListValue& args);
  void HandleReset(const base::ListValue& args);
  void HandleSetWebRtc(const base::ListValue& args);
  base::DictValue WebRtcState() const;
  void OnWebRtcPrefChanged();

  // The state the page renders: the stored configuration plus who actually
  // controls routing.
  base::DictValue BuildState();
  // Returns an empty dict on success, else {field, reason}.
  [[nodiscard]] base::DictValue Commit(const base::DictValue& fields);
  [[nodiscard]] base::DictValue ResetToSystem();
  void OnProxyPrefsChanged();

  // policy::PolicyService::ProviderUpdateObserver:
  void OnProviderUpdatePropagated(
      policy::ConfigurationPolicyProvider* provider) override;

  // roam-324. `StartRun` replaces any run in flight (the older one is finalized
  // as interrupted and its result dropped). `OnRunFinished` is the single place
  // that stamps freshness and settles.
  void StartRun(int run_id,
                const std::string& url,
                base::OnceCallback<void(base::DictValue)> done);
  void CancelRun(int run_id);
  void OnRunFinished(base::DictValue result);

  const raw_ptr<Profile> profile_;
  PrefChangeRegistrar pref_change_registrar_;
  base::ScopedObservation<policy::PolicyService,
                          policy::PolicyService::ProviderUpdateObserver>
      policy_service_observation_{this};
  // Bumped by OnProxyPrefsChanged: a result computed at an older generation is
  // reported obsolete. The network service hands back no configuration
  // identity, so this says what WE know, never which configuration answered.
  int config_generation_ = 0;
  // The run stays alive after it settles: it holds no network resources then,
  // and keeping it is what lets a later pref change mark the DISPLAYED result
  // stale (and stops us destroying the object from inside its own callback).
  std::unique_ptr<DiagnosticsRun> run_;
  base::OnceCallback<void(base::DictValue)> deliver_;
  std::optional<net::NetworkAnonymizationKey> last_lookup_nak_;
  base::WeakPtrFactory<RoamuxProxyHandler> weak_factory_{this};
};

}  // namespace roamux

#endif  // ROAMUX_BROWSER_UI_WEBUI_ROAMUX_PROXY_HANDLER_H_
