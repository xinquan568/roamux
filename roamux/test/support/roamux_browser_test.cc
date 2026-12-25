// SPDX-License-Identifier: Apache-2.0
#include "roamux/test/support/roamux_browser_test.h"

#include "base/command_line.h"
#include "base/strings/strcat.h"
#include "chrome/browser/feedback/feedback_uploader_factory_chrome.h"
#include "chrome/browser/prefs/session_startup_pref.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "components/keyed_service/content/browser_context_keyed_service_factory.h"
#include "components/variations/variations_switches.h"
#include "content/public/test/browser_test_utils.h"
#include "content/public/test/url_loader_interceptor.h"
#include "url/gurl.h"

namespace roamux::test {

std::string WebUiScript(std::string_view body) {
  return base::StrCat({R"(
    (async () => {
      function deepQuery(selector, root = document) {
        const direct = root.querySelector(selector);
        if (direct) return direct;
        for (const el of root.querySelectorAll('*')) {
          if (!el.shadowRoot) continue;
          const hit = deepQuery(selector, el.shadowRoot);
          if (hit) return hit;
        }
        return null;
      }
      // A parallel test window can occlude this page and suspend animation
      // frames. Keep yielding to renderer tasks while hidden.
      function nextRender() {
        if (document.hidden) return scheduler.yield();
        return new Promise(resolve => {
          const finish = () => {
            cancelAnimationFrame(frame);
            document.removeEventListener('visibilitychange', finish);
            resolve();
          };
          const frame = requestAnimationFrame(finish);
          document.addEventListener('visibilitychange', finish);
        });
      }
      async function waitUntil(predicate, timeoutMs = 10000) {
        const deadline = performance.now() + timeoutMs;
        do {
          if (predicate()) return true;
          await nextRender();
        } while (performance.now() < deadline);
        return false;
      }
  )",
                       body, "\n})()"});
}

std::string WaitForIdScript(std::string_view id) {
  return WebUiScript(
      content::JsReplace("return waitUntil(() => deepQuery('#' + $1));", id));
}

std::string HasIdScript(std::string_view id) {
  return WebUiScript(content::JsReplace("return !!deepQuery('#' + $1);", id));
}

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
