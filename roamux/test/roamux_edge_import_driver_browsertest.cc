// SPDX-License-Identifier: Apache-2.0
// roam-20 (I-3.6): the production import driver end-to-end — it runs the
// browser-side carriers (secrets = the roam-16 carry-forward, via the roam-19
// coordinator) for the user-selected items, imports origin storage into the
// destination profile, and reports. Selected secrets are HANDLED (reported),
// not silently skipped. Flag-gated. Models
// roamux_edge_import_coordinator_browsertest.cc.

#include "roamux/browser/importer/roamux_edge_import_driver.h"

#include <string>
#include <vector>

#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/test/scoped_feature_list.h"
#include "base/test/test_future.h"
#include "base/threading/thread_restrictions.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/ui/browser.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/test/base/in_process_browser_test.h"
#include "chrome/test/base/ui_test_utils.h"
#include "components/services/storage/privileged/mojom/indexed_db_control.mojom.h"
#include "components/services/storage/privileged/mojom/indexed_db_control_test.mojom.h"
#include "components/services/storage/public/mojom/local_storage_control.mojom.h"
#include "components/user_data_importer/common/importer_data_types.h"
#include "content/public/browser/storage_partition.h"
#include "content/public/test/browser_test.h"
#include "content/public/test/browser_test_utils.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "net/dns/mock_host_resolver.h"
#include "roamux/browser/importer/edge_import_report.h"
#include "roamux/browser/importer/edge_import_types.h"
#include "roamux/common/roamux_features.h"
#include "roamux/test/support/local_storage_seed_ack.h"
#include "roamux/test/support/local_storage_snapshot_probe.h"
#include "roamux/test/support/roamux_browser_test.h"
#include "roamux/test/support/storage_flush_barrier.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace roamux {
namespace {

constexpr char kReadIdbJs[] = R"(
  new Promise((resolve) => {
    const o = indexedDB.open('rx', 1);
    o.onsuccess = () => {
      const g = o.result.transaction('s', 'readonly').objectStore('s').get('k');
      g.onsuccess = () => { resolve(g.result || '<none>'); o.result.close(); };
    };
    o.onerror = () => resolve('<openfail>');
  })
)";

class RoamuxEdgeImportDriverTestBase : public roamux::test::RoamuxBrowserTest {
 public:
  void SetUpOnMainThread() override {
    host_resolver()->AddRule("*", "127.0.0.1");
    ASSERT_TRUE(embedded_test_server()->Start());
    InProcessBrowserTest::SetUpOnMainThread();
  }

 protected:
  content::WebContents* web() {
    return browser()->tab_strip_model()->GetActiveWebContents();
  }
  content::StoragePartition* partition() {
    return browser()->GetProfile()->GetDefaultStoragePartition();
  }
  base::FilePath EdgeDefaultDir(const base::FilePath& app_data_root) {
    return app_data_root.Append(FILE_PATH_LITERAL("Microsoft Edge"))
        .Append(FILE_PATH_LITERAL("Default"));
  }

  void SeedOriginStorage(const GURL& origin) {
    ASSERT_TRUE(ui_test_utils::NavigateToURL(browser(), origin));
    ASSERT_TRUE(
        content::ExecJs(web(), "localStorage.setItem('auth','lsval');"));
    ASSERT_EQ("ok", content::EvalJs(web(), R"(
      new Promise((resolve, reject) => {
        const o = indexedDB.open('rx', 1);
        o.onupgradeneeded = () => o.result.createObjectStore('s');
        o.onsuccess = () => {
          const db = o.result, tx = db.transaction('s', 'readwrite');
          tx.objectStore('s').put('idbval', 'k');
          tx.oncomplete = () => { db.close(); resolve('ok'); };
          tx.onerror = () => reject('idb');
        };
        o.onerror = () => reject('open');
      }))"));
    // roam-331: acknowledge the local-storage write BEFORE flushing. The
    // renderer's StorageArea::Put is asynchronous, so a Flush issued here can
    // flush nothing and the snapshot below captures an empty LevelDB.
    roamux::test::AcknowledgeLocalStorageEntry(partition(), origin, "auth",
                                               "lsval");

    // Order that queued commit against the directory copy in SnapshotEdgeInto.
    roamux::test::FlushLocalStorageAndWait(partition());

    // IndexedDB is ordered by the awaited tx.oncomplete in the seed JS above
    // (Transaction::CommitPhaseTwo commits the backing store before issuing
    // OnComplete). The path lookup below is NOT a barrier — it returns
    // immediately — so do not treat it as one.
    mojo::Remote<storage::mojom::IndexedDBControlTest> t;
    partition()->GetIndexedDBControl().BindTestInterfaceForTesting(
        t.BindNewPipeAndPassReceiver());
    base::test::TestFuture<const base::FilePath&> p;
    t->GetBaseDataPathForTesting(p.GetCallback());
    ASSERT_FALSE(p.Get().empty());
  }

  void SnapshotEdge(const base::FilePath& app_data_root) {
    SnapshotEdgeInto(app_data_root, EdgeDefaultDir(app_data_root));
  }

  // roam-202: seeds an arbitrary profile directory, so a test can build the
  // Profile 1-only layout the selected-profile propagation must honor.
  void SnapshotEdgeInto(const base::FilePath& app_data_root,
                        const base::FilePath& dst) {
    base::ScopedAllowBlockingForTesting allow_blocking;
    const base::FilePath src = browser()->GetProfile()->GetPath();
    ASSERT_TRUE(base::CreateDirectory(dst));
    ASSERT_TRUE(base::CopyDirectory(
        src.Append(FILE_PATH_LITERAL("Local Storage")),
        dst.Append(FILE_PATH_LITERAL("Local Storage")), true));
    ASSERT_TRUE(base::CopyDirectory(src.Append(FILE_PATH_LITERAL("IndexedDB")),
                                    dst.Append(FILE_PATH_LITERAL("IndexedDB")),
                                    true));
    ASSERT_TRUE(base::WriteFile(
        app_data_root.Append(FILE_PATH_LITERAL("Microsoft Edge"))
            .Append(FILE_PATH_LITERAL("Last Version")),
        "150.0.0.0"));
  }

  // roam-331: verify the SNAPSHOT — the artifact the importer actually reads.
  // Checking the live profile would prove nothing: ReadEdgeLocalStorage opens
  // its own private copy, and SnapshotEdgeInto made a different one. Call this
  // BEFORE ClearOriginStorage, while a failure still points at the seed.
  void VerifySnapshotHasSeed(const base::FilePath& snapshot_profile,
                             const GURL& origin) {
    const roamux::test::SnapshotLocalStorageProbe probe =
        roamux::test::ProbeSnapshotLocalStorage(snapshot_profile, origin,
                                                "auth", "lsval");
    // An empty or partial read is missing-or-unreadable: the reader soft-fails
    // to empty on a missing, locked or corrupt DB, so do not claim which.
    // Print want-vs-observed so a failure shows what the snapshot held.
    ASSERT_TRUE(probe.found)
        << "localStorage seed not readable from the snapshot (missing or "
           "unreadable)."
        << "\n  live=" << browser()->GetProfile()->GetPath()
        << probe.Describe(snapshot_profile);
  }

  void ClearOriginStorage(const GURL& origin) {
    base::test::TestFuture<void> c1, c2;
    partition()->ClearDataForOrigin(
        content::StoragePartition::REMOVE_DATA_MASK_LOCAL_STORAGE,
        origin.DeprecatedGetOriginAsURL(), c1.GetCallback());
    ASSERT_TRUE(c1.Wait());
    partition()->ClearDataForOrigin(
        content::StoragePartition::REMOVE_DATA_MASK_INDEXEDDB,
        origin.DeprecatedGetOriginAsURL(), c2.GetCallback());
    ASSERT_TRUE(c2.Wait());
  }

  void ForceInitIdb() {
    mojo::Remote<storage::mojom::IndexedDBControlTest> t;
    partition()->GetIndexedDBControl().BindTestInterfaceForTesting(
        t.BindNewPipeAndPassReceiver());
    base::test::TestFuture<void> done;
    t->ForceInitializeFromFilesForTesting(done.GetCallback());
    ASSERT_TRUE(done.Wait());
  }

  EdgeImportReport RunDriver(const base::FilePath& app_data_root,
                             const base::FilePath& profile_dir,
                             uint16_t items) {
    RoamuxEdgeImportDriver driver(browser()->GetProfile(), app_data_root,
                                  profile_dir, items,
                                  /*keychain_for_testing=*/nullptr);
    base::test::TestFuture<EdgeImportReport> future;
    driver.Start(future.GetCallback());
    EXPECT_TRUE(future.Wait());
    return future.Take();
  }
};

class RoamuxEdgeImportDriverTest : public RoamuxEdgeImportDriverTestBase {
 public:
  RoamuxEdgeImportDriverTest() {
    features_.InitAndEnableFeature(features::kEdgeImport);
  }

 private:
  base::test::ScopedFeatureList features_;
};

// The driver imports the browser-side origin-storage carriers into the
// destination profile and reports them.
IN_PROC_BROWSER_TEST_F(RoamuxEdgeImportDriverTest,
                       ImportsBrowserSideCarriersAndReports) {
  base::ScopedAllowBlockingForTesting allow_blocking;
  const GURL origin = embedded_test_server()->GetURL("/title1.html");
  ASSERT_NO_FATAL_FAILURE(SeedOriginStorage(origin));

  base::ScopedTempDir edge;
  ASSERT_TRUE(edge.CreateUniqueTempDir());
  SnapshotEdge(edge.GetPath());
  ASSERT_NO_FATAL_FAILURE(
      VerifySnapshotHasSeed(EdgeDefaultDir(edge.GetPath()), origin));
  ClearOriginStorage(origin);

  // Only non-secret items selected; the driver always imports origin storage.
  EdgeImportReport report = RunDriver(edge.GetPath(),
                                      EdgeDefaultDir(edge.GetPath()),
                                      user_data_importer::HISTORY);

  ASSERT_TRUE(report.Find(EdgeCarrier::kLocalStorage));
  EXPECT_EQ(CarrierStatus::kImported,
            report.Find(EdgeCarrier::kLocalStorage)->status);
  ASSERT_TRUE(report.Find(EdgeCarrier::kIndexedDb));
  EXPECT_EQ(CarrierStatus::kImported,
            report.Find(EdgeCarrier::kIndexedDb)->status);

  ForceInitIdb();
  ASSERT_TRUE(ui_test_utils::NavigateToURL(browser(), origin));
  EXPECT_EQ("lsval", content::EvalJs(web(), "localStorage.getItem('auth')"));
  EXPECT_EQ("idbval", content::EvalJs(web(), kReadIdbJs));
}

// roam-202: a Profile 1-only install (no Default) must import from the
// selected profile — the driver follows SourceProfile.source_path instead of
// re-deriving Default.
IN_PROC_BROWSER_TEST_F(RoamuxEdgeImportDriverTest,
                       ImportsFromSelectedProfileOneLayout) {
  base::ScopedAllowBlockingForTesting allow_blocking;
  const GURL origin = embedded_test_server()->GetURL("/title1.html");
  ASSERT_NO_FATAL_FAILURE(SeedOriginStorage(origin));

  base::ScopedTempDir edge;
  ASSERT_TRUE(edge.CreateUniqueTempDir());
  const base::FilePath profile1 =
      edge.GetPath()
          .Append(FILE_PATH_LITERAL("Microsoft Edge"))
          .Append(FILE_PATH_LITERAL("Profile 1"));
  SnapshotEdgeInto(edge.GetPath(), profile1);
  ASSERT_NO_FATAL_FAILURE(VerifySnapshotHasSeed(profile1, origin));
  ClearOriginStorage(origin);

  EdgeImportReport report =
      RunDriver(edge.GetPath(), profile1, user_data_importer::HISTORY);

  ASSERT_TRUE(report.Find(EdgeCarrier::kLocalStorage));
  EXPECT_EQ(CarrierStatus::kImported,
            report.Find(EdgeCarrier::kLocalStorage)->status);
  ASSERT_TRUE(report.Find(EdgeCarrier::kIndexedDb));
  EXPECT_EQ(CarrierStatus::kImported,
            report.Find(EdgeCarrier::kIndexedDb)->status);
}

// When PASSWORDS|COOKIES are selected they are HANDLED (reported), not silently
// skipped — even with no source secrets (reported unsupported, no Keychain).
IN_PROC_BROWSER_TEST_F(RoamuxEdgeImportDriverTest,
                       SecretsSelectedAreHandledNotSkipped) {
  base::ScopedAllowBlockingForTesting allow_blocking;
  const GURL origin = embedded_test_server()->GetURL("/title1.html");
  ASSERT_NO_FATAL_FAILURE(SeedOriginStorage(origin));

  base::ScopedTempDir edge;
  ASSERT_TRUE(edge.CreateUniqueTempDir());
  SnapshotEdge(edge.GetPath());  // origin storage only; no Login Data / Cookies
  ClearOriginStorage(origin);

  const uint16_t items = user_data_importer::HISTORY |
                         user_data_importer::PASSWORDS |
                         user_data_importer::COOKIES;
  EdgeImportReport report =
      RunDriver(edge.GetPath(), EdgeDefaultDir(edge.GetPath()), items);

  // The secret carriers appear in the report (handled, not skipped); with no
  // source secrets they are unsupported — never dropped.
  ASSERT_TRUE(report.Find(EdgeCarrier::kPasswords));
  EXPECT_EQ(CarrierStatus::kUnsupported,
            report.Find(EdgeCarrier::kPasswords)->status);
  ASSERT_TRUE(report.Find(EdgeCarrier::kCookies));
  EXPECT_EQ(CarrierStatus::kUnsupported,
            report.Find(EdgeCarrier::kCookies)->status);
  // Origin storage still imports alongside.
  ASSERT_TRUE(report.Find(EdgeCarrier::kIndexedDb));
  EXPECT_EQ(CarrierStatus::kImported,
            report.Find(EdgeCarrier::kIndexedDb)->status);
}

class RoamuxEdgeImportDriverDisabledTest
    : public RoamuxEdgeImportDriverTestBase {
 public:
  RoamuxEdgeImportDriverDisabledTest() {
    features_.InitAndDisableFeature(features::kEdgeImport);
  }

 private:
  base::test::ScopedFeatureList features_;
};

IN_PROC_BROWSER_TEST_F(RoamuxEdgeImportDriverDisabledTest,
                       FeatureDisabledImportsNothing) {
  base::ScopedAllowBlockingForTesting allow_blocking;
  base::ScopedTempDir edge;
  ASSERT_TRUE(edge.CreateUniqueTempDir());

  EdgeImportReport report =
      RunDriver(edge.GetPath(), EdgeDefaultDir(edge.GetPath()),
                user_data_importer::PASSWORDS);
  ASSERT_TRUE(report.Find(EdgeCarrier::kIndexedDb));
  EXPECT_EQ(CarrierStatus::kFeatureDisabled,
            report.Find(EdgeCarrier::kIndexedDb)->status);
}

}  // namespace
}  // namespace roamux
