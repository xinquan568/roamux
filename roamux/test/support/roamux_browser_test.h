// SPDX-License-Identifier: Apache-2.0
// roam-99: overlay browsertests must not depend on the upstream WebUI-toolbar
// experiment. browser_tests' default field-trial testing config enables one of
// its sub-features (WebUIReloadButtonStudy at pin M149), which arms
// WaitUntilInitialWebUIPaintAndFlushMetricsForTesting at every browser start —
// a wait on a surface the overlay never uses, and a hang whenever that
// surface's resources break (as roam-94's rename rebuild showed). Overlay test
// setup therefore disables the whole IsWebUIToolbarEnabled() OR-set plus the
// independent process-overhead wait trigger.
//
// Mechanism note: BrowserTestBase DCHECKs against a bare --disable-features
// switch (browser_test_base.cc) — feature overrides in browser tests must ride
// base::test::ScopedFeatureList, initialized BEFORE SetUp() (i.e. in the
// fixture constructor). ScopedFeatureList overrides win over the field-trial
// testing config.
//
// HEADER-ONLY helper on purpose: the overlay's WebUI mocha fixtures are
// compiled into upstream browser_tests, where adding a roamux link dependency
// is not an option. Fixtures on foreign hierarchies (ProfilePickerTestBase,
// WebUIMochaBrowserTest, ...) hold their own ScopedFeatureList member and call
// DisableWebUIToolbarFeatures on it from their constructor;
// InProcessBrowserTest fixtures simply derive RoamuxBrowserTest.

#ifndef ROAMUX_TEST_SUPPORT_ROAMUX_BROWSER_TEST_H_
#define ROAMUX_TEST_SUPPORT_ROAMUX_BROWSER_TEST_H_

#include <memory>
#include <string>
#include <string_view>

#include "base/test/scoped_feature_list.h"
#include "chrome/test/base/in_process_browser_test.h"

class GURL;

namespace content {
class BrowserContext;
class URLLoaderInterceptor;
}  // namespace content

namespace roamux::test {

// Runs a WebUI test body in an async function with deepQuery(selector) across
// open shadow roots and waitUntil(predicate) bounded by a render deadline.
std::string WebUiScript(std::string_view body);
std::string WaitForIdScript(std::string_view id);
// Query once after a stock sibling from the same render has appeared.
std::string HasIdScript(std::string_view id);

// The pin's chrome-side WebUI-toolbar feature set — features::kInitialWebUI,
// features::kWebUIToolbar, and every sub-feature OR'd inside
// IsWebUIToolbarEnabled() (chrome/browser/ui/ui_features.cc), which is the sole
// wait trigger in webui_test_utils.cc at pin M159 (M149's independent
// kWebUIToolbarProcessOverheadExperiment was removed upstream). PIN-RELATIVE:
// re-derive from the pin's IsWebUIToolbarEnabled() definition at every uprev
// (the roam-99 env-guard browsertest fails loudly if the gate is reachable
// again).
inline constexpr char kRoamuxDisabledWebUIToolbarFeatures[] =
    "InitialWebUI,WebUIToolbar,WebUIReloadButton,WebUISplitTabsButton,"
    "WebUIHomeButton,WebUILocationBar,WebUIBackForwardButton,"
    "WebUIPinnedToolbarActions,WebUIExtensionsContainer,WebUIAvatarButton,"
    "WebUIMediaButton,WebUIAppMenuButton,WebUIBatterySaverButton,"
    "WebUIPerformanceInterventionButton,WebUIGlicButton";

// Call from a fixture CONSTRUCTOR on a fixture-owned ScopedFeatureList.
inline void DisableWebUIToolbarFeatures(
    base::test::ScopedFeatureList& feature_list) {
  feature_list.InitFromCommandLine(
      /*enable_features=*/"",
      /*disable_features=*/kRoamuxDisabledWebUIToolbarFeatures);
}

// roam-223: install an empty testing factory for FeedbackUploaderChrome on
// |context|, so the service is never constructed for a browser-test profile.
// Its constructor posts a {MayBlock, BEST_EFFORT, BLOCK_SHUTDOWN} task that can
// sit queued-but-not-running at shutdown and stall CompleteShutdown (the
// attributed roam-201/roam-223 teardown stall). Upstream already suppresses the
// service for TestingProfile-based unit tests via ServiceIsNULLWhileTesting(),
// which browser tests do not reach.
//
// Call from SetUpBrowserContextKeyedServices() — the upstream hook dispatched
// immediately before each profile's keyed services are created. Fixtures
// deriving RoamuxBrowserTest get this for free; fixtures on foreign hierarchies
// (ProfilePickerTestBase, WebUIMochaBrowserTest, ...) call it from their own
// override, as with DisableWebUIToolbarFeatures above.
//
// Declared here but defined in the .cc so this header stays include-light for
// the WebUI mocha fixtures compiled into upstream browser_tests.
void SuppressFeedbackUploaderForTesting(content::BrowserContext* context);

// The overlay browsertest base: InProcessBrowserTest with the WebUI-toolbar
// experiment pinned off (constructor-time ScopedFeatureList; body in the .cc —
// chromium-style forbids inline complex constructors) and the feedback uploader
// suppressed (roam-223).
class RoamuxBrowserTest : public InProcessBrowserTest {
 public:
  RoamuxBrowserTest();
  ~RoamuxBrowserTest() override;

 protected:
  // InProcessBrowserTest:
  // roam-240: appends --disable-field-trial-config so every derived suite runs
  // real flag defaults instead of the compiled-in field-trial testing config
  // (1,291 studies at this pin — its VerticalTabs/VerticalTabsLaunch studies
  // masked the E1 gate-mismatch family, roam-234/roam-239). A test that wants
  // an upstream feature opts in explicitly via ScopedFeatureList.
  void SetUpCommandLine(base::CommandLine* command_line) override;
  void SetUpBrowserContextKeyedServices(
      content::BrowserContext* context) override;

 private:
  base::test::ScopedFeatureList webui_toolbar_disables_;
};

// PRE_ tests that restore real pages need the same origin in each process.
// Install the interceptor before browser startup, since session restore can
// start loading tabs before SetUpOnMainThread().
class RoamuxSessionRestoreTest : public RoamuxBrowserTest {
 public:
  RoamuxSessionRestoreTest();
  ~RoamuxSessionRestoreTest() override;

 protected:
  void SetUpOnMainThread() override;
  void TearDownOnMainThread() override;

  static GURL RestorePage(std::string_view path);

 private:
  std::unique_ptr<content::URLLoaderInterceptor> interceptor_;
};

}  // namespace roamux::test

#endif  // ROAMUX_TEST_SUPPORT_ROAMUX_BROWSER_TEST_H_
