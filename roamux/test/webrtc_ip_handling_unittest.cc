// SPDX-License-Identifier: Apache-2.0
#include "roamux/browser/proxy/webrtc_ip_handling.h"

#include "base/values.h"
#include "chrome/common/pref_names.h"
#include "components/prefs/pref_registry_simple.h"
#include "components/prefs/testing_pref_service.h"
#include "roamux/common/roamux_prefs.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/blink/public/common/peerconnection/webrtc_ip_handling_policy.h"

namespace roamux::proxy {
namespace {

using ::prefs::kWebRTCIPHandlingPolicy;

class WebRtcIpHandlingTest : public testing::Test {
 protected:
  WebRtcIpHandlingTest() {
    prefs::RegisterProfilePrefs(service_.registry());
    service_.registry()->RegisterStringPref(kWebRTCIPHandlingPolicy,
                                            blink::kWebRTCIPHandlingDefault);
  }

  TestingPrefServiceSimple service_;
};

TEST_F(WebRtcIpHandlingTest, RestrictsOnlyWebRtcAndRestoresAbsence) {
  ASSERT_FALSE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
  auto expected = service_.GetPreferenceValues(PrefService::INCLUDE_DEFAULTS);
  SetWebRtcUdpRestriction(service_, true);
  expected.SetByDottedPath(kWebRTCIPHandlingPolicy,
                           blink::kWebRTCIPHandlingDisableNonProxiedUdp);
  expected.SetByDottedPath(
      prefs::kWebRtcIpHandlingBackup,
      base::DictValue()
          .Set("owned", true)
          .Set("has_prior", false)
          .Set("written", blink::kWebRTCIPHandlingDisableNonProxiedUdp));
  EXPECT_EQ(expected,
            service_.GetPreferenceValues(PrefService::INCLUDE_DEFAULTS));

  SetWebRtcUdpRestriction(service_, false);
  EXPECT_FALSE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
  EXPECT_FALSE(service_.GetUserPrefValue(prefs::kWebRtcIpHandlingBackup));
}

TEST_F(WebRtcIpHandlingTest, RepeatedRequestsRestoreExactUserString) {
  for (const char* prior : {blink::kWebRTCIPHandlingDefaultPublicInterfaceOnly,
                            blink::kWebRTCIPHandlingDefault, "", "custom"}) {
    service_.SetString(kWebRTCIPHandlingPolicy, prior);
    SetWebRtcUdpRestriction(service_, true);
    SetWebRtcUdpRestriction(service_, true);
    EXPECT_EQ(blink::kWebRTCIPHandlingDisableNonProxiedUdp,
              service_.GetString(kWebRTCIPHandlingPolicy));
    SetWebRtcUdpRestriction(service_, false);
    SetWebRtcUdpRestriction(service_, false);
    const auto* user = service_.GetUserPrefValue(kWebRTCIPHandlingPolicy);
    ASSERT_TRUE(user);
    EXPECT_EQ(prior, user->GetString());
    EXPECT_FALSE(service_.GetUserPrefValue(prefs::kWebRtcIpHandlingBackup));
  }
}

TEST_F(WebRtcIpHandlingTest, PolicyAndExtensionBlockWritesAndPreserveBackup) {
  service_.SetString(kWebRTCIPHandlingPolicy, "original");
  SetWebRtcUdpRestriction(service_, true);
  service_.SetExtensionPref(kWebRTCIPHandlingPolicy,
                            base::Value(blink::kWebRTCIPHandlingDefault));
  SetWebRtcUdpRestriction(service_, false);
  EXPECT_EQ(blink::kWebRTCIPHandlingDefault,
            service_.GetString(kWebRTCIPHandlingPolicy));
  service_.SetManagedPref(kWebRTCIPHandlingPolicy, base::Value("managed"));
  SetWebRtcUdpRestriction(service_, false);
  EXPECT_EQ("managed", service_.GetString(kWebRTCIPHandlingPolicy));
  service_.RemoveManagedPref(kWebRTCIPHandlingPolicy);
  service_.RemoveExtensionPref(kWebRTCIPHandlingPolicy);
  EXPECT_EQ(blink::kWebRTCIPHandlingDisableNonProxiedUdp,
            service_.GetString(kWebRTCIPHandlingPolicy));
  SetWebRtcUdpRestriction(service_, false);
  EXPECT_EQ("original", service_.GetString(kWebRTCIPHandlingPolicy));
}

TEST_F(WebRtcIpHandlingTest, CannotOptInBehindAnotherController) {
  service_.SetManagedPref(kWebRTCIPHandlingPolicy, base::Value("managed"));
  SetWebRtcUdpRestriction(service_, true);
  EXPECT_FALSE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
  EXPECT_FALSE(service_.GetUserPrefValue(prefs::kWebRtcIpHandlingBackup));
  service_.RemoveManagedPref(kWebRTCIPHandlingPolicy);
  service_.SetExtensionPref(kWebRTCIPHandlingPolicy, base::Value("extension"));
  SetWebRtcUdpRestriction(service_, true);
  EXPECT_FALSE(service_.GetUserPrefValue(kWebRTCIPHandlingPolicy));
  EXPECT_FALSE(service_.GetUserPrefValue(prefs::kWebRtcIpHandlingBackup));
}

TEST_F(WebRtcIpHandlingTest, StaleOffLeavesAnotherWritersChoiceIntact) {
  SetWebRtcUdpRestriction(service_, true);
  service_.SetString(kWebRTCIPHandlingPolicy, "newer");
  SetWebRtcUdpRestriction(service_, false);
  EXPECT_EQ("newer", service_.GetString(kWebRTCIPHandlingPolicy));
  EXPECT_FALSE(service_.GetUserPrefValue(prefs::kWebRtcIpHandlingBackup));
}

}  // namespace
}  // namespace roamux::proxy
