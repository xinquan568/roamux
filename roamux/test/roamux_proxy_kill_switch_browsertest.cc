// SPDX-License-Identifier: Apache-2.0
#include <memory>
#include <string>
#include <utility>

#include "base/feature_list.h"
#include "base/files/file_path.h"
#include "base/functional/bind.h"
#include "base/strings/string_number_conversions.h"
#include "base/test/scoped_feature_list.h"
#include "base/test/test_future.h"
#include "base/values.h"
#include "chrome/browser/browser_process.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/profiles/profile_manager.h"
#include "chrome/browser/profiles/profile_test_util.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/common/pref_names.h"
#include "chrome/test/base/ui_test_utils.h"
#include "components/policy/core/browser/browser_policy_connector_base.h"
#include "components/policy/core/common/mock_configuration_policy_provider.h"
#include "components/policy/core/common/policy_map.h"
#include "components/policy/core/common/policy_types.h"
#include "components/policy/policy_constants.h"
#include "components/prefs/pref_service.h"
#include "components/proxy_config/proxy_config_dictionary.h"
#include "components/proxy_config/proxy_config_pref_names.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/test/browser_test.h"
#include "content/public/test/browser_test_utils.h"
#include "content/public/test/test_web_ui.h"
#include "net/dns/mock_host_resolver.h"
#include "net/test/embedded_test_server/embedded_test_server.h"
#include "net/test/embedded_test_server/http_request.h"
#include "net/test/embedded_test_server/http_response.h"
#include "roamux/browser/ui/webui/roamux_proxy_handler.h"
#include "roamux/common/roamux_features.h"
#include "roamux/common/roamux_prefs.h"
#include "roamux/test/support/roamux_browser_test.h"
#include "testing/gmock/include/gmock/gmock.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "third_party/blink/public/common/peerconnection/webrtc_ip_handling_policy.h"

namespace roamux {
namespace {

using ::prefs::kWebRTCIPHandlingPolicy;
using proxy_config::prefs::kProxy;

std::unique_ptr<net::test_server::HttpResponse> ServeMarker(
    const std::string& marker,
    const net::test_server::HttpRequest& request) {
  auto response = std::make_unique<net::test_server::BasicHttpResponse>();
  response->set_content_type("text/plain");
  response->set_content(marker);
  return response;
}

class RoamuxProxyKillSwitchTest : public test::RoamuxBrowserTest {
 public:
  RoamuxProxyKillSwitchTest() {
    // BrowserTestBase forwards this as --disable-features=RoamuxProxyConfig
    // on restart. Appending the switch directly would trip its DCHECK.
    if (GetTestPreCount()) {
      features_.InitAndEnableFeature(features::kRoamuxProxyConfig);
    } else {
      features_.InitAndDisableFeature(features::kRoamuxProxyConfig);
    }
  }

 protected:
  void SetUpOnMainThread() override {
    test::RoamuxBrowserTest::SetUpOnMainThread();
    host_resolver()->AddRule("origin.example", "127.0.0.1");
    origin_.RegisterRequestHandler(
        base::BindRepeating(&ServeMarker, std::string("origin")));
    ASSERT_TRUE(origin_.Start());
  }

  base::FilePath SecondPath() {
    return g_browser_process->profile_manager()->user_data_dir().AppendASCII(
        "roamux-proxy-later");
  }

  void Configure(Profile* profile) {
    ASSERT_TRUE(base::FeatureList::IsEnabled(features::kRoamuxProxyConfig));
    PrefService* service = profile->GetPrefs();
    // Distinct from absent prefs so a missing PRE_ profile cannot pass.
    service->SetDict(kProxy, ProxyConfigDictionary::CreateDirect());
    service->SetString(kWebRTCIPHandlingPolicy,
                       blink::kWebRTCIPHandlingDefaultPublicInterfaceOnly);

    content::TestWebUI ui;
    ui.AddMessageHandler(std::make_unique<RoamuxProxyHandler>(profile));
    ui.HandleReceivedMessage("roamuxProxySetWebRtc",
                             base::ListValue().Append("rtc").Append(true));
    ASSERT_EQ(blink::kWebRTCIPHandlingDisableNonProxiedUdp,
              service->GetString(kWebRTCIPHandlingPolicy));

    // Use a live listener. PRE_ only commits settings, with no navigation
    // through the newly configured proxy or session-restore dependency.
    base::DictValue fields;
    fields.Set("mode", "manual");
    fields.Set("scheme", "http");
    fields.Set("host", "127.0.0.1");
    fields.Set("port", base::NumberToString(origin_.port()));
    ui.HandleReceivedMessage(
        "roamuxProxySet",
        base::ListValue().Append("proxy").Append(std::move(fields)));
    ASSERT_TRUE(service->GetUserPrefValue(prefs::kProxyConfigBackup));
    ASSERT_TRUE(service->GetUserPrefValue(prefs::kWebRtcIpHandlingBackup));
    ASSERT_NE(ProxyConfigDictionary::CreateDirect(), service->GetDict(kProxy));
    base::test::TestFuture<void> committed;
    service->CommitPendingWrite(committed.GetCallback());
    ASSERT_TRUE(committed.Wait());
  }

  void CheckRestored(Profile* profile) {
    ASSERT_FALSE(base::FeatureList::IsEnabled(features::kRoamuxProxyConfig));
    // Force lazy creation, then inspect the user layer before issuing even
    // the first test request. No Settings page or explicit restore call.
    ASSERT_TRUE(profile->GetDefaultStoragePartition()->GetNetworkContext());
    PrefService* service = profile->GetPrefs();
    ASSERT_TRUE(service->GetUserPrefValue(kProxy));
    EXPECT_EQ(ProxyConfigDictionary::CreateDirect(),
              service->GetUserPrefValue(kProxy)->GetDict());
    ASSERT_TRUE(service->GetUserPrefValue(kWebRTCIPHandlingPolicy));
    EXPECT_EQ(blink::kWebRTCIPHandlingDefaultPublicInterfaceOnly,
              service->GetUserPrefValue(kWebRTCIPHandlingPolicy)->GetString());
    EXPECT_FALSE(service->GetUserPrefValue(prefs::kProxyConfigBackup));
    EXPECT_FALSE(service->GetUserPrefValue(prefs::kWebRtcIpHandlingBackup));
  }

  void CheckRoute(BrowserWindowInterface* target, const std::string& expected) {
    // A loopback URL would implicitly bypass even a stale fixed proxy.
    ASSERT_TRUE(ui_test_utils::NavigateToURL(
        target, origin_.GetURL("origin.example", "/route")));
    auto* tab = target->GetTabStripModel()->GetActiveWebContents();
    EXPECT_EQ(expected,
              content::EvalJs(tab, "document.body.textContent").ExtractString());
  }

 private:
  base::test::ScopedFeatureList features_;
  net::test_server::EmbeddedTestServer origin_;
};

IN_PROC_BROWSER_TEST_F(RoamuxProxyKillSwitchTest, PRE_RestoresEachProfile) {
  Configure(browser()->GetProfile());
  // No browser window for this profile, so it won't reopen at startup.
  Configure(&profiles::testing::CreateProfileSync(
      g_browser_process->profile_manager(), SecondPath()));
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyKillSwitchTest, RestoresEachProfile) {
  CheckRestored(browser()->GetProfile());
  CheckRoute(browser(), "origin");
  auto* manager = g_browser_process->profile_manager();
  ASSERT_FALSE(manager->GetProfileByPath(SecondPath()));
  Profile& second = profiles::testing::CreateProfileSync(manager, SecondPath());
  CheckRestored(&second);
  CheckRoute(CreateBrowser(&second), "origin");
}

class RoamuxProxyKillSwitchPolicyTest : public RoamuxProxyKillSwitchTest {
 protected:
  void SetUpInProcessBrowserTestFixture() override {
    RoamuxProxyKillSwitchTest::SetUpInProcessBrowserTestFixture();
    if (GetTestPreCount()) {
      return;
    }
    // Install policy before the profile and its tracker exist.
    proxy_.RegisterRequestHandler(
        base::BindRepeating(&ServeMarker, std::string("policy")));
    ASSERT_TRUE(proxy_.InitializeAndListen());
    provider_.SetDefaultReturns(true, true);
    policy::BrowserPolicyConnectorBase::SetPolicyProviderForTesting(&provider_);
    policy::PolicyMap policies;
    policies.Set(policy::key::kProxyMode, policy::POLICY_LEVEL_MANDATORY,
                 policy::POLICY_SCOPE_USER, policy::POLICY_SOURCE_CLOUD,
                 base::Value("fixed_servers"), nullptr);
    policies.Set(policy::key::kProxyServer, policy::POLICY_LEVEL_MANDATORY,
                 policy::POLICY_SCOPE_USER, policy::POLICY_SOURCE_CLOUD,
                 base::Value("127.0.0.1:" + base::NumberToString(proxy_.port())),
                 nullptr);
    provider_.UpdateChromePolicy(policies);
  }

  void SetUpOnMainThread() override {
    RoamuxProxyKillSwitchTest::SetUpOnMainThread();
    if (!GetTestPreCount()) {
      proxy_.StartAcceptingConnections();
    }
  }

 private:
  testing::NiceMock<policy::MockConfigurationPolicyProvider> provider_;
  net::test_server::EmbeddedTestServer proxy_;
};

IN_PROC_BROWSER_TEST_F(RoamuxProxyKillSwitchPolicyTest,
                       PRE_RestoresUserLayerUnderPolicy) {
  Configure(browser()->GetProfile());
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyKillSwitchPolicyTest,
                       RestoresUserLayerUnderPolicy) {
  Profile* profile = browser()->GetProfile();
  ASSERT_TRUE(profile->GetPrefs()->FindPreference(kProxy)->IsManaged());
  CheckRestored(profile);
  CheckRoute(browser(), "policy");
}

}  // namespace
}  // namespace roamux
