// SPDX-License-Identifier: Apache-2.0
// roam-324 slice 2: the diagnostics handler against real proxies. The
// obligation the issue cares about most is that the TWO readouts stay separate
// — "the list resolved" and "the request failed" must be able to be true at the
// same time — so the unreachable-proxy test asserts both in one block.
// Destinations are NAMED hosts mapped to loopback: a 127.0.0.1 destination is
// implicitly bypassed, which is the trap that made roam-323's first assertions
// vacuous.

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "base/run_loop.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/stringprintf.h"
#include "base/synchronization/lock.h"
#include "base/task/single_thread_task_runner.h"
#include "base/test/bind.h"
#include "base/test/run_until.h"
#include "base/test/scoped_feature_list.h"
#include "base/values.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/login/login_handler.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/test/base/ui_test_utils.h"
#include "components/prefs/pref_service.h"
#include "components/proxy_config/proxy_config_dictionary.h"
#include "components/proxy_config/proxy_config_pref_names.h"
#include "content/public/browser/network_service_util.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/test/browser_test.h"
#include "content/public/test/browser_test_utils.h"
#include "content/public/test/test_web_ui.h"
#include "content/public/test/url_loader_interceptor.h"
#include "net/base/isolation_info.h"
#include "net/base/net_errors.h"
#include "net/dns/mock_host_resolver.h"
#include "net/test/embedded_test_server/embedded_test_server.h"
#include "net/test/embedded_test_server/http_request.h"
#include "net/test/embedded_test_server/http_response.h"
#include "net/test/embedded_test_server/register_basic_auth_handler.h"
#include "net/traffic_annotation/network_traffic_annotation.h"
#include "net/traffic_annotation/network_traffic_annotation_test_helper.h"
#include "roamux/browser/ui/webui/roamux_proxy_handler.h"
#include "roamux/common/roamux_features.h"
#include "roamux/test/support/roamux_browser_test.h"
#include "services/network/public/cpp/resource_request.h"
#include "services/network/public/cpp/simple_url_loader.h"
#include "services/network/public/mojom/clear_data_filter.mojom.h"
#include "services/network/public/mojom/network_context.mojom.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace roamux {
namespace {

constexpr char kProxyBody[] = "served-by-the-test-proxy";
constexpr char kOriginBody[] = "served-by-the-origin-directly";

std::string Str(const base::DictValue& dict, std::string_view key) {
  const std::string* value = dict.FindString(key);
  return value ? *value : std::string();
}

// A readout as the page would see it: {state, reason, detail}.
std::string ReadoutState(const base::DictValue& result, const char* readout) {
  const base::DictValue* value = result.FindDict(readout);
  return value ? Str(*value, "state") : std::string("<missing>");
}
std::string ReadoutReason(const base::DictValue& result, const char* readout) {
  const base::DictValue* value = result.FindDict(readout);
  return value ? Str(*value, "reason") : std::string("<missing>");
}
std::string ReadoutDetail(const base::DictValue& result, const char* readout) {
  const base::DictValue* value = result.FindDict(readout);
  return value ? Str(*value, "detail") : std::string("<missing>");
}

// Sends a header block and then never finishes, so the loader has the status
// but no body — the only way to race a Stop or the deadline against an observed
// 407.
class HeadersThenHangResponse : public net::test_server::HttpResponse {
 public:
  explicit HeadersThenHangResponse(std::string raw_headers)
      : raw_headers_(std::move(raw_headers)) {}

  void SendResponse(
      base::WeakPtr<net::test_server::HttpResponseDelegate> delegate) override {
    // No FinishResponse(): "the response will hang until this is called".
    delegate->SendRawResponseHeaders(raw_headers_);
  }

 private:
  const std::string raw_headers_;
};

// Exposes the protected WebUI setter, as roam-323's tests do.
class ExposedProxyHandler : public RoamuxProxyHandler {
 public:
  using RoamuxProxyHandler::DisallowJavascript;
  using RoamuxProxyHandler::RoamuxProxyHandler;
  using RoamuxProxyHandler::set_web_ui;
};

class RoamuxProxyDiagnosticsTest : public test::RoamuxBrowserTest {
 public:
  RoamuxProxyDiagnosticsTest() {
    features_.InitAndEnableFeature(features::kRoamuxProxyConfig);
  }

 protected:
  void SetUpOnMainThread() override {
    test::RoamuxBrowserTest::SetUpOnMainThread();
    host_resolver()->AddRule("*", "127.0.0.1");
    prefs()->ClearPref(proxy_config::prefs::kProxy);

    proxy_.RegisterRequestMonitor(
        base::BindRepeating(&RoamuxProxyDiagnosticsTest::RecordProxyRequest,
                            base::Unretained(this)));
    proxy_.RegisterRequestHandler(
        base::BindRepeating([](const net::test_server::HttpRequest& request) {
          auto response =
              std::make_unique<net::test_server::BasicHttpResponse>();
          response->set_content_type("text/plain");
          response->set_content(kProxyBody);
          return std::unique_ptr<net::test_server::HttpResponse>(
              std::move(response));
        }));
    ASSERT_TRUE(proxy_.Start());

    origin_.RegisterRequestHandler(base::BindRepeating(
        &RoamuxProxyDiagnosticsTest::ServeOrigin, base::Unretained(this)));
    ASSERT_TRUE(origin_.Start());
  }

  PrefService* prefs() { return browser()->GetProfile()->GetPrefs(); }

  std::unique_ptr<RoamuxProxyHandler> MakeHandler() {
    return std::make_unique<RoamuxProxyHandler>(browser()->GetProfile());
  }

  // A NAMED destination, never 127.0.0.1: loopback is implicitly bypassed.
  GURL DestinationUrl(const std::string& path = "/marker") {
    return origin_.GetURL("origin.example", path);
  }

  std::string ProxyHostPort(
      const net::test_server::EmbeddedTestServer& server) {
    return "127.0.0.1:" + base::NumberToString(server.port());
  }

  void SetManualProxy(const net::test_server::EmbeddedTestServer& server) {
    prefs()->Set(proxy_config::prefs::kProxy,
                 base::Value(ProxyConfigDictionary::CreateFixedServers(
                     ProxyHostPort(server), std::string())));
  }

  void SetManualProxyHostPort(const std::string& host_port) {
    prefs()->Set(proxy_config::prefs::kProxy,
                 base::Value(ProxyConfigDictionary::CreateFixedServers(
                     host_port, std::string())));
  }

  void SetPacProxy(const std::string& pac_url, bool mandatory) {
    prefs()->Set(proxy_config::prefs::kProxy,
                 base::Value(ProxyConfigDictionary::CreatePacScript(
                     pac_url, mandatory)));
  }

  // Drives one run through the handler's seam and waits for its single answer.
  base::DictValue Run(RoamuxProxyHandler* handler,
                      int run_id,
                      const GURL& url) {
    return RunRaw(handler, run_id, url.spec());
  }

  base::DictValue RunRaw(RoamuxProxyHandler* handler,
                         int run_id,
                         const std::string& url) {
    base::RunLoop loop;
    base::DictValue result;
    handler->RunDiagnosticsForTesting(
        run_id, url, base::BindLambdaForTesting([&](base::DictValue value) {
          result = std::move(value);
          loop.Quit();
        }));
    loop.Run();
    return result;
  }

  // An ordinary, cache-ENABLED fetch on the same partition: the diagnostics run
  // cannot prime the cache (it sets LOAD_DISABLE_CACHE), so the cache-bypass
  // test needs these to establish that a cache entry exists at all.
  int FetchWithCache(const GURL& url) {
    auto request = std::make_unique<network::ResourceRequest>();
    request->url = url;
    const net::IsolationInfo isolation_info =
        net::IsolationInfo::CreateForInternalRequest(url::Origin::Create(url));
    request->trusted_params = network::ResourceRequest::TrustedParams();
    request->trusted_params->isolation_info = isolation_info;
    // This is an ordinary CREDENTIALED fetch (the point is to populate the HTTP
    // cache the way a normal request would), and for those
    // network::GetIsolationInfo DCHECKs that site_for_cookies matches the
    // trusted isolation (services/network/url_loader_util.cc:408-412). The
    // production request sets credentials_mode = kOmit and so skips that check.
    request->site_for_cookies = isolation_info.site_for_cookies();
    auto loader = network::SimpleURLLoader::Create(
        std::move(request), TRAFFIC_ANNOTATION_FOR_TESTS);
    base::RunLoop loop;
    int net_error = net::ERR_IO_PENDING;
    loader->DownloadToString(
        browser()
            ->GetProfile()
            ->GetDefaultStoragePartition()
            ->GetURLLoaderFactoryForBrowserProcess()
            .get(),
        base::BindLambdaForTesting([&](std::optional<std::string> body) {
          net_error = loader->NetError();
          loop.Quit();
        }),
        64 * 1024);
    loop.Run();
    return net_error;
  }

  int origin_requests() {
    base::AutoLock lock(lock_);
    return origin_requests_;
  }

  std::vector<net::test_server::HttpRequest> proxy_requests() {
    base::AutoLock lock(lock_);
    return proxy_requests_;
  }

  net::test_server::EmbeddedTestServer proxy_;
  net::test_server::EmbeddedTestServer origin_;
  base::test::ScopedFeatureList features_;
  // Where /redirect points; a test sets it to its own live server.
  GURL redirect_target_;

 private:
  void RecordProxyRequest(const net::test_server::HttpRequest& request) {
    base::AutoLock lock(lock_);
    proxy_requests_.push_back(request);
  }

  std::unique_ptr<net::test_server::HttpResponse> ServeOrigin(
      const net::test_server::HttpRequest& request) {
    {
      base::AutoLock lock(lock_);
      ++origin_requests_;
    }
    if (request.relative_url == "/hang") {
      return std::make_unique<net::test_server::HungResponse>();
    }
    if (request.relative_url == "/redirect") {
      auto response = std::make_unique<net::test_server::BasicHttpResponse>();
      response->set_code(net::HTTP_FOUND);
      response->AddCustomHeader("Location", redirect_target_.spec());
      return response;
    }
    if (request.relative_url == "/notfound") {
      auto response = std::make_unique<net::test_server::BasicHttpResponse>();
      response->set_code(net::HTTP_NOT_FOUND);
      response->set_content_type("text/plain");
      response->set_content("nope");
      return response;
    }
    if (request.relative_url == "/big") {
      // Larger than the 64 KiB the diagnostics fetch will read.
      auto response = std::make_unique<net::test_server::BasicHttpResponse>();
      response->set_content_type("text/plain");
      response->set_content(std::string(200 * 1024, 'x'));
      return response;
    }
    auto response = std::make_unique<net::test_server::BasicHttpResponse>();
    response->set_content_type("text/plain");
    // Cacheable, so the cache-bypass test can prove an entry exists.
    response->AddCustomHeader("Cache-Control", "max-age=600");
    response->set_content(kOriginBody);
    return response;
  }

  base::Lock lock_;
  int origin_requests_ = 0;
  std::vector<net::test_server::HttpRequest> proxy_requests_;
};

// ---- T2: what the lookup resolves to --------------------------------------

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       DirectConfigurationResolvesToDirect) {
  prefs()->Set(proxy_config::prefs::kProxy,
               base::Value(ProxyConfigDictionary::CreateDirect()));
  auto handler = MakeHandler();
  const base::DictValue result = Run(handler.get(), 1, DestinationUrl());
  EXPECT_EQ("ok", ReadoutState(result, "lookup"));
  EXPECT_EQ("direct", ReadoutReason(result, "lookup"));
  EXPECT_EQ("ok", ReadoutState(result, "request"));
  EXPECT_EQ("fresh_unknown", Str(result, "freshness"));
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       ManualConfigurationResolvesToTheConfiguredEndpoint) {
  SetManualProxy(proxy_);
  auto handler = MakeHandler();
  const base::DictValue result = Run(handler.get(), 1, DestinationUrl());
  EXPECT_EQ("ok", ReadoutState(result, "lookup"));
  EXPECT_EQ("ok", ReadoutReason(result, "lookup"));
  EXPECT_EQ("PROXY " + ProxyHostPort(proxy_), ReadoutDetail(result, "lookup"))
      << "the resolved list names the endpoint the profile is configured with";
  EXPECT_EQ("ok", ReadoutState(result, "request"))
      << "and the request actually goes through it";
}

// ---- T1: a mode change is reflected without a restart ---------------------

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       ModeChangesAreReflectedWithoutARestart) {
  auto handler = MakeHandler();
  int run_id = 0;
  // Polling is what T1 asks about (eventual propagation): the configuration
  // travels a different mojo pipe from the lookup, so no ordering is promised —
  // which is exactly why a result never claims to be current.
  const auto lookup_reason_becomes = [&](const char* expected) {
    return base::test::RunUntil([&]() {
      return ReadoutReason(Run(handler.get(), ++run_id, DestinationUrl()),
                           "lookup") == expected;
    });
  };
  // System (no value of ours) — the bot has no system proxy, so this resolves
  // DIRECT; the assertion is that it is not our endpoint.
  ASSERT_TRUE(lookup_reason_becomes("direct"));
  SetManualProxy(proxy_);
  ASSERT_TRUE(lookup_reason_becomes("ok")) << "manual must become visible";
  prefs()->Set(proxy_config::prefs::kProxy,
               base::Value(ProxyConfigDictionary::CreateDirect()));
  ASSERT_TRUE(lookup_reason_becomes("direct")) << "and so must direct";
}

// ---- T3: the whole point — one readout can succeed while the other fails ---

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       UnreachableProxyKeepsTheListAndFailsTheRequest) {
  const std::string dead = ProxyHostPort(proxy_);
  ASSERT_TRUE(proxy_.ShutdownAndWaitUntilComplete());
  SetManualProxyHostPort(dead);
  auto handler = MakeHandler();
  const base::DictValue result = Run(handler.get(), 1, DestinationUrl());
  // Both assertions together, because their separateness IS the obligation.
  EXPECT_EQ("ok", ReadoutState(result, "lookup"));
  EXPECT_EQ("PROXY " + dead, ReadoutDetail(result, "lookup"))
      << "the selected list is still reported";
  EXPECT_EQ("failed", ReadoutState(result, "request"));
  EXPECT_EQ("proxy_unreachable", ReadoutReason(result, "request"));
  EXPECT_EQ("ERR_PROXY_CONNECTION_FAILED", ReadoutDetail(result, "request"))
      << "the neutral copy is rendered beside this name, so nothing is lost";
}

// ---- T4: PAC ---------------------------------------------------------------

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       PacResolvesToWhatTheScriptReturns) {
  SetPacProxy(
      "data:application/x-ns-proxy-autoconfig,function "
      "FindProxyForURL(url, host) { return \"PROXY " +
          ProxyHostPort(proxy_) + "\"; }",
      /*mandatory=*/true);
  auto handler = MakeHandler();
  base::DictValue result = Run(handler.get(), 1, DestinationUrl());
  EXPECT_EQ("ok", ReadoutReason(result, "lookup"));
  EXPECT_EQ("PROXY " + ProxyHostPort(proxy_), ReadoutDetail(result, "lookup"));

  SetPacProxy(
      "data:application/x-ns-proxy-autoconfig,function "
      "FindProxyForURL(url, host) { return \"DIRECT\"; }",
      /*mandatory=*/true);
  ASSERT_TRUE(base::test::RunUntil([&]() {
    return ReadoutReason(Run(handler.get(), 2, DestinationUrl()), "lookup") ==
           "direct";
  })) << "a PAC script returning DIRECT resolves to DIRECT";
}

// ---- T5: an authenticating proxy -----------------------------------------
// The https/CONNECT variant is NOT covered here and cannot be:
// EmbeddedTestServer speaks no CONNECT, so a tunnelled 407 is unreachable with
// this infrastructure. The rule that a 407 survives a later
// ERR_TUNNEL_CONNECTION_FAILED is unit-tested instead
// (ProxyDiagnosticsTest.Rule1_AnObserved407WinsOverEverythingLater).
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       AuthenticatingProxyReportsAuthRequiredWithoutPrompting) {
  net::test_server::EmbeddedTestServer auth_proxy;
  net::test_server::RegisterProxyBasicAuthHandler(auth_proxy, "user", "pass");
  auth_proxy.RegisterRequestHandler(
      base::BindRepeating([](const net::test_server::HttpRequest& request) {
        auto response = std::make_unique<net::test_server::BasicHttpResponse>();
        response->set_content(kProxyBody);
        return std::unique_ptr<net::test_server::HttpResponse>(
            std::move(response));
      }));
  ASSERT_TRUE(auth_proxy.Start());
  SetManualProxy(auth_proxy);

  // Start from an empty auth cache, or a cached credential silently turns this
  // into a success (roam-323's lesson).
  base::RunLoop clear;
  browser()
      ->GetProfile()
      ->GetDefaultStoragePartition()
      ->GetNetworkContext()
      ->ClearHttpAuthCache(base::Time(), base::Time::Max(), /*filter=*/nullptr,
                           clear.QuitClosure());
  clear.Run();

  auto handler = MakeHandler();
  const base::DictValue result = Run(handler.get(), 1, DestinationUrl());
  EXPECT_EQ("failed", ReadoutState(result, "request"));
  EXPECT_EQ("auth_required", ReadoutReason(result, "request"));
  EXPECT_TRUE(LoginHandler::GetAllLoginHandlersForTest().empty())
      << "a diagnostics fetch must report the challenge, never prompt";
  EXPECT_EQ("ok", ReadoutState(result, "lookup"))
      << "and the list is unaffected by the destination's authentication";
}

// ---- T6a: the cache is bypassed -----------------------------------------

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       ACachedResponseCannotFakeSuccess) {
  const GURL destination = DestinationUrl();
  // Two cache-enabled control fetches: the first populates the entry, the
  // second proves it is usable, because the origin's counter does not advance.
  ASSERT_EQ(net::OK, FetchWithCache(destination));
  const int after_first = origin_requests();
  ASSERT_EQ(net::OK, FetchWithCache(destination));
  ASSERT_EQ(after_first, origin_requests())
      << "without a proven cache hit the assertion below would be vacuous";

  // Now make the network unusable: a dead proxy.
  const std::string dead = ProxyHostPort(proxy_);
  ASSERT_TRUE(proxy_.ShutdownAndWaitUntilComplete());
  SetManualProxyHostPort(dead);
  auto handler = MakeHandler();
  const base::DictValue result = Run(handler.get(), 1, destination);
  EXPECT_EQ("failed", ReadoutState(result, "request"))
      << "the cached response must not be reported as a successful test "
         "request";
}

// ---- T6b: no site cookies ------------------------------------------------

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest, SiteCookiesAreNotSent) {
  SetManualProxy(proxy_);
  const GURL destination = DestinationUrl();
  // Set a cookie for the destination, then navigate AGAIN so there is a request
  // that actually carries it — that second navigation is the positive control.
  ASSERT_TRUE(ui_test_utils::NavigateToURL(browser(), destination));
  ASSERT_TRUE(
      content::ExecJs(browser()->tab_strip_model()->GetActiveWebContents(),
                      "document.cookie = 'roamux=diag; path=/'"));
  ASSERT_TRUE(ui_test_utils::NavigateToURL(browser(), destination));

  bool navigation_sent_cookie = false;
  for (const net::test_server::HttpRequest& request : proxy_requests()) {
    const auto cookie = request.headers.find("Cookie");
    if (cookie != request.headers.end() &&
        cookie->second.find("roamux=diag") != std::string::npos) {
      navigation_sent_cookie = true;
    }
  }
  ASSERT_TRUE(navigation_sent_cookie)
      << "positive control: an ordinary navigation through this proxy sends "
         "the "
         "cookie, so its absence below is meaningful";

  // A boundary, so the diagnostics request is IDENTIFIED rather than inferred
  // from any recorded request that happens to lack the cookie.
  const size_t boundary = proxy_requests().size();
  auto handler = MakeHandler();
  const base::DictValue result = Run(handler.get(), 1, destination);
  ASSERT_EQ("ok", ReadoutState(result, "request"));

  // Identify the diagnostics GET itself: the browser can make its own requests
  // after the boundary (a favicon fetch for the navigation above, which SHOULD
  // carry the cookie), so "everything after the boundary" would be the wrong
  // set.
  const std::vector<net::test_server::HttpRequest> after = proxy_requests();
  int diagnostics_requests = 0;
  for (size_t i = boundary; i < after.size(); ++i) {
    // EmbeddedTestServer reports the PATH here even for an absolute-URI proxy
    // request (the earlier version of this test saw "/favicon.ico"), so the
    // diagnostics GET is the one for the destination's path.
    if (after[i].relative_url != destination.PathForRequest()) {
      continue;
    }
    ++diagnostics_requests;
    EXPECT_EQ(after[i].headers.end(), after[i].headers.find("Cookie"))
        << "the diagnostics request (" << after[i].relative_url
        << ") carried a Cookie header";
  }
  EXPECT_EQ(1, diagnostics_requests)
      << "exactly one diagnostics request must have reached the proxy";
}

// ---- redirects are reported, not followed --------------------------------

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       ARedirectIsReportedWithItsTarget) {
  // A SECOND live server is the redirect target, so "was it followed?" is
  // answered by that server's own request count — not by a self-comparison.
  net::test_server::EmbeddedTestServer target;
  int target_requests = 0;
  base::Lock target_lock;
  target.RegisterRequestMonitor(base::BindLambdaForTesting(
      [&](const net::test_server::HttpRequest& request) {
        base::AutoLock lock(target_lock);
        ++target_requests;
      }));
  ASSERT_TRUE(target.Start());
  redirect_target_ = target.GetURL("elsewhere.example", "/landing");

  auto handler = MakeHandler();
  const base::DictValue result =
      Run(handler.get(), 1, DestinationUrl("/redirect"));
  EXPECT_EQ("failed", ReadoutState(result, "request"));
  EXPECT_EQ("redirected", ReadoutReason(result, "request"));
  EXPECT_EQ(redirect_target_.spec(), ReadoutDetail(result, "request"))
      << "the target is part of the answer";
  base::AutoLock lock(target_lock);
  EXPECT_EQ(0, target_requests)
      << "a reported redirect must not have been followed";
}

// ---- an invalid URL runs nothing ----------------------------------------

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       AnInvalidUrlStartsNoNetworkWork) {
  auto handler = MakeHandler();
  const int before = origin_requests();
  const base::DictValue result =
      RunRaw(handler.get(), 1, "ftp://nope.example/");
  EXPECT_EQ("failed", ReadoutState(result, "lookup"));
  EXPECT_EQ("invalid_url", ReadoutReason(result, "lookup"));
  EXPECT_EQ("invalid_url", ReadoutReason(result, "request"));
  EXPECT_EQ(before, origin_requests());
}

// ---- freshness ----------------------------------------------------------

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       APrefChangeDuringARunMakesTheResultObsolete) {
  SetManualProxy(proxy_);
  // The pref registrar exists only while JavaScript is allowed — that is the
  // handler's real lifetime — so this must use the page-attached shape.
  content::TestWebUI test_web_ui;
  test_web_ui.set_web_contents(
      browser()->tab_strip_model()->GetActiveWebContents());
  auto handler = std::make_unique<ExposedProxyHandler>(browser()->GetProfile());
  handler->set_web_ui(&test_web_ui);
  handler->AllowJavascriptForTesting();
  base::RunLoop loop;
  base::DictValue result;
  handler->RunDiagnosticsForTesting(
      7, DestinationUrl().spec(),
      base::BindLambdaForTesting([&](base::DictValue value) {
        result = std::move(value);
        loop.Quit();
      }));
  // Change the configuration while the run is in flight.
  prefs()->Set(proxy_config::prefs::kProxy,
               base::Value(ProxyConfigDictionary::CreateDirect()));
  loop.Run();
  EXPECT_EQ("obsolete", Str(result, "freshness"))
      << "the completion still lands — it is honest about what it observed — "
         "but "
         "it is delivered already flagged";
  EXPECT_EQ(7, result.FindInt("runId").value_or(-1));
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       APrefChangeAfterAResultFiresAStaleEventForThatRun) {
  content::TestWebUI test_web_ui;
  test_web_ui.set_web_contents(
      browser()->tab_strip_model()->GetActiveWebContents());
  auto handler = std::make_unique<ExposedProxyHandler>(browser()->GetProfile());
  handler->set_web_ui(&test_web_ui);
  handler->AllowJavascriptForTesting();
  SetManualProxy(proxy_);
  const base::DictValue result = Run(handler.get(), 11, DestinationUrl());
  ASSERT_EQ("ok", ReadoutState(result, "request"));

  const size_t before = test_web_ui.call_data().size();
  prefs()->Set(proxy_config::prefs::kProxy,
               base::Value(ProxyConfigDictionary::CreateDirect()));
  ASSERT_GT(test_web_ui.call_data().size(), before);
  bool found = false;
  for (const auto& call : test_web_ui.call_data()) {
    if (call->function_name() == "cr.webUIListenerCallback" && call->arg1() &&
        call->arg1()->GetString() == "roamux-proxy-diagnostics-stale" &&
        call->arg2() && call->arg2()->is_int() &&
        call->arg2()->GetInt() == 11) {
      found = true;
    }
  }
  EXPECT_TRUE(found) << "the stale event must name the run it invalidates";
}

// ---- lifetimes ---------------------------------------------------------

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       CancellingReportsInterrupted) {
  SetPacProxy(origin_.GetURL("origin.example", "/hang").spec(),
              /*mandatory=*/true);
  auto handler = MakeHandler();
  base::RunLoop loop;
  base::DictValue result;
  handler->RunDiagnosticsForTesting(
      3, DestinationUrl().spec(),
      base::BindLambdaForTesting([&](base::DictValue value) {
        result = std::move(value);
        loop.Quit();
      }));
  handler->CancelDiagnosticsForTesting(3);
  loop.Run();
  EXPECT_EQ("interrupted", ReadoutState(result, "request"));
  EXPECT_EQ("interrupted", ReadoutReason(result, "request"));
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       CancellingAnOlderRunIsANoOp) {
  SetManualProxy(proxy_);
  auto handler = MakeHandler();
  base::RunLoop loop;
  base::DictValue result;
  handler->RunDiagnosticsForTesting(
      4, DestinationUrl().spec(),
      base::BindLambdaForTesting([&](base::DictValue value) {
        result = std::move(value);
        loop.Quit();
      }));
  handler->CancelDiagnosticsForTesting(99);  // not the current run
  loop.Run();
  EXPECT_EQ("ok", ReadoutState(result, "request"))
      << "a cancel naming another run must not touch this one";
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       ASecondRunSupersedesTheFirst) {
  SetPacProxy(origin_.GetURL("origin.example", "/hang").spec(),
              /*mandatory=*/true);
  auto handler = MakeHandler();
  bool first_delivered = false;
  handler->RunDiagnosticsForTesting(
      5, DestinationUrl().spec(),
      base::BindLambdaForTesting(
          [&](base::DictValue value) { first_delivered = true; }));

  // Replace it with a run that can finish.
  SetManualProxy(proxy_);
  const base::DictValue second = Run(handler.get(), 6, DestinationUrl());
  EXPECT_EQ(6, second.FindInt("runId").value_or(-1));
  EXPECT_FALSE(first_delivered)
      << "the superseded run must deliver nothing at all";
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       TeardownDeliversNothingAndDoesNotCrash) {
  SetPacProxy(origin_.GetURL("origin.example", "/hang").spec(),
              /*mandatory=*/true);
  content::TestWebUI test_web_ui;
  test_web_ui.set_web_contents(
      browser()->tab_strip_model()->GetActiveWebContents());
  auto handler = std::make_unique<ExposedProxyHandler>(browser()->GetProfile());
  handler->set_web_ui(&test_web_ui);
  handler->AllowJavascriptForTesting();
  bool delivered = false;
  handler->RunDiagnosticsForTesting(
      8, DestinationUrl().spec(),
      base::BindLambdaForTesting(
          [&](base::DictValue value) { delivered = true; }));
  // Disallowing JavaScript is what happens when the page goes away: a delivery
  // after this point would CHECK inside CallJavascriptFunction.
  handler->DisallowJavascript();
  base::RunLoop().RunUntilIdle();
  EXPECT_FALSE(delivered);
}

// ---- the deadline ------------------------------------------------------

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest, AHangingPacScriptTimesOut) {
  SetPacProxy(origin_.GetURL("origin.example", "/hang").spec(),
              /*mandatory=*/true);
  auto handler = MakeHandler();
  const base::DictValue result = Run(handler.get(), 9, DestinationUrl());
  EXPECT_EQ("timed_out", ReadoutState(result, "lookup"));
  EXPECT_EQ("timed_out", ReadoutReason(result, "lookup"));
  // The section is still usable afterwards: a second run answers.
  SetManualProxy(proxy_);
  const base::DictValue after = Run(handler.get(), 10, DestinationUrl());
  EXPECT_NE("timed_out", ReadoutState(after, "lookup"));
}

// ---- O2: the lookup's NAK is the isolation the fetch actually carried ---

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       TheFetchCarriesTheIsolationTheLookupNakCameFrom) {
  SetManualProxy(proxy_);
  std::optional<net::IsolationInfo> observed;
  // Returns false, so the real request still goes out.
  content::URLLoaderInterceptor interceptor(base::BindLambdaForTesting(
      [&](content::URLLoaderInterceptor::RequestParams* params) {
        if (params->url_request.url == DestinationUrl() &&
            params->url_request.trusted_params) {
          observed = params->url_request.trusted_params->isolation_info;
        }
        return false;
      }));

  auto handler = MakeHandler();
  const base::DictValue result = Run(handler.get(), 1, DestinationUrl());
  ASSERT_EQ("ok", ReadoutState(result, "request"));
  ASSERT_TRUE(observed.has_value())
      << "the outgoing request must carry an explicit isolation";
  const std::optional<net::NetworkAnonymizationKey> lookup_nak =
      handler->LastLookupNakForTesting();
  ASSERT_TRUE(lookup_nak.has_value());
  EXPECT_EQ(observed->network_anonymization_key(), *lookup_nak)
      << "the two readouts must be answers about the same request shape";
}

// ---- the corrective regressions from the Step-8 review --------------------

// An observed 407 is TERMINAL the moment headers arrive: a Stop afterwards must
// not replace it with "interrupted" (Step-8 finding 1).
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       A407SurvivesAStopThatArrivesAfterTheHeaders) {
  net::test_server::EmbeddedTestServer hanging_auth_proxy;
  hanging_auth_proxy.RegisterRequestHandler(base::BindRepeating(
      [](const net::test_server::HttpRequest& request)
          -> std::unique_ptr<net::test_server::HttpResponse> {
        return std::make_unique<HeadersThenHangResponse>(
            "HTTP/1.1 407 Proxy Authentication Required\r\n"
            "Proxy-Authenticate: Basic realm=\"TestServer\"\r\n"
            "Content-Length: 64\r\n\r\n");
      }));
  ASSERT_TRUE(hanging_auth_proxy.Start());
  SetManualProxy(hanging_auth_proxy);

  auto handler = MakeHandler();
  base::RunLoop loop;
  base::DictValue result;
  handler->RunDiagnosticsForTesting(
      21, DestinationUrl().spec(),
      base::BindLambdaForTesting([&](base::DictValue value) {
        result = std::move(value);
        loop.Quit();
      }));
  // Give the headers time to arrive, then stop the run. The body never comes,
  // so without the early terminal assignment this would settle as interrupted.
  base::RunLoop settle;
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostDelayedTask(
      FROM_HERE, settle.QuitClosure(), base::Milliseconds(500));
  settle.Run();
  handler->CancelDiagnosticsForTesting(21);
  loop.Run();
  EXPECT_EQ("auth_required", ReadoutReason(result, "request"))
      << "the challenge we already saw must survive the stop";
}

// An authenticating proxy challenges a CONNECT too, so the https destination IS
// reachable — Step-8 finding 4 corrected my earlier claim that it was not:
// EmbeddedTestServer runs its auth handler before its CONNECT handling
// (embedded_test_server.cc:857 vs :865).
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       AnHttpsDestinationThroughAnAuthenticatingProxy) {
  net::test_server::EmbeddedTestServer auth_proxy;
  net::test_server::RegisterProxyBasicAuthHandler(auth_proxy, "user", "pass");
  ASSERT_TRUE(auth_proxy.Start());
  SetManualProxy(auth_proxy);

  base::RunLoop clear;
  browser()
      ->GetProfile()
      ->GetDefaultStoragePartition()
      ->GetNetworkContext()
      ->ClearHttpAuthCache(base::Time(), base::Time::Max(), /*filter=*/nullptr,
                           clear.QuitClosure());
  clear.Run();

  auto handler = MakeHandler();
  const base::DictValue result =
      RunRaw(handler.get(), 22, "https://secure.example/marker");
  EXPECT_EQ("failed", ReadoutState(result, "request"));
  EXPECT_EQ("auth_required", ReadoutReason(result, "request"))
      << "a 407 on the CONNECT is still a proxy-authentication result";
  EXPECT_TRUE(LoginHandler::GetAllLoginHandlersForTest().empty());
}

// A crashed network service: the lookup's receiver disconnects BEFORE its own
// completion (interrupted — ours to attribute), while the fetch can only report
// ERR_FAILED, which is not attributable to the proxy (Step-8 finding 7).
IN_PROC_BROWSER_TEST_F(
    RoamuxProxyDiagnosticsTest,
    ANetworkServiceCrashInterruptsTheLookupAndFailsTheFetch) {
  if (content::IsInProcessNetworkService()) {
    GTEST_SKIP() << "the crash can only be simulated out of process";
  }
  SetPacProxy(origin_.GetURL("origin.example", "/hang").spec(),
              /*mandatory=*/true);
  auto handler = MakeHandler();
  base::RunLoop loop;
  base::DictValue result;
  handler->RunDiagnosticsForTesting(
      23, DestinationUrl().spec(),
      base::BindLambdaForTesting([&](base::DictValue value) {
        result = std::move(value);
        loop.Quit();
      }));
  base::RunLoop().RunUntilIdle();
  SimulateNetworkServiceCrash();
  loop.Run();
  EXPECT_EQ("interrupted", ReadoutReason(result, "lookup"))
      << "a disconnect before the lookup answered is ours to report as such";
  EXPECT_EQ("failed_generic", ReadoutReason(result, "request"))
      << "the fetch cannot attribute the loss, so it must not blame the proxy";
  EXPECT_EQ("ERR_FAILED", ReadoutDetail(result, "request"))
      << "which is exactly what a dead loader pipe reports";
}

// The other crash ordering: the lookup has already answered, so it must KEEP
// its result while the still-running fetch reports ERR_FAILED.
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsTest,
                       ACrashAfterTheLookupAnsweredKeepsTheList) {
  if (content::IsInProcessNetworkService()) {
    GTEST_SKIP() << "the crash can only be simulated out of process";
  }
  // A reachable proxy for the lookup to resolve, and a destination that hangs
  // so the fetch is still outstanding when the service dies.
  // The lookup only needs the CONFIGURATION to resolve (it never contacts the
  // proxy), so the configured proxy can be one that accepts the connection and
  // then never answers — which keeps the fetch outstanding until the crash.
  // roam-323's marker proxy answers everything, including "/hang".
  net::test_server::EmbeddedTestServer hanging_proxy;
  hanging_proxy.RegisterRequestHandler(base::BindRepeating(
      [](const net::test_server::HttpRequest& request)
          -> std::unique_ptr<net::test_server::HttpResponse> {
        return std::make_unique<net::test_server::HungResponse>();
      }));
  ASSERT_TRUE(hanging_proxy.Start());
  SetManualProxy(hanging_proxy);
  auto handler = MakeHandler();
  base::RunLoop loop;
  base::DictValue result;
  handler->RunDiagnosticsForTesting(
      24, DestinationUrl().spec(),
      base::BindLambdaForTesting([&](base::DictValue value) {
        result = std::move(value);
        loop.Quit();
      }));
  // Wait until the lookup has certainly answered (it is a local,
  // synchronous-ish resolution), then kill the service.
  // Wait for the lookup to have ACTUALLY answered — asserted, not slept for —
  // so the ordering this test is about is the ordering it exercises.
  ASSERT_TRUE(base::test::RunUntil(
      [&]() { return handler->LookupStateForTesting() == "ok"; }));
  SimulateNetworkServiceCrash();
  loop.Run();
  EXPECT_EQ("ok", ReadoutState(result, "lookup"))
      << "a lookup that already answered keeps its answer";
  EXPECT_EQ("PROXY " + ProxyHostPort(hanging_proxy),
            ReadoutDetail(result, "lookup"));
  EXPECT_EQ("failed", ReadoutState(result, "request"));
  EXPECT_EQ("failed_generic", ReadoutReason(result, "request"));
  EXPECT_EQ("ERR_FAILED", ReadoutDetail(result, "request"))
      << "the fetch reports a dead pipe, and does not blame the proxy for it";
}

// ---- slice 3: the real Settings DOM ---------------------------------------
// Handler tests cannot catch an unrendered readout, a raw token reaching the
// user, or a Run button that starts work on page load. These drive
// chrome://settings/system itself.

constexpr char kDiagScript[] = R"(
    (async () => {
      const deepQuery = (root, id) => {
        const direct = root.querySelector('#' + id);
        if (direct) return direct;
        for (const el of root.querySelectorAll('*')) {
          if (el.shadowRoot) {
            const hit = deepQuery(el.shadowRoot, id);
            if (hit) return hit;
          }
        }
        return null;
      };
      let section = null;
      for (let i = 0; i < 100 && !section; i++) {
        section = deepQuery(document, 'roamuxProxySection');
        if (!section) await new Promise(r => setTimeout(r, 100));
      }
      if (!section) return 'missing-section';
      const $ = id => section.shadowRoot.querySelector('#' + id);
      const text = id => { const el = $(id); return el ? el.textContent.trim() : ''; };
      const settle = async () => {
        for (let i = 0; i < 5; i++) await new Promise(r => setTimeout(r, 50));
      };
      const waitUntil = async (fn) => {
        for (let i = 0; i < 100; i++) {
          if (fn()) return true;
          await new Promise(r => setTimeout(r, 100));
        }
        return false;
      };
      if (!await waitUntil(() => !!$('roamuxProxyDiagRun'))) return 'no-diagnostics';
      // A run has SETTLED only when the freshness caption is showing; the readout
      // lines are non-empty while it is still working ("Working...").
      const settled = () => !$('roamuxProxyDiagFreshness').hidden;
      %s
    })();
)";

std::string DiagScript(const std::string& body) {
  return base::StringPrintf(kDiagScript, body.c_str());
}

// The manual proxy also carries unrelated browser traffic. Count diagnostics
// at loader creation, before routing, so direct requests and HTTPS count too.
class DiagnosticsRequestCounter {
 public:
  int count() const { return count_.load(); }

 private:
  std::atomic<int> count_{0};
  content::URLLoaderInterceptor interceptor_{base::BindLambdaForTesting(
      [this](content::URLLoaderInterceptor::RequestParams* params) {
        if (params->traffic_annotation.unique_id_hash_code ==
            net::internal::ComputeAnnotationHash("roamux_proxy_diagnostics")) {
          ++count_;
        }
        return false;
      })};
};

class RoamuxProxyDiagnosticsDomTest : public RoamuxProxyDiagnosticsTest {
 protected:
  content::WebContents* OpenSystemSettings() {
    EXPECT_TRUE(ui_test_utils::NavigateToURL(browser(),
                                             GURL("chrome://settings/system")));
    return browser()->tab_strip_model()->GetActiveWebContents();
  }

  std::string RunInSection(content::WebContents* web_contents,
                           const std::string& body) {
    return content::EvalJs(web_contents, DiagScript(body)).ExtractString();
  }
};

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       NothingIsFetchedOnPageLoad) {
  SetManualProxy(proxy_);
  DiagnosticsRequestCounter probes;
  const int before = origin_requests();
  content::WebContents* web_contents = OpenSystemSettings();
  ASSERT_EQ("ok", RunInSection(web_contents, R"(
      // Run must start disabled: the field is empty.
      if (!$('roamuxProxyDiagRun').disabled) return 'run-enabled-with-empty-url';
      if ($('roamuxProxyDiagUrl').value !== '') return 'url-prefilled';
      if (text('roamuxProxyDiagLookupText') !== '') return 'lookup-prefilled';
      return 'ok';
  )"));
  EXPECT_EQ(before, origin_requests())
      << "opening Settings must make no request of its own";
  EXPECT_EQ(0, probes.count());
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       RunRendersBothReadoutsAndTheFreshnessCaption) {
  SetManualProxy(proxy_);
  DiagnosticsRequestCounter probes;
  content::WebContents* web_contents = OpenSystemSettings();
  const std::string body = base::StringPrintf(R"(
      const url = $('roamuxProxyDiagUrl');
      url.value = '%s';
      url.dispatchEvent(new CustomEvent('input'));
      await settle();
      if ($('roamuxProxyDiagRun').disabled) return 'run-still-disabled';
      $('roamuxProxyDiagRun').click();
      if (!await waitUntil(settled)) return 'never-settled';
      if (text('roamuxProxyDiagLookupText').length === 0) return 'lookup-line-empty';
      if (text('roamuxProxyDiagRequestText').length === 0) return 'request-line-empty';
      return text('roamuxProxyDiagLookupText') + ' || ' +
             text('roamuxProxyDiagRequestText');
  )",
                                              DestinationUrl().spec().c_str());
  const std::string rendered = RunInSection(web_contents, body);
  EXPECT_EQ(1, probes.count()) << "the counter must see an explicit Run";
  EXPECT_NE(std::string::npos, rendered.find(ProxyHostPort(proxy_)))
      << "the resolved list must name the endpoint; got: " << rendered;
  EXPECT_NE(std::string::npos, rendered.find("||")) << rendered;
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       AnUnreachableProxyShowsBothLinesAtOnceWithNoRawToken) {
  const std::string dead = ProxyHostPort(proxy_);
  ASSERT_TRUE(proxy_.ShutdownAndWaitUntilComplete());
  SetManualProxyHostPort(dead);
  content::WebContents* web_contents = OpenSystemSettings();
  const std::string body = base::StringPrintf(R"(
      const url = $('roamuxProxyDiagUrl');
      url.value = '%s';
      url.dispatchEvent(new CustomEvent('input'));
      await settle();
      $('roamuxProxyDiagRun').click();
      if (!await waitUntil(settled)) return 'never-settled';
      return text('roamuxProxyDiagLookupText') + ' || ' +
             text('roamuxProxyDiagRequestText');
  )",
                                              DestinationUrl().spec().c_str());
  const std::string rendered = RunInSection(web_contents, body);
  // Both readouts, at the same time — the obligation this whole issue exists
  // for.
  EXPECT_NE(std::string::npos, rendered.find(dead))
      << "the selected list is still shown: " << rendered;
  EXPECT_NE(std::string::npos, rendered.find("could not be made through"))
      << "and the request's failure is shown beside it: " << rendered;
  EXPECT_NE(std::string::npos, rendered.find("ERR_PROXY_CONNECTION_FAILED"))
      << "with the net-error name kept, so the neutral copy loses nothing";
  // No internal token and no unfilled placeholder may reach the user.
  for (const char* token :
       {"proxy_unreachable", "failed_generic", "auth_required", "no_response",
        "ok_with_status", "multi_proxy_chain", "body_too_large", "invalid_url",
        "timed_out", "$1"}) {
    EXPECT_EQ(std::string::npos, rendered.find(token))
        << "raw token or placeholder leaked: " << token << " in " << rendered;
  }
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       AnInvalidAddressNeverEnablesRun) {
  SetManualProxy(proxy_);
  DiagnosticsRequestCounter probes;
  content::WebContents* web_contents = OpenSystemSettings();
  const int before = origin_requests();
  EXPECT_EQ("ok", RunInSection(web_contents, R"(
      const url = $('roamuxProxyDiagUrl');
      const run = $('roamuxProxyDiagRun');
      // Even a dispatch rejected by C++ before it creates a loader is a bug.
      const send = chrome.send;
      let dispatched = false;
      chrome.send = (message, ...args) => {
        if (message === 'roamuxProxyRunDiagnostics') dispatched = true;
        return send.call(chrome, message, ...args);
      };
      // These are rejected by both the page and the C++ validator.
      for (const bad of ['ftp://nope.example/', 'example.com',
                         'http://a b.example/', 'https://example.com/%0Ax',
                         'https://example.com/%09x',
                         // A malformed escape elsewhere must not let an encoded
                         // control through (decodeURIComponent would throw).
                         'https://example.com/%09%FF',
                         'http://user:pass@example.com/', '']) {
        url.value = bad;
        url.dispatchEvent(new CustomEvent('input'));
        await settle();
        if (!run.disabled) return 'run-enabled-for: ' + bad;
        run.click();
        for (const type of ['keydown', 'keyup']) {
          url.inputElement.dispatchEvent(new KeyboardEvent(type, {
            key: 'Enter', bubbles: true, composed: true, cancelable: true,
          }));
        }
        if (dispatched) return 'run-dispatched-for: ' + bad;
      }
      // Forms the page must NOT block, because the browser accepts them.
      // %C2%A0 is a non-breaking space: the C++ check is ASCII-only, so the page
      // must not be stricter about it either.
      for (const good of ['https://example.com/ok', 'http:example.com',
                          'https://example.com/%C2%A0']) {
        url.value = good;
        url.dispatchEvent(new CustomEvent('input'));
        await settle();
        if (run.disabled) return 'run-disabled-for: ' + good;
        if (dispatched) return 'run-dispatched-while-typing';
      }
      chrome.send = send;
      return 'ok';
  )"));
  EXPECT_EQ(before, origin_requests())
      << "and nothing was fetched while typing";
  EXPECT_EQ(0, probes.count());
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       AConfigurationChangeMarksTheDisplayedResultStale) {
  SetManualProxy(proxy_);
  content::WebContents* web_contents = OpenSystemSettings();
  const std::string body = base::StringPrintf(R"(
      const url = $('roamuxProxyDiagUrl');
      url.value = '%s';
      url.dispatchEvent(new CustomEvent('input'));
      await settle();
      $('roamuxProxyDiagRun').click();
      if (!await waitUntil(settled)) return 'never-settled';
      if (!$('roamuxProxyDiagStale').hidden) return 'stale-shown-too-early';
      return 'ok';
  )",
                                              DestinationUrl().spec().c_str());
  ASSERT_EQ("ok", RunInSection(web_contents, body));

  prefs()->Set(proxy_config::prefs::kProxy,
               base::Value(ProxyConfigDictionary::CreateDirect()));
  EXPECT_EQ("stale", RunInSection(web_contents, R"(
      if (!await waitUntil(() => !$('roamuxProxyDiagStale').hidden)) {
        return 'stale-never-shown';
      }
      return 'stale';
  )")) << "changing the configuration must mark the result on screen";
}

IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest, StopReportsInterrupted) {
  SetPacProxy(origin_.GetURL("origin.example", "/hang").spec(),
              /*mandatory=*/true);
  content::WebContents* web_contents = OpenSystemSettings();
  const std::string body = base::StringPrintf(R"(
      const url = $('roamuxProxyDiagUrl');
      url.value = '%s';
      url.dispatchEvent(new CustomEvent('input'));
      await settle();
      $('roamuxProxyDiagRun').click();
      await settle();
      if ($('roamuxProxyDiagStop').disabled) return 'stop-disabled-during-run';
      $('roamuxProxyDiagStop').click();
      if (!await waitUntil(settled)) return 'no-result-after-stop';
      return text('roamuxProxyDiagRequestText');
  )",
                                              DestinationUrl().spec().c_str());
  const std::string rendered = RunInSection(web_contents, body);
  EXPECT_NE(std::string::npos, rendered.find("Stopped"))
      << "Stop must render its own interrupted result: " << rendered;
}

// A section that was detached while a run was in flight must not paint that
// run's answer when it comes back (Step-8 finding 7: the pageGeneration_
// contract).
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       AReattachedSectionDoesNotPaintTheOldRunsAnswer) {
  // A PAC that hangs, so the run is still in flight when we navigate away.
  SetPacProxy(origin_.GetURL("origin.example", "/hang").spec(),
              /*mandatory=*/true);
  content::WebContents* web_contents = OpenSystemSettings();
  const std::string start = base::StringPrintf(R"(
      const url = $('roamuxProxyDiagUrl');
      url.value = '%s';
      url.dispatchEvent(new CustomEvent('input'));
      await settle();
      $('roamuxProxyDiagRun').click();
      await settle();
      return $('roamuxProxyDiagStop').disabled ? 'not-running' : 'running';
  )",
                                               DestinationUrl().spec().c_str());
  ASSERT_EQ("running", RunInSection(web_contents, start));

  // Leave the page and come back: the section is a new element, and the old
  // run's completion (its deadline fires ~5 s later) must not reach it.
  ASSERT_TRUE(ui_test_utils::NavigateToURL(
      browser(), GURL("chrome://settings/appearance")));
  content::WebContents* reattached = OpenSystemSettings();
  EXPECT_EQ("clean", RunInSection(reattached, R"(
      // Wait out the old run's deadline, then assert nothing was painted here.
      for (let i = 0; i < 70; i++) await new Promise(r => setTimeout(r, 100));
      if (!$('roamuxProxyDiagFreshness').hidden) return 'freshness-shown';
      if (text('roamuxProxyDiagLookupText') !== '') {
        return 'lookup-painted: ' + text('roamuxProxyDiagLookupText');
      }
      if (text('roamuxProxyDiagRequestText') !== '') {
        return 'request-painted: ' + text('roamuxProxyDiagRequestText');
      }
      return 'clean';
  )"));
}

// The rendering contract across several real outcomes: every one is copy, none
// is a token, and no parameterised string is left with an unfilled $1.
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       NoOutcomeEverRendersAsARawToken) {
  net::test_server::EmbeddedTestServer target;
  ASSERT_TRUE(target.Start());
  redirect_target_ = target.GetURL("elsewhere.example", "/landing");

  // The fixture uses single-hop proxies. M159 also rejects multi-hop
  // chains in builds without ENABLE_BRACKETED_PROXY_URIS. A no_response
  // result would require completion without either a status or an error.
  struct Case {
    const char* what;
    bool use_proxy;
    bool direct;
    const char* path;
  } kCases[] = {
      {"ok via a proxy", true, false, "/marker"},
      {"direct", false, true, "/marker"},
      {"a reported redirect", false, true, "/redirect"},
      {"ok_with_status (404)", false, true, "/notfound"},
      {"body_too_large", false, true, "/big"},
  };
  for (const Case& test_case : kCases) {
    if (test_case.use_proxy) {
      SetManualProxy(proxy_);
    } else if (test_case.direct) {
      prefs()->Set(proxy_config::prefs::kProxy,
                   base::Value(ProxyConfigDictionary::CreateDirect()));
    }
    content::WebContents* web_contents = OpenSystemSettings();
    const std::string body =
        base::StringPrintf(R"(
        const url = $('roamuxProxyDiagUrl');
        url.value = '%s';
        url.dispatchEvent(new CustomEvent('input'));
        await settle();
        $('roamuxProxyDiagRun').click();
        if (!await waitUntil(settled)) return 'never-settled';
        return text('roamuxProxyDiagLookupText') + ' || ' +
               text('roamuxProxyDiagRequestText');
    )",
                           DestinationUrl(test_case.path).spec().c_str());
    const std::string rendered = RunInSection(web_contents, body);
    SCOPED_TRACE(std::string(test_case.what) + ": " + rendered);
    EXPECT_NE("never-settled", rendered);
    // Both lines must actually say something, and the parameterised copy must
    // have carried its value (a port number or a URL, never a bare sentence).
    const size_t separator = rendered.find(" || ");
    ASSERT_NE(std::string::npos, separator) << rendered;
    EXPECT_GT(separator, 0u) << "the lookup line is empty";
    EXPECT_GT(rendered.size(), separator + 4) << "the request line is empty";
    if (std::string(test_case.what) == std::string("a reported redirect")) {
      EXPECT_NE(std::string::npos, rendered.find(redirect_target_.spec()))
          << "the redirect copy must carry its target";
    }
    // Only the tokens that CANNOT occur in English copy: "redirected" and
    // "interrupted" are real words the strings legitimately use, so the
    // underscore-bearing token forms plus the placeholder are what a leak looks
    // like here. (roamux/test/proxy_diagnostics_unittest.cc's
    // EveryEmittedReasonIsInTheClosedTokenSet is what guards the set itself.)
    for (const char* token :
         {"ok_with_status", "multi_proxy_chain", "auth_required",
          "proxy_unreachable", "timed_out", "body_too_large", "invalid_url",
          "failed_generic", "no_response", "$1", "undefined", "null"}) {
      EXPECT_EQ(std::string::npos, rendered.find(token)) << token;
    }
  }
}

// N12's regression: running an address the browser canonicalises (no trailing
// slash typed) must NOT come back marked obsolete.
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       ACanonicalisedUrlDoesNotMakeItsOwnResultObsolete) {
  SetManualProxy(proxy_);
  content::WebContents* web_contents = OpenSystemSettings();
  // "http://origin.example:PORT" with no path: the browser answers with ".../".
  const std::string typed =
      DestinationUrl().GetWithEmptyPath().spec();  // ends with '/'
  const std::string without_slash = typed.substr(0, typed.size() - 1);
  const std::string body = base::StringPrintf(R"(
      const url = $('roamuxProxyDiagUrl');
      url.value = '%s';
      url.dispatchEvent(new CustomEvent('input'));
      await settle();
      $('roamuxProxyDiagRun').click();
      if (!await waitUntil(settled)) return 'never-settled';
      return $('roamuxProxyDiagStale').hidden ? 'fresh' : 'wrongly-obsolete';
  )",
                                              without_slash.c_str());
  EXPECT_EQ("fresh", RunInSection(web_contents, body))
      << "the canonicalised answer is about the address that was typed";
}

// Detach and REATTACH the same element while a run is in flight: the queued
// answer must not paint into it.
// Records every WebUI promise answer that carries a runId, with whether it
// arrived after `window.__reattached` was set — so a test can prove an old
// answer WAS delivered to the page, after the point that matters, rather than
// inferring it from nothing appearing.
constexpr char kRecordAnswers[] = R"(
      window.__answers = [];
      window.__reattached = false;
      const original = window.cr.webUIResponse;
      window.cr.webUIResponse = (id, ok, response) => {
        if (response && typeof response.runId === 'number') {
          window.__answers.push({runId: response.runId,
                                 afterReattach: window.__reattached,
                                 reason: response.request.reason});
        }
        return original(id, ok, response);
      };
)";

// Detach and REATTACH the same element while a run is in flight — in the same
// task, so the answer to the cancel that disconnectedCallback sends is
// deterministically delivered AFTER reattachment. It must not paint.
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       AQueuedAnswerDoesNotPaintTheSameElementAfterReattach) {
  SetPacProxy(origin_.GetURL("origin.example", "/hang").spec(),
              /*mandatory=*/true);
  content::WebContents* web_contents = OpenSystemSettings();
  const std::string body = std::string(kRecordAnswers) +
                           base::StringPrintf(R"(
      const url = $('roamuxProxyDiagUrl');
      url.value = '%s';
      url.dispatchEvent(new CustomEvent('input'));
      await settle();
      $('roamuxProxyDiagRun').click();
      await settle();
      if ($('roamuxProxyDiagStop').disabled) return 'not-running';
      // Same task: no yield between removal and re-insertion.
      const parent = section.parentNode;
      const next = section.nextSibling;
      parent.removeChild(section);
      parent.insertBefore(section, next);
      window.__reattached = true;
      if (!await waitUntil(() => window.__answers.length > 0)) {
        return 'old-answer-never-delivered';
      }
      if (!window.__answers[0].afterReattach) return 'delivered-too-early';
      await settle();
      if (!$('roamuxProxyDiagFreshness').hidden) return 'freshness-shown';
      if (text('roamuxProxyDiagRequestText') !== '') {
        return 'painted: ' + text('roamuxProxyDiagRequestText');
      }
      // And the element still works: a fresh run paints.
      $('roamuxProxyDiagRun').click();
      if (!await waitUntil(settled)) return 'reattached-section-is-dead';
      return 'clean';
  )",
                                              DestinationUrl().spec().c_str());
  EXPECT_EQ("clean", RunInSection(web_contents, body));
}

// Page-level replacement: Stop run 1 and start run 2 in the same task. Run 1's
// "interrupted" answer is delivered after run 2 began, and must not paint; run
// 2's own answer is what the section shows.
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       AnOlderRunsAnswerDoesNotPaintOverItsReplacement) {
  SetPacProxy(origin_.GetURL("origin.example", "/hang").spec(),
              /*mandatory=*/true);
  content::WebContents* web_contents = OpenSystemSettings();
  const std::string body = std::string(kRecordAnswers) +
                           base::StringPrintf(R"(
      const url = $('roamuxProxyDiagUrl');
      url.value = '%s';
      url.dispatchEvent(new CustomEvent('input'));
      await settle();
      $('roamuxProxyDiagRun').click();
      await settle();
      $('roamuxProxyDiagStop').click();
      $('roamuxProxyDiagRun').click();
      window.__reattached = true;  // here: "after the replacement started"
      if (!await waitUntil(() => window.__answers.some(a => a.runId === 1))) {
        return 'run-1-answer-never-delivered';
      }
      const first = window.__answers.find(a => a.runId === 1);
      if (!first.afterReattach) return 'run-1-delivered-before-replacement';
      if (first.reason !== 'interrupted') return 'run-1-reason: ' + first.reason;
      // Run 2 hangs on the PAC and ends at the deadline.
      if (!await waitUntil(settled)) return 'run-2-never-settled';
      return text('roamuxProxyDiagRequestText');
  )",
                                              DestinationUrl().spec().c_str());
  const std::string rendered = RunInSection(web_contents, body);
  EXPECT_EQ(std::string::npos, rendered.find("Stopped"))
      << "run 1's interrupted answer painted over run 2: " << rendered;
  EXPECT_NE(std::string::npos, rendered.find("time allowed"))
      << "the section shows run 2's own (timed-out) answer: " << rendered;
}

// The whole rendering contract, directly: every reason the classifier can emit,
// with and without its parameter, renders as non-empty copy that is never a raw
// token and never leaves $1 unfilled — and parameterised copy carries its
// value.
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       EveryReasonRendersAsCompleteCopy) {
  content::WebContents* web_contents = OpenSystemSettings();
  EXPECT_EQ("ok", RunInSection(web_contents, R"(
      const reasons = ['ok', 'ok_with_status', 'direct', 'multi_proxy_chain',
                       'auth_required', 'proxy_unreachable', 'timed_out',
                       'interrupted', 'redirected', 'body_too_large',
                       'invalid_url', 'failed_generic', 'no_response'];
      const parameterised = ['ok_with_status', 'proxy_unreachable',
                             'redirected', 'failed_generic'];
      for (const reason of reasons) {
        const detail = 'DETAIL-' + reason;
        const rendered = section.readoutText_(
            {state: 'failed', reason: reason, detail: detail}, false);
        if (!rendered) return 'empty: ' + reason;
        if (rendered.includes('$1')) return 'unfilled: ' + reason;
        if (/[a-z]+_[a-z_]+/.test(rendered.replace(detail, ''))) {
          return 'token-like text for ' + reason + ': ' + rendered;
        }
        if (parameterised.includes(reason) && !rendered.includes(detail)) {
          return 'parameter missing for ' + reason + ': ' + rendered;
        }
        // Even an EMPTY detail must not leave the placeholder behind.
        const bare = section.readoutText_(
            {state: 'failed', reason: reason, detail: ''}, false);
        if (!bare || bare.includes('$1')) return 'bare broken: ' + reason;
      }
      return 'ok';
  )"));
}

// The auth_required rendering, in the DOM: its copy must tell the user to open
// the address in a tab rather than offering to answer the prompt for them.
IN_PROC_BROWSER_TEST_F(RoamuxProxyDiagnosticsDomTest,
                       AnAuthenticatingProxyRendersItsOwnExplanation) {
  net::test_server::EmbeddedTestServer auth_proxy;
  net::test_server::RegisterProxyBasicAuthHandler(auth_proxy, "user", "pass");
  ASSERT_TRUE(auth_proxy.Start());
  SetManualProxy(auth_proxy);
  content::WebContents* web_contents = OpenSystemSettings();
  const std::string body = base::StringPrintf(R"(
      const url = $('roamuxProxyDiagUrl');
      url.value = '%s';
      url.dispatchEvent(new CustomEvent('input'));
      await settle();
      $('roamuxProxyDiagRun').click();
      if (!await waitUntil(settled)) return 'never-settled';
      return text('roamuxProxyDiagRequestText');
  )",
                                              DestinationUrl().spec().c_str());
  const std::string rendered = RunInSection(web_contents, body);
  EXPECT_NE(std::string::npos, rendered.find("username and password"))
      << rendered;
  EXPECT_NE(std::string::npos, rendered.find("open the address in a tab"))
      << "the copy must point at the browsing path, not offer to authenticate: "
      << rendered;
  EXPECT_EQ(std::string::npos, rendered.find("auth_required")) << rendered;
}

}  // namespace
}  // namespace roamux
