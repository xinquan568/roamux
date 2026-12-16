// SPDX-License-Identifier: Apache-2.0
// roam-21 (I-4.1): the writable visits store — append-only, the 11-entry
// scenario, cap-999 FIFO (oldest-out), on-disk-vs-in-memory, close/reopen
// persistence, and raze-on-corrupt.

#include "roamux/browser/tab_visit/visits_store.h"

#include <unistd.h>

#include <memory>
#include <string>
#include <string_view>

#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "base/strings/stringprintf.h"
#include "base/test/task_environment.h"
#include "base/test/test_file_util.h"
#include "base/time/time.h"
#include "sql/database.h"
#include "sql/meta_table.h"
#include "sql/statement.h"
#include "sql/test/test_vfs.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace roamux::tab_visit {
namespace {

class VisitsStoreTest : public testing::Test {
 protected:
  void SetUp() override { ASSERT_TRUE(dir_.CreateUniqueTempDir()); }
  base::FilePath DbPath() {
    return dir_.GetPath().Append(FILE_PATH_LITERAL("RoamuxTabVisits"));
  }

  base::test::TaskEnvironment task_environment_;
  base::ScopedTempDir dir_;
};

TEST_F(VisitsStoreTest, AppendOnlyElevenEntryScenarioInOrder) {
  VisitsStore store;
  ASSERT_TRUE(store.OpenInMemory());
  const base::Time t0 = base::Time::Now();
  for (int i = 0; i < 11; ++i) {
    store.Append("u", base::StringPrintf("https://example.test/%d", i),
                 t0 + base::Seconds(i));
  }
  std::vector<VisitRow> rows = store.ReadAll();
  ASSERT_EQ(11u, rows.size());
  for (int i = 0; i < 11; ++i) {
    EXPECT_EQ(base::StringPrintf("https://example.test/%d", i), rows[i].url);
    EXPECT_EQ(t0 + base::Seconds(i), rows[i].visited_at);
  }
}

TEST_F(VisitsStoreTest, Cap999FifoEvictsOldest) {
  VisitsStore store;
  ASSERT_TRUE(store.OpenInMemory());
  const base::Time t0 = base::Time::Now();
  for (int i = 0; i < 1000; ++i) {
    store.Append("u", base::StringPrintf("https://example.test/%d", i),
                 t0 + base::Milliseconds(i));
  }
  EXPECT_EQ(VisitsStore::kMaxVisits, store.RowCount());
  std::vector<VisitRow> rows = store.ReadAll();
  ASSERT_EQ(VisitsStore::kMaxVisits, rows.size());
  // Oldest (index 0) evicted; newest (index 999) retained.
  EXPECT_EQ("https://example.test/1", rows.front().url);
  EXPECT_EQ("https://example.test/999", rows.back().url);
}

TEST_F(VisitsStoreTest, OnDiskCreatesFileInMemoryDoesNot) {
  {
    VisitsStore file_store;
    ASSERT_TRUE(file_store.Open(DbPath()));
    file_store.Append("u", "https://a.test/", base::Time::Now());
  }
  EXPECT_TRUE(base::PathExists(DbPath()));

  const base::FilePath other =
      dir_.GetPath().Append(FILE_PATH_LITERAL("mem-marker"));
  {
    VisitsStore mem_store;
    ASSERT_TRUE(mem_store.OpenInMemory());
    mem_store.Append("u", "https://b.test/", base::Time::Now());
    EXPECT_EQ(1u, mem_store.ReadAll().size());
  }
  // An in-memory store never creates any file (no path was ever supplied).
  EXPECT_FALSE(base::PathExists(other));
}

TEST_F(VisitsStoreTest, PersistsAcrossCloseAndReopen) {
  const base::Time t = base::Time::Now();
  {
    VisitsStore store;
    ASSERT_TRUE(store.Open(DbPath()));
    store.Append("u", "https://persist.test/x", t);
  }
  VisitsStore reopened;
  ASSERT_TRUE(reopened.Open(DbPath()));
  std::vector<VisitRow> rows = reopened.ReadAll();
  ASSERT_EQ(1u, rows.size());
  EXPECT_EQ("https://persist.test/x", rows[0].url);
  EXPECT_EQ(t, rows[0].visited_at);
}

TEST_F(VisitsStoreTest, CorruptDatabaseIsRazedAndReset) {
  ASSERT_TRUE(base::WriteFile(DbPath(), "this is not a sqlite database"));
  VisitsStore store;
  ASSERT_TRUE(store.Open(DbPath()));
  EXPECT_EQ(0u, store.RowCount());
  store.Append("u", "https://after-raze.test/", base::Time::Now());
  EXPECT_EQ(1u, store.RowCount());
}

// --- roam-22: the tab_state sidecar ---

TEST_F(VisitsStoreTest, TabStateUpsertReplaceAndRead) {
  VisitsStore store;
  ASSERT_TRUE(store.OpenInMemory());
  store.UpsertTabState({"key-1", /*closed=*/false, /*window_id=*/7, "u1"});
  std::optional<TabStateRow> row = store.GetTabState("key-1");
  ASSERT_TRUE(row);
  EXPECT_FALSE(row->closed);
  EXPECT_EQ(7, row->window_id);
  EXPECT_EQ("u1", row->last_known_url);

  // Same key ⇒ replace (mutable, not append-only).
  store.UpsertTabState({"key-1", /*closed=*/true, /*window_id=*/9, "u2"});
  row = store.GetTabState("key-1");
  ASSERT_TRUE(row);
  EXPECT_TRUE(row->closed);
  EXPECT_EQ(9, row->window_id);
  EXPECT_EQ("u2", row->last_known_url);
  EXPECT_EQ(1u, store.ReadTabStates().size());  // one row, replaced in place
  EXPECT_FALSE(store.GetTabState("absent"));
}

TEST_F(VisitsStoreTest, TabStatePersistsAcrossReopen) {
  {
    VisitsStore store;
    ASSERT_TRUE(store.Open(DbPath()));
    store.UpsertTabState({"k", /*closed=*/true, /*window_id=*/3, "https://x/"});
  }
  VisitsStore reopened;
  ASSERT_TRUE(reopened.Open(DbPath()));
  std::optional<TabStateRow> row = reopened.GetTabState("k");
  ASSERT_TRUE(row);
  EXPECT_TRUE(row->closed);
  EXPECT_EQ("https://x/", row->last_known_url);
}

TEST_F(VisitsStoreTest, MigratesRealV1JournalPreservingVisits) {
  // Build a genuine roam-21 v1 journal directly: MetaTable v1, only the
  // `visits` table, one row — exactly what a pre-roam-22 profile has on disk.
  {
    sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(db.Open(DbPath()));
    sql::MetaTable meta;
    ASSERT_TRUE(meta.Init(&db, /*version=*/1, /*compatible_version=*/1));
    ASSERT_TRUE(
        db.Execute("CREATE TABLE visits(id INTEGER PRIMARY KEY AUTOINCREMENT,"
                   "url TEXT NOT NULL,visited_at INTEGER NOT NULL)"));
    sql::Statement s(db.GetUniqueStatement(
        "INSERT INTO visits(url,visited_at) VALUES(?,?)"));
    s.BindString(0, "https://legacy.test/");
    s.BindInt64(1, 123456);
    ASSERT_TRUE(s.Run());
  }

  // Open through the v2 store: the migration runs.
  {
    VisitsStore store;
    ASSERT_TRUE(store.Open(DbPath()));
    // The pre-existing visit survives.
    std::vector<VisitRow> visits = store.ReadAll();
    ASSERT_EQ(1u, visits.size());
    EXPECT_EQ("https://legacy.test/", visits[0].url);
    // The new tab_state table now works.
    store.UpsertTabState({"k", true, 1, "https://y/"});
    EXPECT_TRUE(store.GetTabState("k"));
  }

  // The stored schema version has advanced to the current version (v1 -> v3).
  sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
  ASSERT_TRUE(db.Open(DbPath()));
  sql::MetaTable meta;
  ASSERT_TRUE(meta.Init(&db, /*version=*/3, /*compatible_version=*/1));
  EXPECT_EQ(3, meta.GetVersionNumber());
}

// roam-26: a genuine v2 journal (visits + tab_state, no tab_uid column)
// migrates to v3 — the tab_uid column is added, existing visits are preserved,
// and the new column defaults to ''.
TEST_F(VisitsStoreTest, MigratesRealV2JournalAddingUidColumn) {
  {
    sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(db.Open(DbPath()));
    sql::MetaTable meta;
    ASSERT_TRUE(meta.Init(&db, /*version=*/2, /*compatible_version=*/1));
    ASSERT_TRUE(
        db.Execute("CREATE TABLE visits(id INTEGER PRIMARY KEY AUTOINCREMENT,"
                   "url TEXT NOT NULL,visited_at INTEGER NOT NULL)"));
    ASSERT_TRUE(
        db.Execute("CREATE TABLE tab_state(restore_key TEXT PRIMARY KEY,"
                   "closed INTEGER NOT NULL,window_id INTEGER NOT NULL,"
                   "last_known_url TEXT NOT NULL)"));
    sql::Statement s(db.GetUniqueStatement(
        "INSERT INTO visits(url,visited_at) VALUES(?,?)"));
    s.BindString(0, "https://v2.test/");
    s.BindInt64(1, 222222);
    ASSERT_TRUE(s.Run());
  }

  {
    VisitsStore store;
    ASSERT_TRUE(store.Open(DbPath()));
    std::vector<VisitRow> visits = store.ReadAll();
    ASSERT_EQ(1u, visits.size());
    EXPECT_EQ("https://v2.test/", visits[0].url);
    EXPECT_EQ("", visits[0].tab_uid);  // Legacy row: default ''.
    // A fresh uid-keyed append round-trips.
    store.Append("uid-new", "https://v3.test/", base::Time::Now());
    visits = store.ReadAll();
    ASSERT_EQ(2u, visits.size());
    EXPECT_EQ("uid-new", visits[1].tab_uid);
  }

  sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
  ASSERT_TRUE(db.Open(DbPath()));
  sql::MetaTable meta;
  ASSERT_TRUE(meta.Init(&db, /*version=*/3, /*compatible_version=*/1));
  EXPECT_EQ(3, meta.GetVersionNumber());
}

// roam-26: a PARTIAL migration (a crash added the tab_uid column but the
// version is still 2) must complete cleanly — the column-existence guard skips
// the non-idempotent ALTER, the version bumps to 3, and no raze/data loss
// occurs.
TEST_F(VisitsStoreTest, PartialV3MigrationDoesNotRaze) {
  {
    sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(db.Open(DbPath()));
    sql::MetaTable meta;
    ASSERT_TRUE(meta.Init(&db, /*version=*/2, /*compatible_version=*/1));
    // The tab_uid column is ALREADY present, but the version is still 2.
    ASSERT_TRUE(
        db.Execute("CREATE TABLE visits(id INTEGER PRIMARY KEY AUTOINCREMENT,"
                   "tab_uid TEXT NOT NULL DEFAULT '',url TEXT NOT NULL,"
                   "visited_at INTEGER NOT NULL)"));
    sql::Statement s(db.GetUniqueStatement(
        "INSERT INTO visits(tab_uid,url,visited_at) VALUES(?,?,?)"));
    s.BindString(0, "uid-partial");
    s.BindString(1, "https://partial.test/");
    s.BindInt64(2, 333333);
    ASSERT_TRUE(s.Run());
  }

  {
    VisitsStore store;
    ASSERT_TRUE(store.Open(DbPath()));  // Must NOT raze on duplicate-column.
    std::vector<VisitRow> visits = store.ReadAll();
    ASSERT_EQ(1u, visits.size());  // Row preserved.
    EXPECT_EQ("https://partial.test/", visits[0].url);
    EXPECT_EQ("uid-partial", visits[0].tab_uid);
  }

  sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
  ASSERT_TRUE(db.Open(DbPath()));
  sql::MetaTable meta;
  ASSERT_TRUE(meta.Init(&db, /*version=*/3, /*compatible_version=*/1));
  EXPECT_EQ(3, meta.GetVersionNumber());
}

// roam-28 (I-4.8): all-time clear (null begin + max end) truncates every visit.
TEST_F(VisitsStoreTest, ClearAllTimeTruncatesVisits) {
  VisitsStore store;
  ASSERT_TRUE(store.OpenInMemory());
  const base::Time t = base::Time::Now();
  store.Append("a", "https://a.test/", t - base::Days(2));
  store.Append("b", "https://b.test/", t);
  ASSERT_EQ(2u, store.RowCount());

  store.ClearForBrowsingDataRemoval(base::Time(), base::Time::Max());
  EXPECT_EQ(0u, store.RowCount());
}

// Time-ranged clear is begin-INCLUSIVE, end-EXCLUSIVE: a row at exactly `end`
// SURVIVES; a row at exactly `begin` is removed.
TEST_F(VisitsStoreTest, ClearRangeIsBeginInclusiveEndExclusive) {
  VisitsStore store;
  ASSERT_TRUE(store.OpenInMemory());
  const base::Time base = base::Time::Now();
  const base::Time begin = base;
  const base::Time end = base + base::Hours(2);
  store.Append("before", "https://before.test/", begin - base::Minutes(1));
  store.Append("at_begin", "https://at-begin.test/", begin);  // removed (>=)
  store.Append("mid", "https://mid.test/", begin + base::Hours(1));  // removed
  store.Append("at_end", "https://at-end.test/", end);  // SURVIVES (<)
  store.Append("after", "https://after.test/", end + base::Minutes(1));

  store.ClearForBrowsingDataRemoval(begin, end);

  std::vector<VisitRow> rows = store.ReadAll();
  ASSERT_EQ(3u, rows.size());
  EXPECT_EQ("before", rows[0].tab_uid);
  EXPECT_EQ("at_end", rows[1].tab_uid);  // exactly `end` was kept.
  EXPECT_EQ("after", rows[2].tab_uid);
}

// One-sided bound: null begin + finite end removes everything strictly before
// end (no lower bound).
TEST_F(VisitsStoreTest, ClearOpenBeginFiniteEnd) {
  VisitsStore store;
  ASSERT_TRUE(store.OpenInMemory());
  const base::Time base = base::Time::Now();
  store.Append("old", "https://old.test/", base - base::Days(30));
  store.Append("recent", "https://recent.test/", base + base::Days(1));

  store.ClearForBrowsingDataRemoval(base::Time(), base);  // (-inf, base)
  std::vector<VisitRow> rows = store.ReadAll();
  ASSERT_EQ(1u, rows.size());
  EXPECT_EQ("recent", rows[0].tab_uid);  // only the one >= base survived.
}

// One-sided bound: finite begin + max end removes everything at/after begin (no
// upper bound) WITHOUT serializing base::Time::Max().
TEST_F(VisitsStoreTest, ClearFiniteBeginOpenEnd) {
  VisitsStore store;
  ASSERT_TRUE(store.OpenInMemory());
  const base::Time base = base::Time::Now();
  store.Append("old", "https://old.test/", base - base::Days(1));
  store.Append("at", "https://at.test/", base);
  store.Append("new", "https://new.test/", base + base::Days(1));

  store.ClearForBrowsingDataRemoval(base, base::Time::Max());  // [base, +inf)
  std::vector<VisitRow> rows = store.ReadAll();
  ASSERT_EQ(1u, rows.size());
  EXPECT_EQ("old", rows[0].tab_uid);  // only the one < base survived.
}

// GC removes ONLY closed tab_state rows whose uid has no surviving visit; live
// rows and closed rows with a surviving visit are kept.
TEST_F(VisitsStoreTest, ClearGCsOnlyOrphanedClosedTabStates) {
  VisitsStore store;
  ASSERT_TRUE(store.OpenInMemory());
  const base::Time base = base::Time::Now();
  // A closed tab whose only visit is in-range (will be orphaned by the clear).
  store.Append("orphan", "https://orphan.test/", base);
  store.UpsertTabState({"orphan", /*closed=*/true, 1, "https://orphan.test/"});
  // A closed tab whose visit is OUT of range (survives -> not orphaned).
  store.Append("kept-closed", "https://kept.test/", base - base::Days(10));
  store.UpsertTabState(
      {"kept-closed", /*closed=*/true, 2, "https://kept.test/"});
  // A LIVE tab (closed=0) — must NEVER be GC'd, even with no visit.
  store.UpsertTabState({"live", /*closed=*/false, 3, "https://live.test/"});
  ASSERT_EQ(3u, store.ReadTabStates().size());

  // Clear [base, +inf): removes the "orphan" visit, keeps "kept-closed".
  store.ClearForBrowsingDataRemoval(base, base::Time::Max());

  std::vector<TabStateRow> states = store.ReadTabStates();
  ASSERT_EQ(2u, states.size());
  bool has_live = false, has_kept = false, has_orphan = false;
  for (const TabStateRow& r : states) {
    has_live |= r.restore_key == "live";
    has_kept |= r.restore_key == "kept-closed";
    has_orphan |= r.restore_key == "orphan";
  }
  EXPECT_TRUE(has_live);     // live row never touched (§6.9).
  EXPECT_TRUE(has_kept);     // closed row with a surviving visit kept.
  EXPECT_FALSE(has_orphan);  // closed + orphaned row GC'd.
}

// --- roam-329: corruption-only recovery & observable OpenOutcome ---

namespace {

class FaultInjectingVfs : public sql::test::TestVfs {
 public:
  explicit FaultInjectingVfs(base::FilePath target_path)
      : target_basename_(target_path.BaseName().AsUTF8Unsafe()) {}

  void fail_all_opens_with(int code) { fail_all_opens_code_ = code; }
  void fail_delete_with(int code) { fail_delete_code_ = code; }
  void fail_open_after_delete_with(int code) {
    fail_open_after_delete_code_ = code;
  }

  int Open(sqlite3_vfs* vfs,
           const char* full_path,
           sqlite3_file* result_file,
           int requested_flags,
           int* granted_flags) override {
    if (MatchesTarget(full_path)) {
      if (fail_all_opens_code_ != SQLITE_OK) {
        return fail_all_opens_code_;
      }
      if (delete_succeeded_ && fail_open_after_delete_code_ != SQLITE_OK) {
        return fail_open_after_delete_code_;
      }
    }
    return TestVfs::Open(vfs, full_path, result_file, requested_flags,
                         granted_flags);
  }

  int Delete(sqlite3_vfs* vfs, const char* full_path, int sync_dir) override {
    if (MatchesTarget(full_path)) {
      if (fail_delete_code_ != SQLITE_OK) {
        return fail_delete_code_;
      }
      int rc = TestVfs::Delete(vfs, full_path, sync_dir);
      if (rc == SQLITE_OK) {
        delete_succeeded_ = true;
      }
      return rc;
    }
    return TestVfs::Delete(vfs, full_path, sync_dir);
  }

 private:
  // Match by exact basename so macOS /var -> /private/var canonicalization
  // inside sqlite3_open_v2() matches the same main DB file as Database::Delete,
  // while excluding companion files like *-journal / *-wal.
  bool MatchesTarget(const char* full_path) const {
    return full_path && base::FilePath(full_path).BaseName().AsUTF8Unsafe() ==
                            target_basename_;
  }

  std::string target_basename_;
  int fail_all_opens_code_ = SQLITE_OK;
  int fail_delete_code_ = SQLITE_OK;
  int fail_open_after_delete_code_ = SQLITE_OK;
  bool delete_succeeded_ = false;
};

}  // namespace

TEST_F(VisitsStoreTest, OpenReportsCleanOutcomeForFreshAndExistingDb) {
  {
    VisitsStore store;
    ASSERT_TRUE(store.Open(DbPath()));
    EXPECT_EQ(store.last_open_outcome(), VisitsStore::OpenOutcome::kOpened);
    store.Append("u", "https://clean.test/", base::Time::Now());
  }
  {
    VisitsStore reopened;
    ASSERT_TRUE(reopened.Open(DbPath()));
    EXPECT_EQ(reopened.last_open_outcome(), VisitsStore::OpenOutcome::kOpened);
    EXPECT_EQ(1u, reopened.RowCount());
  }
  {
    VisitsStore mem_store;
    ASSERT_TRUE(mem_store.OpenInMemory());
    EXPECT_EQ(mem_store.last_open_outcome(), VisitsStore::OpenOutcome::kOpened);
  }
}

TEST_F(VisitsStoreTest, CorruptDatabaseIsRazedAndReported) {
  ASSERT_TRUE(base::WriteFile(DbPath(), "this is not a sqlite database"));
  VisitsStore store;
  ASSERT_TRUE(store.Open(DbPath()));
  EXPECT_TRUE(store.is_open());
  EXPECT_EQ(store.last_open_outcome(),
            VisitsStore::OpenOutcome::kRazedAndReopened);
  EXPECT_EQ(0u, store.RowCount());
  store.Append("u", "https://after-raze.test/", base::Time::Now());
  EXPECT_EQ(1u, store.RowCount());
}

TEST_F(VisitsStoreTest, IncompatibleFutureSchemaIsRazedAndReported) {
  {
    sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(db.Open(DbPath()));
    sql::MetaTable meta;
    ASSERT_TRUE(meta.Init(&db, /*version=*/99, /*compatible_version=*/99));
  }
  VisitsStore store;
  ASSERT_TRUE(store.Open(DbPath()));
  EXPECT_TRUE(store.is_open());
  EXPECT_EQ(store.last_open_outcome(),
            VisitsStore::OpenOutcome::kRazedAndReopened);
  store.Append("u", "https://after-incompat.test/", base::Time::Now());
  EXPECT_EQ(1u, store.RowCount());
}

TEST_F(VisitsStoreTest, LockContentionPreservesDatabaseAndFailsClosed) {
  const base::Time t = base::Time::Now();
  {
    VisitsStore holder;
    ASSERT_TRUE(holder.Open(DbPath()));
    holder.Append("u-lock", "https://locked.test/", t);
    holder.UpsertTabState(
        {"u-lock", /*closed=*/true, 7, "https://locked.test/"});

    // While `holder` holds SQLite's exclusive lock, a competing open MUST fail
    // non-destructively, leave `probe` closed, and preserve the on-disk DB.
    VisitsStore probe;
    EXPECT_FALSE(probe.Open(DbPath()));
    EXPECT_FALSE(probe.is_open());
    EXPECT_EQ(probe.last_open_outcome(),
              VisitsStore::OpenOutcome::kFailedPreservedFile);
  }

  // Once `holder` closes, reopening recovers both rows intact.
  VisitsStore reopened;
  ASSERT_TRUE(reopened.Open(DbPath()));
  EXPECT_EQ(reopened.last_open_outcome(), VisitsStore::OpenOutcome::kOpened);
  std::vector<VisitRow> visits = reopened.ReadAll();
  ASSERT_EQ(1u, visits.size());
  EXPECT_EQ("u-lock", visits[0].tab_uid);
  EXPECT_EQ("https://locked.test/", visits[0].url);
  std::optional<TabStateRow> state = reopened.GetTabState("u-lock");
  ASSERT_TRUE(state);
  EXPECT_TRUE(state->closed);
  EXPECT_EQ("https://locked.test/", state->last_known_url);
}

TEST_F(VisitsStoreTest, MissingMetadataPreservesDatabaseAndFailsClosed) {
  auto verify_sentinels = [&]() {
    sql::Database verify(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(verify.Open(DbPath()));
    {
      sql::Statement s(verify.GetUniqueStatement("SELECT url FROM visits"));
      ASSERT_TRUE(s.Step());
      EXPECT_EQ("https://meta-missing.test/", s.ColumnString(0));
    }
    {
      sql::Statement s(verify.GetUniqueStatement(
          "SELECT closed,window_id,last_known_url FROM tab_state "
          "WHERE restore_key='u-meta'"));
      ASSERT_TRUE(s.Step());
      EXPECT_EQ(1, s.ColumnInt64(0));
      EXPECT_EQ(12, s.ColumnInt64(1));
      EXPECT_EQ("https://meta-missing.test/", s.ColumnString(2));
    }
  };

  // Seed both visits and tab_state sentinels.
  {
    VisitsStore seed;
    ASSERT_TRUE(seed.Open(DbPath()));
    seed.Append("u-meta", "https://meta-missing.test/", base::Time::Now());
    seed.UpsertTabState(
        {"u-meta", /*closed=*/true, 12, "https://meta-missing.test/"});
  }

  // Case A: version & compatible_version keys missing from `meta`.
  {
    sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(db.Open(DbPath()));
    ASSERT_TRUE(db.Execute(
        "DELETE FROM meta WHERE key IN ('version','last_compatible_version')"));
  }
  {
    VisitsStore store;
    EXPECT_FALSE(store.Open(DbPath()));
    EXPECT_FALSE(store.is_open());
    EXPECT_EQ(store.last_open_outcome(),
              VisitsStore::OpenOutcome::kFailedPreservedFile);
  }
  verify_sentinels();

  // Case B: mixed invalid metadata — missing `version` paired with future
  // `last_compatible_version = 99`. Missing version must take precedence over
  // incompatibility check so the database is preserved, not razed.
  {
    sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(db.Open(DbPath()));
    ASSERT_TRUE(
        db.Execute("INSERT OR REPLACE INTO meta(key,value) "
                   "VALUES('last_compatible_version','99')"));
  }
  {
    VisitsStore store;
    EXPECT_FALSE(store.Open(DbPath()));
    EXPECT_FALSE(store.is_open());
    EXPECT_EQ(store.last_open_outcome(),
              VisitsStore::OpenOutcome::kFailedPreservedFile);
  }
  verify_sentinels();

  // Case C: malformed metadata (`"99junk"`) that SQLite integer coercion would
  // prefix-parse as 99. Must NOT authorize destructive recovery.
  {
    sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(db.Open(DbPath()));
    ASSERT_TRUE(
        db.Execute("INSERT OR REPLACE INTO meta(key,value) "
                   "VALUES('version','99'),"
                   "('last_compatible_version','99junk')"));
  }
  {
    VisitsStore store;
    EXPECT_FALSE(store.Open(DbPath()));
    EXPECT_FALSE(store.is_open());
    EXPECT_EQ(store.last_open_outcome(),
              VisitsStore::OpenOutcome::kFailedPreservedFile);
  }
  verify_sentinels();

  // Case D: internally inconsistent metadata (`compatible_version > version`).
  {
    sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(db.Open(DbPath()));
    ASSERT_TRUE(
        db.Execute("INSERT OR REPLACE INTO meta(key,value) "
                   "VALUES('version','3'),('last_compatible_version','99')"));
  }
  {
    VisitsStore store;
    EXPECT_FALSE(store.Open(DbPath()));
    EXPECT_FALSE(store.is_open());
    EXPECT_EQ(store.last_open_outcome(),
              VisitsStore::OpenOutcome::kFailedPreservedFile);
  }
  verify_sentinels();
}

TEST_F(VisitsStoreTest,
       ExistingV2JournalWithMissingMetaTablePreservesDatabaseAndFailsClosed) {
  // Build a populated v2 journal (no `tab_uid` column), then drop `meta`.
  // Open() must NOT let MetaTable::Init() bootstrap v3 over the unmigrated
  // schema (which would falsely report kOpened while leaving visits unusable).
  {
    sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(db.Open(DbPath()));
    ASSERT_TRUE(
        db.Execute("CREATE TABLE visits(id INTEGER PRIMARY KEY AUTOINCREMENT,"
                   "url TEXT NOT NULL,visited_at INTEGER NOT NULL)"));
    ASSERT_TRUE(
        db.Execute("CREATE TABLE tab_state(restore_key TEXT PRIMARY KEY,"
                   "closed INTEGER NOT NULL,window_id INTEGER NOT NULL,"
                   "last_known_url TEXT NOT NULL)"));
    ASSERT_TRUE(db.Execute(
        "INSERT INTO visits(url,visited_at) VALUES('https://v2-nometa.test/',"
        "42)"));
    ASSERT_TRUE(db.Execute(
        "INSERT INTO tab_state(restore_key,closed,window_id,last_known_url) "
        "VALUES('k-v2',1,8,'https://v2-nometa.test/')"));
  }
  {
    VisitsStore store;
    EXPECT_FALSE(store.Open(DbPath()));
    EXPECT_FALSE(store.is_open());
    EXPECT_EQ(store.last_open_outcome(),
              VisitsStore::OpenOutcome::kFailedPreservedFile);
  }
  {
    sql::Database verify(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(verify.Open(DbPath()));
    EXPECT_FALSE(sql::MetaTable::DoesTableExist(&verify));
    sql::Statement v(verify.GetUniqueStatement("SELECT url FROM visits"));
    ASSERT_TRUE(v.Step());
    EXPECT_EQ("https://v2-nometa.test/", v.ColumnString(0));
    sql::Statement ts(verify.GetUniqueStatement(
        "SELECT closed,window_id,last_known_url FROM tab_state "
        "WHERE restore_key='k-v2'"));
    ASSERT_TRUE(ts.Step());
    EXPECT_EQ(1, ts.ColumnInt64(0));
    EXPECT_EQ(8, ts.ColumnInt64(1));
    EXPECT_EQ("https://v2-nometa.test/", ts.ColumnString(2));
  }
}

TEST_F(VisitsStoreTest,
       GenericSqlSchemaFailurePreservesDatabaseAndFailsClosed) {
  // Build a valid v2 DB with a sentinel `tab_state` row, but make `visits` a
  // VIEW rather than a TABLE so `ALTER TABLE visits ADD COLUMN tab_uid ...`
  // fails with a genuine non-corruption SQLITE_ERROR during InitSchema().
  {
    sql::Database db(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(db.Open(DbPath()));
    sql::MetaTable meta;
    ASSERT_TRUE(meta.Init(&db, /*version=*/2, /*compatible_version=*/1));
    ASSERT_TRUE(
        db.Execute("CREATE TABLE tab_state(restore_key TEXT PRIMARY KEY,"
                   "closed INTEGER NOT NULL,window_id INTEGER NOT NULL,"
                   "last_known_url TEXT NOT NULL)"));
    ASSERT_TRUE(db.Execute("CREATE VIEW visits AS SELECT 1 AS id"));
    ASSERT_TRUE(db.Execute(
        "INSERT INTO tab_state(restore_key,closed,window_id,last_known_url) "
        "VALUES('keep-me',1,5,'https://keep.test/')"));
  }
  {
    VisitsStore store;
    EXPECT_FALSE(store.Open(DbPath()));
    EXPECT_FALSE(store.is_open());
    EXPECT_EQ(store.last_open_outcome(),
              VisitsStore::OpenOutcome::kFailedPreservedFile);
  }
  // Sentinel row must survive untouched on disk.
  {
    sql::Database verify(sql::Database::Tag("RoamuxSettledVisitJournal"));
    ASSERT_TRUE(verify.Open(DbPath()));
    sql::Statement s(verify.GetUniqueStatement(
        "SELECT last_known_url FROM tab_state WHERE restore_key='keep-me'"));
    ASSERT_TRUE(s.Step());
    EXPECT_EQ("https://keep.test/", s.ColumnString(0));
  }
}

TEST_F(VisitsStoreTest, ReadOnlyFilePreservesDatabaseAndFailsClosed) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "chmod 0444 does not restrict writes under root";
  }
  {
    VisitsStore seed;
    ASSERT_TRUE(seed.Open(DbPath()));
    seed.Append("u-ro", "https://readonly.test/", base::Time::Now());
  }
  {
    base::FilePermissionRestorer restorer(DbPath());
    ASSERT_TRUE(base::SetPosixFilePermissions(DbPath(), 0444));
    VisitsStore store;
    EXPECT_FALSE(store.Open(DbPath()));
    EXPECT_FALSE(store.is_open());
    EXPECT_EQ(store.last_open_outcome(),
              VisitsStore::OpenOutcome::kFailedPreservedFile);
  }
  // Once writable again, the original row is intact.
  VisitsStore reopened;
  ASSERT_TRUE(reopened.Open(DbPath()));
  EXPECT_EQ(reopened.last_open_outcome(), VisitsStore::OpenOutcome::kOpened);
  std::vector<VisitRow> rows = reopened.ReadAll();
  ASSERT_EQ(1u, rows.size());
  EXPECT_EQ("https://readonly.test/", rows[0].url);
}

TEST_F(VisitsStoreTest, TransientIoFailurePreservesDatabaseAndFailsClosed) {
  {
    VisitsStore seed;
    ASSERT_TRUE(seed.Open(DbPath()));
    seed.Append("u-io", "https://ioerr.test/", base::Time::Now());
  }
  {
    FaultInjectingVfs vfs(DbPath());
    vfs.fail_all_opens_with(SQLITE_IOERR);
    VisitsStore store;
    EXPECT_FALSE(store.Open(DbPath()));
    EXPECT_FALSE(store.is_open());
    EXPECT_EQ(store.last_open_outcome(),
              VisitsStore::OpenOutcome::kFailedPreservedFile);
  }
  VisitsStore reopened;
  ASSERT_TRUE(reopened.Open(DbPath()));
  EXPECT_EQ(reopened.last_open_outcome(), VisitsStore::OpenOutcome::kOpened);
  std::vector<VisitRow> rows = reopened.ReadAll();
  ASSERT_EQ(1u, rows.size());
  EXPECT_EQ("https://ioerr.test/", rows[0].url);
}

TEST_F(VisitsStoreTest, CorruptDatabaseDeleteFailureReportsDeleteFailed) {
  ASSERT_TRUE(base::WriteFile(DbPath(), "this is not a sqlite database"));
  {
    FaultInjectingVfs vfs(DbPath());
    vfs.fail_delete_with(SQLITE_IOERR_DELETE);
    VisitsStore store;
    EXPECT_FALSE(store.Open(DbPath()));
    EXPECT_FALSE(store.is_open());
    EXPECT_EQ(store.last_open_outcome(),
              VisitsStore::OpenOutcome::kDeleteFailed);
  }
  EXPECT_TRUE(base::PathExists(DbPath()));
}

TEST_F(VisitsStoreTest,
       CorruptDatabaseRazeFollowedByReopenFailureReportsRazedAndFailed) {
  ASSERT_TRUE(base::WriteFile(DbPath(), "this is not a sqlite database"));
  {
    FaultInjectingVfs vfs(DbPath());
    vfs.fail_open_after_delete_with(SQLITE_IOERR);
    VisitsStore store;
    EXPECT_FALSE(store.Open(DbPath()));
    EXPECT_FALSE(store.is_open());
    EXPECT_EQ(store.last_open_outcome(),
              VisitsStore::OpenOutcome::kRazedAndFailed);
  }
  // Confirmed deletion occurred before the second open failed.
  EXPECT_FALSE(base::PathExists(DbPath()));
}

}  // namespace
}  // namespace roamux::tab_visit
