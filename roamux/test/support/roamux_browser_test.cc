// SPDX-License-Identifier: Apache-2.0
#include "roamux/test/support/roamux_browser_test.h"

#include "base/command_line.h"
#include "chrome/browser/feedback/feedback_uploader_factory_chrome.h"
#include "chrome/browser/prefs/session_startup_pref.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "components/keyed_service/content/browser_context_keyed_service_factory.h"
#include "components/variations/variations_switches.h"
#include "content/public/test/url_loader_interceptor.h"
#include "url/gurl.h"

namespace roamux::test {

void SuppressFeedbackUploaderForTesting(content::BrowserContext* context) {
  // A null TestingFactory installs a factory returning a null service
  // (keyed_service_templated_factory.cc: "If the factory is null, install a
  // factory returning a null service"). The null association persists, so a
  // later GetForBrowserContext() returns nullptr rather than constructing the
  // uploader.
  feedback::FeedbackUploaderFactoryChrome::GetInstance()->SetTestingFactory(
      context, BrowserContextKeyedServiceFactory::TestingFactory());
}

RoamuxBrowserTest::RoamuxBrowserTest() {
  DisableWebUIToolbarFeatures(webui_toolbar_disables_);
}

RoamuxBrowserTest::~RoamuxBrowserTest() = default;

void RoamuxBrowserTest::SetUpCommandLine(base::CommandLine* command_line) {
  InProcessBrowserTest::SetUpCommandLine(command_line);
  // roam-240: see the header comment. The upstream constant keeps the guard
  // rename-safe at uprevs.
  command_line->AppendSwitch(
      variations::switches::kDisableFieldTrialTestingConfig);
}

void RoamuxBrowserTest::SetUpBrowserContextKeyedServices(
    content::BrowserContext* context) {
  InProcessBrowserTest::SetUpBrowserContextKeyedServices(context);
  SuppressFeedbackUploaderForTesting(context);
}

RoamuxSessionRestoreTest::RoamuxSessionRestoreTest()
    : interceptor_(
          content::URLLoaderInterceptor::ServeFilesFromDirectoryAtOrigin(
              "chrome/test/data",
              RestorePage("/"))) {}

RoamuxSessionRestoreTest::~RoamuxSessionRestoreTest() = default;

void RoamuxSessionRestoreTest::SetUpOnMainThread() {
  RoamuxBrowserTest::SetUpOnMainThread();
  SessionStartupPref::SetStartupPref(
      browser()->GetProfile(), SessionStartupPref(SessionStartupPref::LAST));
}

void RoamuxSessionRestoreTest::TearDownOnMainThread() {
  interceptor_.reset();
  RoamuxBrowserTest::TearDownOnMainThread();
}

// static
GURL RoamuxSessionRestoreTest::RestorePage(std::string_view path) {
  return GURL("https://restore.test/").Resolve(path);
}

}  // namespace roamux::test
