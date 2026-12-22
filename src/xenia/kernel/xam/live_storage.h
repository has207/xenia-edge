/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_LIVE_STORAGE_H_
#define XENIA_KERNEL_XAM_LIVE_STORAGE_H_

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Files titles keep in Live storage (shared by all players, per user, or game
// clips) and where Xenia stores them instead.
namespace xe::kernel::xam {

// XSTORAGE_FACILITY.
inline constexpr uint32_t kGameClipFacility = 1;
inline constexpr uint32_t kTitleFacility = 2;
inline constexpr uint32_t kUserFacility = 3;

// The server path XStorageBuildServerPath gives a file in |facility|: |xuid|'s
// game clip on leaderboard |leaderboard_id| of title |title_id|, the title's
// shared |file_name|, or |xuid|'s own |file_name|. Nullopt for an unknown
// facility or a missing file name.
std::optional<std::string> BuildServerPath(uint32_t facility, uint32_t title_id,
                                           uint64_t xuid,
                                           uint32_t leaderboard_id,
                                           std::string_view file_name);

// A file a server path names.
struct StoredFile {
  // Path under the storage folder, in the netplay fork's layout.
  std::filesystem::path path;
  // Owner XUID, 0 for title files.
  uint64_t owner = 0;
};
// Nullopt for an unknown path format or a file name that isn't the same plain
// file on every host.
std::optional<StoredFile> FindStoredFile(std::string_view server_path);

// The title and name in the server path of a title's shared file. In a path to
// list files by, the name is a pattern. Nullopt for other paths.
struct TitlePath {
  uint32_t title_id = 0;
  std::string_view name;
};
std::optional<TitlePath> ParseTitlePath(std::string_view server_path);

// Whether a title can have a shared file called |name|.
bool IsTitleFileName(std::string_view name);

// The folder of a title's shared files under the storage folder.
std::filesystem::path TitleFolder(uint32_t title_id);

// A storage request as titles send it, big-endian: user index, server path
// length in characters, the path, then the size and address of the file's
// buffer. Deletes have no buffer.
struct StorageRequest {
  uint32_t user_index = 0;
  std::u16string path;
  uint32_t buffer_size = 0;
  uint32_t buffer_address = 0;
};
// Nullopt if the request is too short or its buffer runs past the top of
// memory.
std::optional<StorageRequest> ParseStorageRequest(
    std::span<const uint8_t> request, bool has_buffer);

// A request to list files, which ends in how many to skip and the most to
// return instead of a buffer.
struct ListRequest {
  uint32_t user_index = 0;
  std::u16string path;
  uint32_t start = 0;
  uint32_t limit = 0;
};
// Nullopt if the request is too short.
std::optional<ListRequest> ParseListRequest(std::span<const uint8_t> request);

// A file shared by a title's players. The times are FILETIMEs.
struct TitleFile {
  std::string name;
  uint32_t size = 0;
  uint64_t created = 0;
  uint64_t modified = 0;
  // Only set for Live's.
  std::array<uint8_t, 20> sha1 = {};
};

// Whether |local| was modified after |live|, to the second as some hosts keep
// no more.
bool NewerThanLive(const TitleFile& local, const TitleFile& live);

// The files in either list, newest first. One in both is listed once as the
// newer of the two.
std::vector<TitleFile> MergeTitleFiles(std::span<const TitleFile> live,
                                       std::span<const TitleFile> local);

// The shared files Live had and where they can be downloaded.
class LiveFiles {
 public:
  // Reads the index the build makes. Nullopt if it isn't one.
  static std::optional<LiveFiles> Parse(std::string_view json);

  std::span<const TitleFile> List(uint32_t title_id) const;
  // The version of the title its files were archived with, as in its XEX
  // header. 0 if Live had no files for it.
  uint32_t Version(uint32_t title_id) const;
  // Whether |version| of the title is older than that. Ignores the last number,
  // which differs between releases of a title with the same update.
  bool NeedsUpdate(uint32_t title_id, uint32_t version) const;
  // Null if Live had no such file. Ignores case.
  const TitleFile* Find(uint32_t title_id, std::string_view name) const;

  // Where |file| of title |title_id| can be downloaded.
  std::string Url(uint32_t title_id, const TitleFile& file) const;

 private:
  struct TitleFiles {
    uint32_t version = 0;
    std::vector<TitleFile> files;
  };

  std::string url_;
  std::map<uint32_t, TitleFiles> titles_;
};

// Fills |results|, a buffer at guest address |address|, with
// XSTORAGE_ENUMERATE_RESULTS for |files| of title |title_id|, skipping |start|
// and returning up to |limit| of those that fit. False if not even one does.
bool WriteTitleFiles(std::span<uint8_t> results, uint32_t address,
                     uint32_t title_id, std::span<const TitleFile> files,
                     uint32_t start, uint32_t limit);

}  // namespace xe::kernel::xam

#endif  // XENIA_KERNEL_XAM_LIVE_STORAGE_H_
