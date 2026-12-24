// SPDX-License-Identifier: Apache-2.0
#include "roamux/browser/proxy/proxy_kill_switch.h"

#include <string_view>
#include <utility>

#include "base/feature_list.h"
#include "chrome/common/pref_names.h"
#include "components/prefs/pref_service.h"
#include "components/proxy_config/proxy_config_pref_names.h"
#include "roamux/common/roamux_features.h"
#include "roamux/common/roamux_prefs.h"
#include "third_party/blink/public/common/peerconnection/webrtc_ip_handling_policy.h"

namespace roamux::proxy {
namespace {

struct ManagedPref {
  std::string_view target;
  std::string_view backup;
};

constexpr ManagedPref kRouting{proxy_config::prefs::kProxy,
                               prefs::kProxyConfigBackup};
constexpr ManagedPref kWebRtc{::prefs::kWebRTCIPHandlingPolicy,
                              prefs::kWebRtcIpHandlingBackup};

bool Matches(const base::DictValue& record, const base::Value* current) {
  const auto* written = record.Find("written");
  const auto* previous = record.Find("previous_written");
  return record.FindBool("owned").value_or(false) && current && written &&
         (*current == *written || (previous && *current == *previous));
}

void Write(PrefService& service, ManagedPref pref, base::Value value) {
  const auto* current = service.GetUserPrefValue(pref.target);
  const auto* old = service.GetUserPrefValue(pref.backup);
  base::DictValue record;
  if (old && Matches(old->GetDict(), current)) {
    record = old->GetDict().Clone();
    // Even after an interrupted edit, keep the value actually on disk as
    // the other possible match for the next interrupted edit.
    record.Set("previous_written", current->Clone());
  } else {
    // A mismatch means another writer took over. This starts a new period
    // of ownership. Never snapshot an effective policy or extension value.
    record.Set("owned", true);
    record.Set("has_prior", current != nullptr);
    if (current) {
      record.Set("prior", current->Clone());
    }
  }
  record.Set("written", value.Clone());
  service.SetDict(pref.backup, std::move(record));
  service.Set(pref.target, std::move(value));
}

void Restore(PrefService& service, ManagedPref pref) {
  const auto* backup = service.GetUserPrefValue(pref.backup);
  if (!backup) {
    return;
  }
  const auto& record = backup->GetDict();
  const auto* current = service.GetUserPrefValue(pref.target);
  if (Matches(record, current)) {
    const auto has_prior = record.FindBool("has_prior");
    const auto* prior = record.Find("prior");
    // Ignore incomplete or ill-typed records. An absent user setting must
    // be restored by clearing it, even while another layer wins.
    if (has_prior == true && prior && prior->type() == current->type()) {
      service.Set(pref.target, *prior);
    } else if (has_prior == false && !prior) {
      service.ClearPref(pref.target);
    }
  } else if (pref.backup == kWebRtc.backup && !record.contains("owned") &&
             current && current->GetString() ==
                            blink::kWebRTCIPHandlingDisableNonProxiedUdp) {
    // roam-325 stored only the previous string or an explicit absence.
    if (const auto* previous = record.FindString("previous")) {
      service.SetString(pref.target, *previous);
    } else if (record.FindBool("absent").value_or(false)) {
      service.ClearPref(pref.target);
    }
  }
  // Last, so a crash during restore leaves an idempotent retry.
  service.ClearPref(pref.backup);
}

}  // namespace

void WriteProxyConfig(PrefService& service, base::DictValue config) {
  Write(service, kRouting, base::Value(std::move(config)));
}

void ResetProxyToSystem(PrefService& service) {
  // System relinquishes ownership. A crash between these clears leaves
  // no user value that could match the outstanding proxy record.
  service.ClearPref(kRouting.target);
  service.ClearPref(kRouting.backup);
}

void WriteWebRtcRestriction(PrefService& service) {
  Write(service, kWebRtc,
        base::Value(blink::kWebRTCIPHandlingDisableNonProxiedUdp));
}

void ReleaseWebRtcRestriction(PrefService& service) {
  if (service.GetUserPrefValue(kWebRtc.backup)) {
    Restore(service, kWebRtc);
    return;
  }
  // The user can also explicitly turn off a pre-existing restriction.
  const auto* current = service.GetUserPrefValue(kWebRtc.target);
  if (current && current->GetString() ==
                     blink::kWebRTCIPHandlingDisableNonProxiedUdp) {
    service.ClearPref(kWebRtc.target);
  }
}

void RestoreIfFlagDisabled(PrefService* service) {
  if (base::FeatureList::IsEnabled(features::kRoamuxProxyConfig)) {
    return;
  }
  Restore(*service, kRouting);
  Restore(*service, kWebRtc);
}

}  // namespace roamux::proxy
