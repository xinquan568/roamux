// SPDX-License-Identifier: Apache-2.0
#include "roamux/browser/proxy/proxy_kill_switch.h"

#include "base/feature_list.h"
#include "base/test/bind.h"
#include "base/test/scoped_feature_list.h"
#include "base/values.h"
#include "chrome/common/pref_names.h"
#include "components/prefs/pref_change_registrar.h"
#include "components/prefs/pref_registry_simple.h"
#include "components/prefs/testing_pref_service.h"
#include "components/proxy_config/pref_proxy_config_tracker_impl.h"
#include "components/proxy_config/proxy_config_dictionary.h"
#include "components/proxy_config/proxy_config_pref_names.h"
#include "roamux/browser/proxy/webrtc_ip_handling.h"
#include "roamux/common/roamux_features.h"
#include "roamux/common/roamux_prefs.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/blink/public/common/peerconnection/webrtc_ip_handling_policy.h"

namespace roamux::proxy {
namespace {

using ::prefs::kWebRTCIPHandlingPolicy;
using proxy_config::prefs::kProxy;

void RegisterPrefs(TestingPrefServiceSimple& service) {
  prefs::RegisterProfilePrefs(service.registry());
  PrefProxyConfigTrackerImpl::RegisterProfilePrefs(service.registry());
  service.registry()->RegisterStringPref(kWebRTCIPHandlingPolicy,
                                         blink::kWebRTCIPHandlingDefault);
}

base::DictValue ManualProxy() {
  return ProxyConfigDictionary::CreateFixedServers("proxy.example:3128",
                                                   "*.example");
}

class ProxyKillSwitchTest : public testing::Test {
 protected:
  ProxyKillSwitchTest() {
    RegisterPrefs(service_);
    features_.InitAndEnableFeature(features::kRoamuxProxyConfig);
  }

  void DisableAndRestore(PrefService& service) {
    base::test::ScopedFeatureList disabled;
    disabled.InitAndDisableFeature(features::kRoamuxProxyConfig);
    RestoreIfFlagDisabled(&service);
    EXPECT_FALSE(service.GetUserPrefValue(prefs::kProxyConfigBackup));
    EXPECT_FALSE(service.GetUserPrefValue(prefs::kWebRtcIpHandlingBackup));
  }

  base::test::ScopedFeatureList features_;
  TestingPrefServiceSimple service_;
};

TEST_F(ProxyKillSwitchTest, ShipsEnabledWithSystemRouting) {
  EXPECT_EQ(base::FEATURE_ENABLED_BY_DEFAULT,
            features::kRoamuxProxyConfig.GetDefaultState());
  EXPECT_EQ(ProxyConfigDictionary::CreateSystem(), service_.GetDict(kProxy));
  EXPECT_FALSE(service_.GetUserPrefValue(kProxy));
  EXPECT_FALSE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
}

TEST_F(ProxyKillSwitchTest, EnabledKeepsBothWritesDisabledRestoresAbsence) {
  WriteProxyConfig(service_, ManualProxy());
  SetWebRtcUdpRestriction(service_, true);
  RestoreIfFlagDisabled(&service_);
  EXPECT_EQ(ManualProxy(), service_.GetDict(kProxy));
  EXPECT_EQ(blink::kWebRTCIPHandlingDisableNonProxiedUdp,
            service_.GetString(kWebRTCIPHandlingPolicy));

  DisableAndRestore(service_);
  EXPECT_FALSE(service_.GetUserPrefValue(kProxy));
  EXPECT_FALSE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
  EXPECT_EQ(ProxyConfigDictionary::CreateSystem(), service_.GetDict(kProxy));
}

TEST_F(ProxyKillSwitchTest, RestoresExactOriginalValuesAfterMultipleWrites) {
  auto prior = ManualProxy();
  prior.Set("extra", base::DictValue().Set("keep", true));
  service_.SetDict(kProxy, prior.Clone());
  service_.SetString(kWebRTCIPHandlingPolicy, "");
  WriteProxyConfig(service_, ProxyConfigDictionary::CreateDirect());
  WriteProxyConfig(service_, ManualProxy());
  SetWebRtcUdpRestriction(service_, true);
  SetWebRtcUdpRestriction(service_, true);

  DisableAndRestore(service_);
  ASSERT_TRUE(service_.GetUserPrefValue(kProxy));
  EXPECT_EQ(prior, service_.GetUserPrefValue(kProxy)->GetDict());
  ASSERT_TRUE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
  EXPECT_EQ("", service_.GetUserPrefValue(kWebRTCIPHandlingPolicy)->GetString());
}

TEST_F(ProxyKillSwitchTest, PreservesInterveningEditsAndDropsOwnership) {
  WriteProxyConfig(service_, ManualProxy());
  WriteProxyConfig(service_, ProxyConfigDictionary::CreateDirect());
  SetWebRtcUdpRestriction(service_, true);
  service_.SetDict(kProxy, ProxyConfigDictionary::CreateSystem());
  service_.SetString(kWebRTCIPHandlingPolicy, "changed");

  DisableAndRestore(service_);
  ASSERT_TRUE(service_.GetUserPrefValue(kProxy));
  EXPECT_EQ(ProxyConfigDictionary::CreateSystem(), service_.GetDict(kProxy));
  EXPECT_EQ("changed", service_.GetString(kWebRTCIPHandlingPolicy));
}

TEST_F(ProxyKillSwitchTest, ExplicitSystemForgetsPriorProxyOnly) {
  service_.SetDict(kProxy, ManualProxy());
  WriteProxyConfig(service_, ProxyConfigDictionary::CreateDirect());
  SetWebRtcUdpRestriction(service_, true);
  ResetProxyToSystem(service_);
  EXPECT_FALSE(service_.GetUserPrefValue(kProxy));
  EXPECT_FALSE(service_.GetUserPrefValue(prefs::kProxyConfigBackup));
  EXPECT_TRUE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
  DisableAndRestore(service_);
  EXPECT_FALSE(service_.GetUserPrefValue(kProxy));
  EXPECT_FALSE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
}

TEST_F(ProxyKillSwitchTest, RestoresRawLayerWhilePolicyWins) {
  service_.SetDict(kProxy, ManualProxy());
  service_.SetManagedPref(kProxy, ProxyConfigDictionary::CreateSystem());
  // Exercise the bookkeeping directly under policy. The UI blocks edits.
  WriteProxyConfig(service_, ProxyConfigDictionary::CreateDirect());
  const auto& backup = service_.GetDict(prefs::kProxyConfigBackup);
  ASSERT_TRUE(backup.FindDict("prior"));
  EXPECT_EQ(ManualProxy(), *backup.FindDict("prior"));
  SetWebRtcUdpRestriction(service_, true);
  service_.SetManagedPref(kWebRTCIPHandlingPolicy, base::Value("managed"));

  DisableAndRestore(service_);
  EXPECT_EQ(ProxyConfigDictionary::CreateSystem(), service_.GetDict(kProxy));
  ASSERT_TRUE(service_.GetUserPrefValue(kProxy));
  EXPECT_EQ(ManualProxy(), service_.GetUserPrefValue(kProxy)->GetDict());
  EXPECT_EQ("managed", service_.GetString(kWebRTCIPHandlingPolicy));
  EXPECT_FALSE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
}

TEST_F(ProxyKillSwitchTest, ExtensionDoesNotBecomePriorOrBlockRestore) {
  service_.SetExtensionPref(kProxy, base::Value(ManualProxy()));
  WriteProxyConfig(service_, ProxyConfigDictionary::CreateDirect());
  service_.SetString(kWebRTCIPHandlingPolicy, "original");
  SetWebRtcUdpRestriction(service_, true);
  service_.SetExtensionPref(kWebRTCIPHandlingPolicy, base::Value("extension"));

  DisableAndRestore(service_);
  EXPECT_FALSE(service_.GetUserPrefValue(kProxy));
  EXPECT_EQ(ManualProxy(), service_.GetDict(kProxy));
  ASSERT_TRUE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
  EXPECT_EQ("original",
            service_.GetUserPrefValue(kWebRTCIPHandlingPolicy)->GetString());
  EXPECT_EQ("extension", service_.GetString(kWebRTCIPHandlingPolicy));
}

// Snapshot both user prefs synchronously from the metadata notification.
// Reopening this snapshot simulates a crash before the target mutation.
void Snapshot(PrefService& from, PrefService& to, const char* target,
              const char* backup) {
  if (const auto* value = from.GetUserPrefValue(target)) {
    to.Set(target, *value);
  }
  to.Set(backup, *from.GetUserPrefValue(backup));
}

TEST_F(ProxyKillSwitchTest, CrashBeforeFirstTargetWrite) {
  TestingPrefServiceSimple disk;
  RegisterPrefs(disk);
  service_.SetDict(kProxy, ManualProxy());
  PrefChangeRegistrar observer;
  observer.Init(&service_);
  observer.Add(prefs::kProxyConfigBackup, base::BindLambdaForTesting([&] {
                 Snapshot(service_, disk, kProxy, prefs::kProxyConfigBackup);
               }));
  observer.Add(prefs::kWebRtcIpHandlingBackup, base::BindLambdaForTesting([&] {
                 Snapshot(service_, disk, kWebRTCIPHandlingPolicy,
                          prefs::kWebRtcIpHandlingBackup);
               }));
  WriteProxyConfig(service_, ProxyConfigDictionary::CreateDirect());
  SetWebRtcUdpRestriction(service_, true);
  ASSERT_TRUE(disk.GetUserPrefValue(prefs::kProxyConfigBackup));
  ASSERT_TRUE(disk.GetUserPrefValue(prefs::kWebRtcIpHandlingBackup));
  ASSERT_EQ(ManualProxy(), disk.GetDict(kProxy));
  ASSERT_FALSE(disk.GetUserPrefValue(kWebRTCIPHandlingPolicy));

  DisableAndRestore(disk);
  EXPECT_EQ(ManualProxy(), disk.GetDict(kProxy));
  EXPECT_FALSE(disk.GetUserPrefValue(kWebRTCIPHandlingPolicy));
}

TEST_F(ProxyKillSwitchTest, CrashBeforeSecondTargetWrite) {
  TestingPrefServiceSimple disk;
  RegisterPrefs(disk);
  service_.SetDict(kProxy, ManualProxy());
  WriteProxyConfig(service_, ProxyConfigDictionary::CreateDirect());
  PrefChangeRegistrar observer;
  observer.Init(&service_);
  observer.Add(prefs::kProxyConfigBackup, base::BindLambdaForTesting([&] {
                 Snapshot(service_, disk, kProxy, prefs::kProxyConfigBackup);
               }));
  WriteProxyConfig(service_, ProxyConfigDictionary::CreateSystem());
  const auto& record = disk.GetDict(prefs::kProxyConfigBackup);
  ASSERT_TRUE(record.FindDict("written"));
  EXPECT_EQ(ProxyConfigDictionary::CreateSystem(), *record.FindDict("written"));
  ASSERT_TRUE(record.FindDict("previous_written"));
  EXPECT_EQ(ProxyConfigDictionary::CreateDirect(),
            *record.FindDict("previous_written"));
  ASSERT_EQ(ProxyConfigDictionary::CreateDirect(), disk.GetDict(kProxy));

  DisableAndRestore(disk);
  EXPECT_EQ(ManualProxy(), disk.GetDict(kProxy));
}

TEST_F(ProxyKillSwitchTest, RecognizesLegacyWebRtcBackupOnlyWhileRestricted) {
  service_.SetString(kWebRTCIPHandlingPolicy,
                     blink::kWebRTCIPHandlingDisableNonProxiedUdp);
  service_.SetDict(prefs::kWebRtcIpHandlingBackup,
                   base::DictValue().Set("previous", "original"));
  DisableAndRestore(service_);
  EXPECT_EQ("original", service_.GetString(kWebRTCIPHandlingPolicy));
  service_.SetDict(prefs::kWebRtcIpHandlingBackup,
                   base::DictValue().Set("absent", true));
  DisableAndRestore(service_);
  EXPECT_EQ("original", service_.GetString(kWebRTCIPHandlingPolicy));
}

}  // namespace
}  // namespace roamux::proxy
