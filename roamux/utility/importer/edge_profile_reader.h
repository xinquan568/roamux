// SPDX-License-Identifier: Apache-2.0
#ifndef ROAMUX_UTILITY_IMPORTER_EDGE_PROFILE_READER_H_
#define ROAMUX_UTILITY_IMPORTER_EDGE_PROFILE_READER_H_

#include <optional>
#include <vector>

#include "chrome/common/importer/importer_autofill_form_data_entry.h"
#include "components/user_data_importer/common/imported_bookmark_entry.h"
#include "components/user_data_importer/common/importer_data_types.h"
#include "components/user_data_importer/common/importer_url_row.h"

namespace base {
class FilePath;
}

namespace roamux {

// Detects a Chromium Edge profile under the macOS Application Support root
// (DIR_APP_DATA), or returns nullopt. The caller in importer_list.cc checks
// kEdgeImport. Edge import supports bookmarks, history, search engines and
// autofill form data. It never reads the Keychain or imports passwords or
// cookies.
// The returned source_path is the SINGLE point of profile selection
// (roam-202): downstream consumers must propagate it, never re-derive it.
[[nodiscard]] std::optional<user_data_importer::SourceProfile>
DetectEdgeSourceProfile(const base::FilePath& app_data_root);

// roam-202: resolves which profile directory under `<user_data_dir>` an
// import should read, the way Edge itself picks its startup profile:
// Local State's profile.last_used, else its single info_cache entry, else
// Default, else the lowest-numbered "Profile N" — accepting only candidates
// that contain recognizable profile artifacts. Returns an empty path when
// nothing qualifies. Exposed for tests.
[[nodiscard]] base::FilePath ResolveEdgeProfileDir(
    const base::FilePath& user_data_dir);

// Pure, side-effect-free reader for a macOS Chromium-Edge (150.x) profile
// directory. Converts the four supported data types into Chromium importer
// structs.
//
// SECURITY (I-3.1 §5, Step-2 finding 2): the ProfileImport utility service is
// kNoSandbox at this pin, so confinement is our responsibility. Every SQLite
// database is COPIED to a private temp file and opened there — the source
// profile is opened read-only-by-construction (never touched), and a live/
// locked Edge DB cannot corrupt us. No network, no Keychain.
class EdgeProfileReader {
 public:
  explicit EdgeProfileReader(const base::FilePath& profile_dir);
  EdgeProfileReader(const EdgeProfileReader&) = delete;
  EdgeProfileReader& operator=(const EdgeProfileReader&) = delete;
  ~EdgeProfileReader();

  // A missing, locked or malformed source yields an empty vector.
  std::vector<user_data_importer::ImporterURLRow> ReadHistory() const;
  std::vector<user_data_importer::ImportedBookmarkEntry> ReadBookmarks() const;
  std::vector<user_data_importer::SearchEngineInfo> ReadSearchEngines() const;
  std::vector<ImporterAutofillFormDataEntry> ReadAutofill() const;

 private:
  const base::FilePath profile_dir_;
};

}  // namespace roamux

#endif  // ROAMUX_UTILITY_IMPORTER_EDGE_PROFILE_READER_H_
