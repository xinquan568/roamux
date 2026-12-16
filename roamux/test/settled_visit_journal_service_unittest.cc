// SPDX-License-Identifier: Apache-2.0
// roam-21 (I-4.1): the settled-visit journal service + factory — regular and
// OTR get separate instances, OTR never touches disk, the regular journal
// persists across reopen, and a disabled feature creates no journal DB. All
// RecordVisit- dependent assertions drain the store's SequenceBound (via
// GetVisits) first.

#include "roamux/browser/tab_visit/settled_visit_journal_service.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/task/execution_fence.h"
#include "base/task/task_traits.h"
#include "base/task/thread_pool.h"
#include "base/task/thread_pool/thread_pool_instance.h"
#include "base/test/scoped_feature_list.h"
#include "base/test/task_environment.h"
#include "base/test/test_future.h"
#include "chrome/browser/profiles/chrome_browser_main_extra_parts_profiles.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/test/base/testing_profile.h"
#include "content/public/test/browser_task_environment.h"
#include "roamux/browser/tab_visit/settled_visit_journal_factory.h"
#include "roamux/browser/tab_visit/visits_store.h"
#include "roamux/common/roamux_features.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace roamux::tab_visit {
namespace {

std::vector<VisitRow> GetVisitsSync(SettledVisitJournalService* service) {
  base::test::TestFuture<std::vector<VisitRow>> future;
  service->GetVisits(future.GetCallback());
  return future.Take();
}

// Drains the store sequence and returns (persisted tab state, volatile live
// id).
std::pair<std::optional<TabStateRow>, std::optional<std::string>>
GetTabStateSync(SettledVisitJournalService* service,
                const std::string& restore_key) {
  base::test::TestFuture<std::optional<TabStateRow>, std::optional<std::string>>
      future;
  service->GetTabState(restore_key, future.GetCallback());
  return {future.Get<0>(), future.Get<1>()};
}

std::optional<VisitsStore::OpenOutcome> GetLastOpenOutcomeSync(
    SettledVisitJournalService* service) {
  base::test::TestFuture<std::optional<VisitsStore::OpenOutcome>> future;
  service->GetLastOpenOutcome(future.GetCallback());
  return future.Take();
}

// roam-189: kTabVisitNav ships default-on, and the E4 factories are eager
// (ServiceIsCreatedWithBrowserContext), so a TestingProfile constructed under
// the compiled default gains a regular journal service whose disk-backed
// store opens asynchronously — racing this file's PathExists assertions. The
// pin below runs BEFORE the profile member constructs (first-member order; a
// ctor-body Init would be too late), so any eagerly-created service is inert
// and no disk open can occur during construction. The per-fixture
// ScopedFeatureLists nest on top for the test-body state; keep this member
// FIRST and keep the per-fixture lists in derived classes (destruction order
// depends on it).
struct ConstructionFeaturePin {
  ConstructionFeaturePin() {
    features.InitAndDisableFeature(roamux::features::kTabVisitNav);
  }
  base::test::ScopedFeatureList features;
};

class SettledVisitJournalServiceTestBase : public testing::Test {
 public:
  SettledVisitJournalServiceTestBase() {
    ChromeBrowserMainExtraPartsProfiles::
        EnsureBrowserContextKeyedServiceFactoriesBuilt();
  }

 protected:
  base::FilePath JournalPath(Profile* profile) {
    return profile->GetPath().Append(FILE_PATH_LITERAL("RoamuxTabVisits"));
  }

  // FIRST member — see ConstructionFeaturePin above (roam-189).
  ConstructionFeaturePin construction_pin_;
  content::BrowserTaskEnvironment task_environment_;
  TestingProfile profile_;
};

class SettledVisitJournalServiceTest
    : public SettledVisitJournalServiceTestBase {
 public:
  SettledVisitJournalServiceTest() {
    features_.InitAndEnableFeature(features::kTabVisitNav);
  }

 private:
  base::test::ScopedFeatureList features_;
};

TEST_F(SettledVisitJournalServiceTest, RegularAndOtrGetSeparateInstances) {
  Profile* otr = profile_.GetPrimaryOTRProfile(/*create_if_needed=*/true);
  SettledVisitJournalService* regular =
      SettledVisitJournalFactory::GetForProfile(&profile_);
  SettledVisitJournalService* otr_service =
      SettledVisitJournalFactory::GetForProfile(otr);
  ASSERT_TRUE(regular);
  ASSERT_TRUE(otr_service);
  EXPECT_NE(regular, otr_service);
}

TEST_F(SettledVisitJournalServiceTest, OtrRecordsInMemoryNeverOnDisk) {
  Profile* otr = profile_.GetPrimaryOTRProfile(/*create_if_needed=*/true);
  SettledVisitJournalService* service =
      SettledVisitJournalFactory::GetForProfile(otr);
  service->RecordVisit("u", GURL("https://incognito.test/x"));

  // Drain the store sequence: the visit is retained in memory ...
  std::vector<VisitRow> rows = GetVisitsSync(service);
  ASSERT_EQ(1u, rows.size());
  EXPECT_EQ("https://incognito.test/x", rows[0].url);

  // ... but nothing is ever written to disk.
  EXPECT_FALSE(base::PathExists(JournalPath(otr)));
  EXPECT_FALSE(base::PathExists(JournalPath(&profile_)));
}

TEST_F(SettledVisitJournalServiceTest, RegularJournalPersistsAcrossReopen) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath path =
      dir.GetPath().Append(FILE_PATH_LITERAL("RoamuxTabVisits"));
  {
    SettledVisitJournalService service(/*in_memory=*/false, path);
    service.RecordVisit("u", GURL("https://persist.test/y"));
    ASSERT_EQ(1u, GetVisitsSync(&service).size());  // barrier: commit lands
    service.Shutdown();
    // Drain so the first service's shutdown finishes cleanly before reopen
    // (roam-329 also serializes same-path services via
    // CreateSequencedTaskRunnerForResource and makes VisitsStore::Open
    // non-destructive on lock contention).
    task_environment_.RunUntilIdle();
  }
  // A fresh service on the SAME path reads the persisted row back.
  SettledVisitJournalService reopened(/*in_memory=*/false, path);
  std::vector<VisitRow> rows = GetVisitsSync(&reopened);
  ASSERT_EQ(1u, rows.size());
  EXPECT_EQ("https://persist.test/y", rows[0].url);
  reopened.Shutdown();
}

TEST_F(SettledVisitJournalServiceTest,
       TabStatePersistsClosedAndUrlAcrossReopen) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath path =
      dir.GetPath().Append(FILE_PATH_LITERAL("RoamuxTabVisits"));
  {
    SettledVisitJournalService service(/*in_memory=*/false, path);
    service.SetTabState({"k", /*closed=*/true, /*window_id=*/4, "https://x/"});
    GetTabStateSync(&service, "k");  // barrier: the upsert lands
    service.Shutdown();
    task_environment_.RunUntilIdle();
  }
  // A fresh service on the SAME path reads the persisted subset back, with no
  // live-session id (volatile state does not survive a new process).
  SettledVisitJournalService reopened(/*in_memory=*/false, path);
  auto [persisted, live] = GetTabStateSync(&reopened, "k");
  ASSERT_TRUE(persisted);
  EXPECT_TRUE(persisted->closed);
  EXPECT_EQ("https://x/", persisted->last_known_url);
  EXPECT_FALSE(live.has_value());
  reopened.Shutdown();
}

TEST_F(SettledVisitJournalServiceTest, LiveSessionIdIsVolatileNeverPersisted) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath path =
      dir.GetPath().Append(FILE_PATH_LITERAL("RoamuxTabVisits"));
  {
    SettledVisitJournalService service(/*in_memory=*/false, path);
    service.SetTabState({"k", /*closed=*/false, /*window_id=*/1, "https://x/"});
    service.SetLiveSessionId("k", "sid-123");
    auto [persisted, live] = GetTabStateSync(&service, "k");
    ASSERT_TRUE(persisted);
    ASSERT_TRUE(live.has_value());
    EXPECT_EQ("sid-123", *live);  // volatile id available in this session
    service.Shutdown();
    task_environment_.RunUntilIdle();
  }
  // A fresh service: the persisted subset is there, the volatile id is gone.
  SettledVisitJournalService reopened(/*in_memory=*/false, path);
  auto [persisted, live] = GetTabStateSync(&reopened, "k");
  ASSERT_TRUE(persisted);
  EXPECT_EQ("https://x/", persisted->last_known_url);
  EXPECT_FALSE(live.has_value());  // liveSessionId was never persisted
  reopened.Shutdown();
}

class SettledVisitJournalServiceDisabledTest
    : public SettledVisitJournalServiceTestBase {
 public:
  SettledVisitJournalServiceDisabledTest() {
    features_.InitAndDisableFeature(features::kTabVisitNav);
  }

 private:
  base::test::ScopedFeatureList features_;
};

TEST_F(SettledVisitJournalServiceDisabledTest, FeatureDisabledCreatesNoDb) {
  SettledVisitJournalService* service =
      SettledVisitJournalFactory::GetForProfile(&profile_);
  ASSERT_TRUE(service);
  EXPECT_EQ(service->store_task_runner_for_testing(), nullptr);
  EXPECT_FALSE(GetLastOpenOutcomeSync(service).has_value());
  service->RecordVisit("u", GURL("https://disabled.test/z"));
  // Inert: no visits, no journal file.
  EXPECT_TRUE(GetVisitsSync(service).empty());
  EXPECT_FALSE(base::PathExists(JournalPath(&profile_)));
}

TEST_F(SettledVisitJournalServiceDisabledTest, FeatureDisabledNoTabState) {
  SettledVisitJournalService* service =
      SettledVisitJournalFactory::GetForProfile(&profile_);
  ASSERT_TRUE(service);
  service->SetTabState({"k", true, 1, "https://x/"});
  service->SetLiveSessionId("k", "sid");
  auto [persisted, live] = GetTabStateSync(service, "k");
  EXPECT_FALSE(persisted.has_value());
  EXPECT_FALSE(live.has_value());
  EXPECT_FALSE(base::PathExists(JournalPath(&profile_)));
}

// --- roam-329: shutdown durability, same-path sequencing, observability ---

TEST_F(SettledVisitJournalServiceTest,
       SamePathReplacementSerializesBehindPriorShutdown) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath path =
      dir.GetPath().Append(FILE_PATH_LITERAL("RoamuxTabVisits"));
  const base::FilePath other_path =
      dir.GetPath().Append(FILE_PATH_LITERAL("OtherProfileTabVisits"));

  SettledVisitJournalService service1(/*in_memory=*/false, path);
  service1.RecordVisit("u-seq", GURL("https://seq.test/1"));
  service1.SetTabState({"u-seq", /*closed=*/true, 3, "https://seq.test/1"});
  ASSERT_TRUE(GetTabStateSync(&service1, "u-seq").first.has_value());

  // Fence ThreadPool execution so service1's posted ~VisitsStore() stays queued
  // while service2 opens the same path.
  std::optional<base::test::TaskEnvironment::ParallelExecutionFence> fence(
      std::in_place);
  service1.Shutdown();
  SettledVisitJournalService service2(/*in_memory=*/false, path);
  SettledVisitJournalService service_other(/*in_memory=*/false, other_path);

  // Same path MUST share one resource-keyed runner; distinct path MUST NOT.
  ASSERT_NE(service1.store_task_runner_for_testing(), nullptr);
  EXPECT_EQ(service1.store_task_runner_for_testing(),
            service2.store_task_runner_for_testing());
  EXPECT_NE(service1.store_task_runner_for_testing(),
            service_other.store_task_runner_for_testing());

  fence.reset();

  EXPECT_EQ(GetLastOpenOutcomeSync(&service2),
            VisitsStore::OpenOutcome::kOpened);
  std::vector<VisitRow> visits = GetVisitsSync(&service2);
  ASSERT_EQ(1u, visits.size());
  EXPECT_EQ("https://seq.test/1", visits[0].url);
  auto [persisted, live] = GetTabStateSync(&service2, "u-seq");
  ASSERT_TRUE(persisted);
  EXPECT_TRUE(persisted->closed);
  EXPECT_EQ("https://seq.test/1", persisted->last_known_url);
  EXPECT_FALSE(live.has_value());

  service2.Shutdown();
  service_other.Shutdown();
  task_environment_.RunUntilIdle();
}

TEST_F(SettledVisitJournalServiceTest,
       OpenOutcomeObservableForCorruptAndLockedDb) {
  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());

  // 1. Corrupt DB is razed and reported as kRazedAndReopened.
  const base::FilePath corrupt_path =
      dir.GetPath().Append(FILE_PATH_LITERAL("CorruptTabVisits"));
  ASSERT_TRUE(base::WriteFile(corrupt_path, "not a sqlite file"));
  {
    SettledVisitJournalService service(/*in_memory=*/false, corrupt_path);
    EXPECT_EQ(GetLastOpenOutcomeSync(&service),
              VisitsStore::OpenOutcome::kRazedAndReopened);
    service.Shutdown();
    task_environment_.RunUntilIdle();
  }

  // 2. Externally locked DB fails closed without deleting user data.
  const base::FilePath locked_path =
      dir.GetPath().Append(FILE_PATH_LITERAL("LockedTabVisits"));
  {
    VisitsStore external_holder;
    ASSERT_TRUE(external_holder.Open(locked_path));
    external_holder.Append("u-ext", "https://external-lock.test/",
                           base::Time::Now());

    SettledVisitJournalService service(/*in_memory=*/false, locked_path);
    EXPECT_EQ(GetLastOpenOutcomeSync(&service),
              VisitsStore::OpenOutcome::kFailedPreservedFile);
    EXPECT_TRUE(GetVisitsSync(&service).empty());
    service.Shutdown();
    task_environment_.RunUntilIdle();
  }

  VisitsStore verify;
  ASSERT_TRUE(verify.Open(locked_path));
  EXPECT_EQ(verify.last_open_outcome(), VisitsStore::OpenOutcome::kOpened);
  ASSERT_EQ(1u, verify.RowCount());
}

// Standalone test outside BrowserTaskEnvironment (whose teardown calls
// RunUntilIdle() / FlushForTesting() before ThreadPoolInstance::Shutdown(),
// which would mask SKIP_ON_SHUTDOWN drops). Uses a manually owned
// ThreadPoolInstance + ScopedThreadPoolExecutionFence so Shutdown() runs
// synchronously on the starting sequence with zero sleeps or polling loops.
TEST(SettledVisitJournalServiceShutdownTest,
     QueuedWritesAndCloseSurviveThreadPoolShutdown) {
  base::test::ScopedFeatureList features;
  features.InitAndEnableFeature(features::kTabVisitNav);
  base::test::SingleThreadTaskEnvironment main_thread;

  ASSERT_EQ(base::ThreadPoolInstance::Get(), nullptr);

  struct ManualThreadPoolOwner {
    ManualThreadPoolOwner() {
      base::ThreadPoolInstance::CreateAndStartWithDefaultParams(
          "RoamuxJournalShutdownTest");
    }
    ManualThreadPoolOwner(const ManualThreadPoolOwner&) = delete;
    ManualThreadPoolOwner& operator=(const ManualThreadPoolOwner&) = delete;

    void Shutdown() {
      if (!shut_down_) {
        shut_down_ = true;
        base::ThreadPoolInstance::Get()->Shutdown();
      }
    }

    ~ManualThreadPoolOwner() {
      Shutdown();
      base::ThreadPoolInstance::Get()->JoinForTesting();
      base::ThreadPoolInstance::Set(nullptr);
    }

    bool shut_down_ = false;
  };

  base::ScopedTempDir dir;
  ASSERT_TRUE(dir.CreateUniqueTempDir());
  const base::FilePath path =
      dir.GetPath().Append(FILE_PATH_LITERAL("RoamuxTabVisits"));

  std::atomic<bool> skip_control_ran{false};
  {
    // Declared FIRST so it destroys LAST — after all service, runner, and
    // fence references are released (thread_pool_instance.h:193-202).
    ManualThreadPoolOwner pool;

    {
      SettledVisitJournalService service(/*in_memory=*/false, path);
      ASSERT_EQ(0u, GetVisitsSync(&service).size());

      scoped_refptr<base::SequencedTaskRunner> skip_control =
          base::ThreadPool::CreateSequencedTaskRunner(
              {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
               base::TaskShutdownBehavior::SKIP_ON_SHUTDOWN});

      // Hold an execution fence so every queued task below is guaranteed
      // unstarted when ThreadPoolInstance::Shutdown() begins.
      base::ScopedThreadPoolExecutionFence fence;

      ASSERT_TRUE(skip_control->PostTask(
          FROM_HERE,
          base::BindOnce([](std::atomic<bool>* ran) { ran->store(true); },
                         &skip_control_ran)));
      service.RecordVisit("u-shutdown", GURL("https://shutdown-durable.test/"));
      service.SetTabState({"u-shutdown", /*closed=*/true, /*window_id=*/4,
                           "https://shutdown-durable.test/"});
      service.Shutdown();

      // Synchronous shutdown on the starting sequence while the fence is held:
      // ThreadPoolImpl flips shutdown-started before updating CanRunPolicy, so
      // BLOCK_SHUTDOWN tasks execute and SKIP_ON_SHUTDOWN tasks are skipped.
      pool.Shutdown();
    }
  }

  // Proves Shutdown() actually skipped unstarted SKIP_ON_SHUTDOWN tasks (i.e.
  // this test cannot falsely pass via an implicit pre-shutdown flush).
  EXPECT_FALSE(skip_control_ran.load());

  // Reopen directly on disk: proves ~VisitsStore() ran (released the exclusive
  // lock cleanly -> kOpened) and both queued writes landed durably.
  VisitsStore reopened;
  ASSERT_TRUE(reopened.Open(path));
  EXPECT_EQ(reopened.last_open_outcome(), VisitsStore::OpenOutcome::kOpened);
  std::vector<VisitRow> visits = reopened.ReadAll();
  ASSERT_EQ(1u, visits.size());
  EXPECT_EQ("u-shutdown", visits[0].tab_uid);
  EXPECT_EQ("https://shutdown-durable.test/", visits[0].url);
  std::optional<TabStateRow> state = reopened.GetTabState("u-shutdown");
  ASSERT_TRUE(state);
  EXPECT_TRUE(state->closed);
  EXPECT_EQ(4, state->window_id);
  EXPECT_EQ("https://shutdown-durable.test/", state->last_known_url);
}

}  // namespace
}  // namespace roamux::tab_visit
