// SPDX-License-Identifier: Apache-2.0
#include "roamux/browser/tab_visit/visits_store.h"

#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/logging.h"
#include "base/strings/string_number_conversions.h"
#include "sql/meta_table.h"
#include "sql/sqlite_result_code_values.h"
#include "sql/statement.h"
#include "sql/transaction.h"

namespace roamux::tab_visit {

namespace {

// SQLite UMA tag — registered as a variant in
// tools/metrics/histograms/metadata/sql/histograms.xml (patch 0015).
constexpr char kDatabaseTag[] = "RoamuxSettledVisitJournal";

// v1 (roam-21): the `visits` table. v2 (roam-22): adds the `tab_state` sidecar.
// v3 (roam-26): adds the durable `tab_uid` column to `visits` so the settled-
// visit journal is keyed by the durable per-tab uid (§6.2) and the MRU survives
// a restart. Compatible version stays 1 — an older build can still open a v3 DB
// (it ignores the extra column / table).
constexpr int kCurrentVersion = 3;
constexpr int kCompatibleVersion = 1;

// Returns true ONLY for positive SQLite corruption codes (handling extended
// result codes via primary-code masking). Non-corruption and ambiguous codes
// (SQLITE_BUSY, SQLITE_LOCKED, SQLITE_PERM, SQLITE_CANTOPEN, SQLITE_READONLY,
// SQLITE_IOERR, SQLITE_FULL, generic SQLITE_ERROR, etc.) return false so valid
// user data is never deleted on contention, permission, or transient failures.
bool IsPositiveCorruptionError(int sqlite_error_code) {
  const int primary = sqlite_error_code & 0xff;
  return primary == static_cast<int>(sql::SqliteResultCode::kCorrupt) ||
         primary == static_cast<int>(sql::SqliteResultCode::kNotADatabase);
}

// Parses a strictly positive base-10 integer string with no surrounding
// whitespace, sign, or trailing characters (unlike sqlite3_column_int64, which
// accepts numeric prefixes such as "99junk").
[[nodiscard]] bool ParseStrictPositiveVersion(std::string_view value,
                                              int* out) {
  if (value.empty()) {
    return false;
  }
  for (unsigned char ch : value) {
    if (ch < '0' || ch > '9') {
      return false;
    }
  }
  int parsed = 0;
  if (!base::StringToInt(value, &parsed) || parsed <= 0) {
    return false;
  }
  *out = parsed;
  return true;
}

int64_t ToStorage(base::Time t) {
  return t.ToDeltaSinceWindowsEpoch().InMicroseconds();
}

base::Time FromStorage(int64_t v) {
  return base::Time::FromDeltaSinceWindowsEpoch(base::Microseconds(v));
}

}  // namespace

VisitsStore::VisitsStore() : db_(sql::Database::Tag(kDatabaseTag)) {}

VisitsStore::~VisitsStore() = default;

bool VisitsStore::TryOpenAndInit(const base::FilePath& db_path,
                                 bool* saw_corruption_error,
                                 InitSchemaStatus* init_status) {
  *saw_corruption_error = false;
  *init_status = InitSchemaStatus::kError;

  // Capture SQLite error codes synchronously during this attempt: on native
  // sqlite3_open_v2() failure, sql::Database closes the handle before returning
  // false and GetErrorCode() collapses to generic SQLITE_ERROR. The callback
  // only records diagnostics and never mutates `db_` (sql/database.h:530-549).
  db_.set_error_callback(base::BindRepeating(
      [](bool* saw_corruption, int extended_error, sql::Statement*) {
        if (IsPositiveCorruptionError(extended_error)) {
          *saw_corruption = true;
        }
      },
      base::Unretained(saw_corruption_error)));
  base::ScopedClosureRunner reset_error_cb(base::BindOnce(
      &sql::Database::reset_error_callback, base::Unretained(&db_)));

  if (!db_.Open(db_path)) {
    db_.Close();
    DVLOG(1) << "Roamux journal database open failed";
    return false;
  }
  *init_status = InitSchema();
  if (*init_status != InitSchemaStatus::kOk) {
    db_.Close();
    return false;
  }
  return true;
}

bool VisitsStore::Open(const base::FilePath& db_path) {
  db_.Close();
  last_open_outcome_.reset();

  bool saw_corruption_error = false;
  InitSchemaStatus init_status = InitSchemaStatus::kError;
  if (TryOpenAndInit(db_path, &saw_corruption_error, &init_status)) {
    last_open_outcome_ = OpenOutcome::kOpened;
    return true;
  }

  const bool should_raze = saw_corruption_error ||
                           init_status == InitSchemaStatus::kIncompatibleSchema;
  if (!should_raze) {
    LOG(WARNING) << "Roamux settled-visit journal failed to open cleanly; "
                    "preserving existing file.";
    last_open_outcome_ = OpenOutcome::kFailedPreservedFile;
    return false;
  }

  // Confirmed corruption or verified incompatible future schema. `db_` is
  // already closed (TryOpenAndInit closed it), satisfying Database::Delete()'s
  // no-open-connection precondition.
  if (!sql::Database::Delete(db_path)) {
    LOG(WARNING) << "Roamux settled-visit journal could not delete corrupt or "
                    "incompatible database.";
    last_open_outcome_ = OpenOutcome::kDeleteFailed;
    return false;
  }

  bool retry_corruption = false;
  InitSchemaStatus retry_status = InitSchemaStatus::kError;
  if (TryOpenAndInit(db_path, &retry_corruption, &retry_status)) {
    LOG(WARNING) << "Roamux settled-visit journal razed and reopened corrupt "
                    "or incompatible database.";
    last_open_outcome_ = OpenOutcome::kRazedAndReopened;
    return true;
  }

  LOG(WARNING) << "Roamux settled-visit journal razed corrupt or incompatible "
                  "database but reopen failed.";
  last_open_outcome_ = OpenOutcome::kRazedAndFailed;
  return false;
}

bool VisitsStore::OpenInMemory() {
  db_.Close();
  last_open_outcome_.reset();
  if (db_.OpenInMemory() && InitSchema() == InitSchemaStatus::kOk) {
    last_open_outcome_ = OpenOutcome::kOpened;
    return true;
  }
  db_.Close();
  last_open_outcome_ = OpenOutcome::kFailedPreservedFile;
  LOG(ERROR) << "Roamux in-memory journal initialization failed";
  return false;
}

VisitsStore::InitSchemaStatus VisitsStore::InitSchema() {
  static constexpr char kCreateVisits[] =
      "CREATE TABLE IF NOT EXISTS visits("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,"
      "tab_uid TEXT NOT NULL DEFAULT '',"
      "url TEXT NOT NULL,"
      "visited_at INTEGER NOT NULL)";
  // The persisted tab-state sidecar (roam-22). Keyed by the durable
  // restore_key; mutable (upsert). It deliberately has NO
  // liveSessionId/liveTabs column — those are volatile, in-memory-only, and
  // must never be persisted.
  static constexpr char kCreateTabState[] =
      "CREATE TABLE IF NOT EXISTS tab_state("
      "restore_key TEXT PRIMARY KEY,"
      "closed INTEGER NOT NULL,"
      "window_id INTEGER NOT NULL,"
      "last_known_url TEXT NOT NULL)";

  // Distinguish a fresh database from an existing journal whose `meta` table is
  // missing: MetaTable::Init() would otherwise create a fresh v3 meta table
  // over an unmigrated v1/v2 schema and report kOpened despite missing columns.
  if (!sql::MetaTable::DoesTableExist(&db_) &&
      (db_.DoesTableExist("visits") || db_.DoesTableExist("tab_state"))) {
    DVLOG(1) << "Roamux journal metadata table missing";
    return InitSchemaStatus::kError;
  }

  sql::MetaTable meta;
  if (!meta.Init(&db_, kCurrentVersion, kCompatibleVersion)) {
    DVLOG(1) << "Roamux journal metadata initialization failed";
    return InitSchemaStatus::kError;
  }

  // Read both version values as strings and validate complete positive integer
  // conversion plus `0 < compatible_version <= version` BEFORE authorizing
  // incompatible-schema recovery: MetaTable's integer getters coerce prefixes
  // like "99junk" via sqlite3_column_int64 and return 0 on read failures.
  std::string version_str;
  std::string compatible_version_str;
  int version = 0;
  int compatible_version = 0;
  if (!meta.GetValue("version", &version_str) ||
      !meta.GetValue("last_compatible_version", &compatible_version_str) ||
      !ParseStrictPositiveVersion(version_str, &version) ||
      !ParseStrictPositiveVersion(compatible_version_str,
                                  &compatible_version) ||
      compatible_version > version) {
    DVLOG(1) << "Roamux journal version metadata unreadable or invalid";
    return InitSchemaStatus::kError;
  }
  if (compatible_version > kCurrentVersion) {
    DVLOG(1) << "Roamux journal requires a newer schema";
    return InitSchemaStatus::kIncompatibleSchema;
  }

  if (!db_.Execute(kCreateVisits) || !db_.Execute(kCreateTabState)) {
    DVLOG(1) << "Roamux journal table creation failed";
    return InitSchemaStatus::kError;
  }
  // Forward migration to v3. The `tab_state` table was created idempotently
  // above (the v1->v2 step). The v2->v3 step adds the `tab_uid` column to an
  // existing `visits` table — but `ALTER TABLE ADD COLUMN` is NOT idempotent,
  // so it is guarded by a column-existence check and wrapped with the version
  // bump in a single transaction. A crash after the ALTER but before the bump
  // leaves a partial DB (column present, version 2); the guard then skips the
  // ALTER and just bumps — no duplicate-column error, no raze, rows preserved.
  if (version < kCurrentVersion) {
    sql::Transaction txn(&db_);
    if (!txn.Begin()) {
      DVLOG(1) << "Roamux journal migration could not begin";
      return InitSchemaStatus::kError;
    }
    if (!db_.DoesColumnExist("visits", "tab_uid") &&
        !db_.Execute(
            "ALTER TABLE visits ADD COLUMN tab_uid TEXT NOT NULL DEFAULT ''")) {
      DVLOG(1) << "Roamux journal migration could not add tab UID column";
      return InitSchemaStatus::kError;
    }
    if (!meta.SetVersionNumber(kCurrentVersion) || !txn.Commit()) {
      DVLOG(1) << "Roamux journal migration could not save version or commit";
      return InitSchemaStatus::kError;
    }
  }
  return InitSchemaStatus::kOk;
}

void VisitsStore::UpsertTabState(const TabStateRow& row) {
  if (!db_.is_open()) {
    DVLOG(1) << "Roamux tab state write skipped because journal is closed";
    return;
  }
  sql::Statement s(db_.GetUniqueStatement(
      "INSERT OR REPLACE INTO "
      "tab_state(restore_key,closed,window_id,last_known_url) "
      "VALUES(?,?,?,?)"));
  s.BindString(0, row.restore_key);
  s.BindInt64(1, row.closed ? 1 : 0);
  s.BindInt64(2, row.window_id);
  s.BindString(3, row.last_known_url);
  s.Run();
}

std::optional<TabStateRow> VisitsStore::GetTabState(
    const std::string& restore_key) {
  if (!db_.is_open()) {
    DVLOG(1) << "Roamux tab state lookup skipped because journal is closed";
    return std::nullopt;
  }
  sql::Statement s(db_.GetUniqueStatement(
      "SELECT restore_key,closed,window_id,last_known_url FROM tab_state "
      "WHERE restore_key=?"));
  s.BindString(0, restore_key);
  if (!s.Step()) {
    return std::nullopt;
  }
  TabStateRow row;
  row.restore_key = s.ColumnString(0);
  row.closed = s.ColumnInt64(1) != 0;
  row.window_id = s.ColumnInt64(2);
  row.last_known_url = s.ColumnString(3);
  return row;
}

std::vector<TabStateRow> VisitsStore::ReadTabStates() {
  std::vector<TabStateRow> rows;
  if (!db_.is_open()) {
    DVLOG(1) << "Roamux tab state read skipped because journal is closed";
    return rows;
  }
  sql::Statement s(db_.GetUniqueStatement(
      "SELECT restore_key,closed,window_id,last_known_url FROM tab_state "
      "ORDER BY restore_key ASC"));
  while (s.Step()) {
    TabStateRow row;
    row.restore_key = s.ColumnString(0);
    row.closed = s.ColumnInt64(1) != 0;
    row.window_id = s.ColumnInt64(2);
    row.last_known_url = s.ColumnString(3);
    rows.push_back(std::move(row));
  }
  return rows;
}

void VisitsStore::Append(const std::string& tab_uid,
                         const std::string& url,
                         base::Time visited_at) {
  if (!db_.is_open()) {
    DVLOG(1) << "Roamux visit append skipped because journal is closed";
    return;
  }
  sql::Transaction transaction(&db_);
  if (!transaction.Begin()) {
    LOG(WARNING) << "Roamux could not begin visit append transaction";
    return;
  }

  sql::Statement insert(db_.GetUniqueStatement(
      "INSERT INTO visits(tab_uid,url,visited_at) VALUES(?,?,?)"));
  insert.BindString(0, tab_uid);
  insert.BindString(1, url);
  insert.BindInt64(2, ToStorage(visited_at));
  if (!insert.Run()) {
    LOG(WARNING) << "Roamux visit insert failed";
    return;
  }

  // FIFO trim: keep only the newest kMaxVisits rows (oldest-out). At the
  // (kMaxVisits+1)th append this evicts exactly one row.
  sql::Statement trim(db_.GetUniqueStatement(
      "DELETE FROM visits WHERE id NOT IN "
      "(SELECT id FROM visits ORDER BY id DESC LIMIT ?)"));
  trim.BindInt64(0, static_cast<int64_t>(kMaxVisits));
  if (!trim.Run()) {
    LOG(WARNING) << "Roamux visit history trim failed";
    return;
  }

  transaction.Commit();
}

std::vector<VisitRow> VisitsStore::ReadAll() {
  std::vector<VisitRow> rows;
  if (!db_.is_open()) {
    DVLOG(1) << "Roamux visit read skipped because journal is closed";
    return rows;
  }
  sql::Statement s(db_.GetUniqueStatement(
      "SELECT id,tab_uid,url,visited_at FROM visits ORDER BY id ASC"));
  while (s.Step()) {
    VisitRow row;
    row.id = s.ColumnInt64(0);
    row.tab_uid = s.ColumnString(1);
    row.url = s.ColumnString(2);
    row.visited_at = FromStorage(s.ColumnInt64(3));
    rows.push_back(std::move(row));
  }
  return rows;
}

size_t VisitsStore::RowCount() {
  if (!db_.is_open()) {
    DVLOG(1) << "Roamux visit count unavailable because journal is closed";
    return 0;
  }
  sql::Statement s(db_.GetUniqueStatement("SELECT COUNT(*) FROM visits"));
  if (s.Step()) {
    return static_cast<size_t>(s.ColumnInt64(0));
  }
  LOG(WARNING) << "Roamux visit count query failed";
  return 0;
}

void VisitsStore::ClearForBrowsingDataRemoval(base::Time begin,
                                              base::Time end) {
  if (!db_.is_open()) {
    LOG(WARNING) << "Roamux cannot clear visits because journal is closed";
    return;
  }
  sql::Transaction transaction(&db_);
  if (!transaction.Begin()) {
    LOG(ERROR) << "Roamux could not begin visit removal transaction";
    return;
  }

  // (1) Delete settled visits in the [begin, end) range — begin-INCLUSIVE,
  // end-EXCLUSIVE, matching Chromium history semantics. Open bounds arrive as a
  // null begin (all-time lower) and/or a max end (all-time upper); represent
  // them with the int64 extremes rather than serializing base::Time::Max()
  // through ToStorage (which would overflow). All real visited_at values sit
  // far inside (INT64_MIN, INT64_MAX), so a null-begin + max-end truncates
  // every row and an exact-`end` row is never deleted.
  sql::Statement del(db_.GetUniqueStatement(
      "DELETE FROM visits WHERE visited_at >= ? AND visited_at < ?"));
  del.BindInt64(0, begin.is_null() ? std::numeric_limits<int64_t>::min()
                                   : ToStorage(begin));
  del.BindInt64(
      1, end.is_max() ? std::numeric_limits<int64_t>::max() : ToStorage(end));
  if (!del.Run()) {
    LOG(ERROR) << "Roamux visit removal failed";
    return;
  }

  // (2) GC orphaned CLOSED tab_state rows: a closed row (closed=1) whose
  // durable uid no longer appears in any SURVIVING visit. Live rows (closed=0)
  // are NEVER touched (live-tab liveness must survive a clear, §6.9). Legacy
  // empty-uid visits are excluded from the reference set.
  sql::Statement gc(db_.GetUniqueStatement(
      "DELETE FROM tab_state WHERE closed=1 AND restore_key NOT IN "
      "(SELECT DISTINCT tab_uid FROM visits WHERE tab_uid<>'')"));
  if (!gc.Run()) {
    LOG(ERROR) << "Roamux orphaned tab state removal failed";
    return;
  }

  transaction.Commit();
}

}  // namespace roamux::tab_visit
