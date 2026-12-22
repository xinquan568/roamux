// SPDX-License-Identifier: Apache-2.0
// roam-324 slice 1: the pure half of the proxy diagnostics — test-URL
// validation, the plural "resolved proxy list" rendering, and the
// precedence-ordered classification of a test request. Every row of the frozen
// plan's twelve-rule table has a case here, plus the boundary statuses.

#include "roamux/browser/proxy/proxy_diagnostics.h"

#include <optional>
#include <string>

#include "build/buildflag.h"
#include "net/base/net_errors.h"
#include "net/base/proxy_chain.h"
#include "net/base/proxy_server.h"
#include "net/net_buildflags.h"
#include "net/proxy_resolution/proxy_info.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace roamux::proxy {
namespace {

// ---- test URL validation ---------------------------------------------------

TEST(ProxyDiagnosticsTest, AcceptsHttpAndHttpsUrls) {
  for (const char* raw : {"http://example.com/", "https://example.com/path?q=1",
                          "https://example.com:8443/"}) {
    const TestUrlOutcome outcome = ValidateTestUrl(raw);
    ASSERT_TRUE(outcome.ok) << raw << ": " << outcome.reason;
    EXPECT_TRUE(outcome.url.is_valid()) << raw;
  }
}

TEST(ProxyDiagnosticsTest, RejectsNonHttpSchemesAndMalformedUrls) {
  for (const char* raw :
       {"", "example.com", "ftp://example.com/", "file:///etc/hosts",
        "data:text/plain,hi", "chrome://settings", "http://"}) {
    const TestUrlOutcome outcome = ValidateTestUrl(raw);
    EXPECT_FALSE(outcome.ok) << raw;
    EXPECT_EQ("invalid_url", outcome.reason) << raw;
  }
}

// CHARACTERISATION: an extra slash after the scheme is collapsed by GURL, which
// takes the next segment as the host — upstream asserts the same in
// url/gurl_unittest.cc:120
// ("http:///HOSTNAME.com" -> "http://hostname.com/"). So this is a real
// destination, not a malformed URL, and the validator must not pretend
// otherwise.
TEST(ProxyDiagnosticsTest, AnExtraSlashIsCollapsedIntoTheHost) {
  const TestUrlOutcome outcome = ValidateTestUrl("https:///path");
  ASSERT_TRUE(outcome.ok) << outcome.reason;
  EXPECT_EQ("path", outcome.url.host());
}

TEST(ProxyDiagnosticsTest, RejectsCredentialsWhitespaceAndControlCharacters) {
  for (const char* raw :
       {"http://user:pass@example.com/", "http://user@example.com/",
        "http://exa mple.com/", "http://example.com/\n",
        "http://example.com/\r\n", " http://example.com/",
        "http://example.com/%0A", "http://exa\x01mple.com/"}) {
    const TestUrlOutcome outcome = ValidateTestUrl(raw);
    EXPECT_FALSE(outcome.ok) << raw;
    EXPECT_EQ("invalid_url", outcome.reason) << raw;
  }
}

// ---- the resolved proxy list (plural by design) ----------------------------

TEST(ProxyDiagnosticsTest, DescribesASingleProxyAndAList) {
  net::ProxyInfo single;
  single.UseNamedProxy("proxy.example:8080");
  ReadoutResult result = ClassifyLookup(net::OK, single);
  EXPECT_EQ(ReadoutState::kOk, result.state);
  EXPECT_EQ("ok", result.reason);
  EXPECT_EQ("PROXY proxy.example:8080", result.detail);

  net::ProxyInfo list;
  list.UsePacString("PROXY a.example:1;PROXY b.example:2;DIRECT");
  result = ClassifyLookup(net::OK, list);
  EXPECT_EQ(ReadoutState::kOk, result.state);
  EXPECT_EQ("ok", result.reason);
  EXPECT_EQ("PROXY a.example:1;PROXY b.example:2;DIRECT", result.detail)
      << "the list stays plural: fallback entries are part of the answer";
}

TEST(ProxyDiagnosticsTest, DescribesDirectAsItsOwnReason) {
  net::ProxyInfo direct;
  direct.UseDirect();
  const ReadoutResult result = ClassifyLookup(net::OK, direct);
  EXPECT_EQ(ReadoutState::kOk, result.state);
  EXPECT_EQ("direct", result.reason);
  EXPECT_EQ("DIRECT", result.detail);
}

TEST(ProxyDiagnosticsTest, MultiProxyChainGetsItsOwnReasonNotAFlattenedString) {
  const net::ProxyChain chain({
      net::ProxyServer::FromSchemeHostAndPort(net::ProxyServer::SCHEME_HTTPS,
                                              "a.example", 443),
      net::ProxyServer::FromSchemeHostAndPort(net::ProxyServer::SCHEME_HTTPS,
                                              "b.example", 443),
  });
  // M159 rejects multi-hop chains when bracketed proxy URIs are disabled.
  if (!BUILDFLAG(ENABLE_BRACKETED_PROXY_URIS)) {
    EXPECT_FALSE(chain.IsValid());
    return;
  }
  ASSERT_TRUE(chain.IsValid());
  net::ProxyInfo multi;
  multi.UseProxyChain(chain);
  ASSERT_TRUE(multi.ContainsMultiProxyChain());
  const ReadoutResult result = ClassifyLookup(net::OK, multi);
  EXPECT_EQ(ReadoutState::kOk, result.state);
  EXPECT_EQ("multi_proxy_chain", result.reason)
      << "a chain a PAC string cannot express must not be flattened into one";
}

TEST(ProxyDiagnosticsTest, LookupFailuresAreClassifiedNotDescribed) {
  ReadoutResult result = ClassifyLookup(net::ERR_ABORTED, std::nullopt);
  EXPECT_EQ(ReadoutState::kInterrupted, result.state);
  EXPECT_EQ("interrupted", result.reason);

  result = ClassifyLookup(net::ERR_MANDATORY_PROXY_CONFIGURATION_FAILED,
                          std::nullopt);
  EXPECT_EQ(ReadoutState::kFailed, result.state);
  EXPECT_EQ("failed_generic", result.reason);
  EXPECT_NE(std::string::npos,
            result.detail.find("ERR_MANDATORY_PROXY_CONFIGURATION_FAILED"));
}

// ---- the twelve-rule classification, in precedence order -------------------

ReadoutResult Classify(int net_error,
                       std::optional<int> status,
                       const char* redirect_target = "") {
  return ClassifyTestRequest(net_error, status, GURL(redirect_target));
}

TEST(ProxyDiagnosticsTest, Rule1_AnObserved407WinsOverEverythingLater) {
  for (int error :
       {net::OK, net::ERR_TUNNEL_CONNECTION_FAILED, net::ERR_ABORTED,
        net::ERR_TIMED_OUT, net::ERR_INSUFFICIENT_RESOURCES}) {
    const ReadoutResult result = Classify(error, 407);
    EXPECT_EQ(ReadoutState::kFailed, result.state) << error;
    EXPECT_EQ("auth_required", result.reason) << net::ErrorToShortString(error);
  }
}

TEST(ProxyDiagnosticsTest, Rules2To4_TransportErrorsBeatAStatus) {
  ReadoutResult result = Classify(net::ERR_INSUFFICIENT_RESOURCES, 200);
  EXPECT_EQ(ReadoutState::kFailed, result.state);
  EXPECT_EQ("body_too_large", result.reason);

  result = Classify(net::ERR_TIMED_OUT, 200);
  EXPECT_EQ(ReadoutState::kTimedOut, result.state);
  EXPECT_EQ("timed_out", result.reason);

  result = Classify(net::ERR_ABORTED, 200);
  EXPECT_EQ(ReadoutState::kInterrupted, result.state);
  EXPECT_EQ("interrupted", result.reason);
}

TEST(ProxyDiagnosticsTest, Rule5_ARecordedRedirectIsReportedWithItsTarget) {
  const ReadoutResult result =
      Classify(net::ERR_FAILED, 302, "https://elsewhere.example/");
  EXPECT_EQ(ReadoutState::kFailed, result.state);
  EXPECT_EQ("redirected", result.reason);
  EXPECT_EQ("https://elsewhere.example/", result.detail)
      << "the string takes the target as $1, so it must always be present";
}

TEST(ProxyDiagnosticsTest, Rules6And7_StatusesThatCompleted) {
  ReadoutResult result = Classify(net::OK, 204);
  EXPECT_EQ(ReadoutState::kOk, result.state);
  EXPECT_EQ("ok", result.reason);

  // A 3xx with no recorded target is reported as the status it is, never as a
  // redirect.
  result = Classify(net::OK, 304);
  EXPECT_EQ(ReadoutState::kOk, result.state);
  EXPECT_EQ("ok_with_status", result.reason);
  EXPECT_EQ("304", result.detail);

  for (int status : {100, 403, 500, 599}) {
    result = Classify(net::OK, status);
    EXPECT_EQ(ReadoutState::kOk, result.state) << status;
    EXPECT_EQ("ok_with_status", result.reason) << status;
  }
}

TEST(ProxyDiagnosticsTest, Rule8_AStatusPlusAnErrorIsAFailureThatKeepsIt) {
  const ReadoutResult result = Classify(net::ERR_CONNECTION_RESET, 200);
  EXPECT_EQ(ReadoutState::kFailed, result.state);
  EXPECT_EQ("failed_generic", result.reason);
  EXPECT_NE(std::string::npos, result.detail.find("200"));
  EXPECT_NE(std::string::npos, result.detail.find("ERR_CONNECTION_RESET"));
}

TEST(ProxyDiagnosticsTest, Rules9And11_NothingToName) {
  ReadoutResult result = Classify(net::OK, 600);
  EXPECT_EQ(ReadoutState::kFailed, result.state);
  EXPECT_EQ("no_response", result.reason) << "a status outside [100,599]";
  EXPECT_EQ("600", result.detail);

  result = Classify(net::OK, 99);
  EXPECT_EQ("no_response", result.reason);

  result = Classify(net::OK, std::nullopt);
  EXPECT_EQ(ReadoutState::kFailed, result.state);
  EXPECT_EQ("no_response", result.reason)
      << "net::OK has no explanatory name, so failed_generic would invent one";
}

TEST(ProxyDiagnosticsTest, Rule10_ProxyErrorsCollapseWithTheirNameKept) {
  for (int error :
       {net::ERR_PROXY_CONNECTION_FAILED, net::ERR_PROXY_AUTH_UNSUPPORTED,
        net::ERR_TUNNEL_CONNECTION_FAILED}) {
    const ReadoutResult result = Classify(error, std::nullopt);
    EXPECT_EQ(ReadoutState::kFailed, result.state);
    EXPECT_EQ("proxy_unreachable", result.reason)
        << net::ErrorToShortString(error);
    EXPECT_EQ(net::ErrorToShortString(error), result.detail)
        << "the neutral copy is rendered beside this name, so nothing is lost";
  }
}

TEST(ProxyDiagnosticsTest, Rule12_AnythingElseIncludingErrFailed) {
  ReadoutResult result = Classify(net::ERR_FAILED, std::nullopt);
  EXPECT_EQ(ReadoutState::kFailed, result.state);
  EXPECT_EQ("failed_generic", result.reason)
      << "a dead network-service pipe is not attributable to the proxy";
  EXPECT_EQ("ERR_FAILED", result.detail);

  result = Classify(net::ERR_PROXY_CERTIFICATE_INVALID, std::nullopt);
  EXPECT_EQ("failed_generic", result.reason) << "deliberately outside rule 10";
  EXPECT_EQ("ERR_PROXY_CERTIFICATE_INVALID", result.detail);

  result = Classify(net::ERR_NAME_NOT_RESOLVED, std::nullopt);
  EXPECT_EQ("failed_generic", result.reason);
}

TEST(ProxyDiagnosticsTest, Rule8PrecedesRule9_AnOutOfRangeStatusWithAnError) {
  // A status that arrived alongside an error is a failure that keeps BOTH,
  // whatever the status was — the range check must not steal it.
  const ReadoutResult result = Classify(net::ERR_CONNECTION_RESET, 600);
  EXPECT_EQ(ReadoutState::kFailed, result.state);
  EXPECT_EQ("failed_generic", result.reason);
  EXPECT_NE(std::string::npos, result.detail.find("600"));
  EXPECT_NE(std::string::npos, result.detail.find("ERR_CONNECTION_RESET"));
}

// An undefined error code IS testable, as long as the formatter is guarded:
// net::ErrorToShortString hits DUMP_WILL_BE_NOTREACHED (fatal in this build)
// for a code it has no name for, so the classifier asks net::IsOkOrDefinedError
// first and falls back to the number.
TEST(ProxyDiagnosticsTest, AnUndefinedErrorCodeIsReportedByItsNumber) {
  const ReadoutResult result = Classify(-99999, std::nullopt);
  EXPECT_EQ(ReadoutState::kFailed, result.state);
  EXPECT_EQ("failed_generic", result.reason);
  EXPECT_EQ("-99999", result.detail)
      << "no crash, and nothing as useless to a user as \"<unknown>\"";
}

// And every error we can actually be handed has a name, so a parameterised
// string never renders an empty $1. This is a sample, not a proof over every
// value.
TEST(ProxyDiagnosticsTest, EveryErrorWeCanBeHandedHasAName) {
  for (int error : {net::ERR_FAILED, net::ERR_CONNECTION_RESET,
                    net::ERR_NAME_NOT_RESOLVED, net::ERR_CERT_DATE_INVALID,
                    net::ERR_PROXY_CERTIFICATE_INVALID, net::ERR_UNEXPECTED}) {
    const ReadoutResult result = Classify(error, std::nullopt);
    EXPECT_FALSE(result.detail.empty()) << error;
    EXPECT_EQ(std::string::npos, result.detail.find("unknown")) << error;
    EXPECT_EQ(std::string::npos, result.detail.find("$1")) << error;
  }
}

TEST(ProxyDiagnosticsTest, AnEmptyProxyInfoIsNotAResult) {
  net::ProxyInfo empty;
  const ReadoutResult result = ClassifyLookup(net::OK, empty);
  EXPECT_EQ(ReadoutState::kFailed, result.state);
  EXPECT_EQ("no_response", result.reason);
}

TEST(ProxyDiagnosticsTest, AListBeginningWithDirectIsStillAList) {
  net::ProxyInfo mixed;
  mixed.UsePacString("DIRECT;PROXY a.example:1");
  const ReadoutResult result = ClassifyLookup(net::OK, mixed);
  EXPECT_EQ(ReadoutState::kOk, result.state);
  EXPECT_EQ("ok", result.reason)
      << "direct-FIRST is not direct-only: the fallback proxy is part of the "
         "answer and must not be hidden behind the DIRECT reason";
  EXPECT_EQ("DIRECT;PROXY a.example:1", result.detail);
}

// Every reason the classifier can emit must be one of the thirteen the page has
// a string for — asserted here so a new token cannot ship without its copy.
TEST(ProxyDiagnosticsTest, EveryEmittedReasonIsInTheClosedTokenSet) {
  const std::set<std::string> kTokens = {"ok",
                                         "ok_with_status",
                                         "direct",
                                         "multi_proxy_chain",
                                         "auth_required",
                                         "proxy_unreachable",
                                         "timed_out",
                                         "interrupted",
                                         "redirected",
                                         "body_too_large",
                                         "invalid_url",
                                         "failed_generic",
                                         "no_response"};
  const int kErrors[] = {net::OK,
                         net::ERR_FAILED,
                         net::ERR_ABORTED,
                         net::ERR_TIMED_OUT,
                         net::ERR_INSUFFICIENT_RESOURCES,
                         net::ERR_PROXY_CONNECTION_FAILED,
                         net::ERR_PROXY_AUTH_UNSUPPORTED,
                         net::ERR_TUNNEL_CONNECTION_FAILED,
                         net::ERR_PROXY_CERTIFICATE_INVALID,
                         net::ERR_CONNECTION_RESET,
                         net::ERR_NAME_NOT_RESOLVED};
  for (int error : kErrors) {
    for (std::optional<int> status :
         {std::optional<int>(), std::optional<int>(99), std::optional<int>(200),
          std::optional<int>(302), std::optional<int>(407),
          std::optional<int>(500), std::optional<int>(600)}) {
      for (const char* target : {"", "https://elsewhere.example/"}) {
        const ReadoutResult result =
            ClassifyTestRequest(error, status, GURL(target));
        EXPECT_TRUE(kTokens.count(result.reason))
            << "unmapped reason '" << result.reason << "' for "
            << net::ErrorToShortString(error);
        EXPECT_NE(ReadoutState::kIdle, result.state);
        EXPECT_NE(ReadoutState::kRunning, result.state);
      }
    }
  }
}

}  // namespace
}  // namespace roamux::proxy
