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

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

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

}  // namespace xe::kernel::xam

#endif  // XENIA_KERNEL_XAM_LIVE_STORAGE_H_
