/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/live_storage.h"

#include <algorithm>
#include <charconv>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"

namespace xe::kernel::xam {
namespace {

// Parses |text| as exactly |digits| hex digits.
std::optional<uint64_t> Hex(std::string_view text, size_t digits) {
  uint64_t value = 0;
  const char* end = text.data() + text.size();
  if (text.size() != digits ||
      std::from_chars(text.data(), end, value, 16).ptr != end) {
    return std::nullopt;
  }
  return value;
}

// The rest of |text| after |prefix|, or nullopt if |text| doesn't start with
// |prefix|.
std::optional<std::string_view> After(std::string_view text,
                                      std::string_view prefix) {
  if (!text.starts_with(prefix)) {
    return std::nullopt;
  }
  return text.substr(prefix.size());
}

std::optional<uint64_t> HexAfter(std::string_view text, std::string_view prefix,
                                 size_t digits) {
  const auto rest = After(text, prefix);
  return rest ? Hex(*rest, digits) : std::nullopt;
}

// Whether Windows treats |name| as a reserved device name such as CON or COM1,
// with or without an extension.
bool DeviceName(std::string_view name) {
  std::string stem(name.substr(0, name.find('.')));
  for (char& c : stem) {
    c = c >= 'a' && c <= 'z' ? char(c - 'a' + 'A') : c;
  }
  if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL") {
    return true;
  }
  return stem.size() == 4 &&
         (stem.starts_with("COM") || stem.starts_with("LPT")) &&
         stem[3] >= '1' && stem[3] <= '9';
}

// |name| as a host path, or nullopt if it wouldn't be the same plain file on
// every host. Windows drops trailing dots and spaces.
std::optional<std::filesystem::path> FileName(std::string_view name) {
  if (name.empty() || name.back() == '.' || name.back() == ' ' ||
      DeviceName(name) || std::ranges::any_of(name, [](char c) {
        return uint8_t(c) < 0x20 || c == 0x7F ||
               std::string_view("<>:\"/\\|?*").find(c) !=
                   std::string_view::npos;
      })) {
    return std::nullopt;
  }
  return std::filesystem::path(std::u8string(
      reinterpret_cast<const char8_t*>(name.data()), name.size()));
}

std::string Title(uint64_t title_id) { return fmt::format("{:08X}", title_id); }

std::string Xuid(uint64_t xuid) { return fmt::format("{:016X}", xuid); }

}  // namespace

std::optional<std::string> BuildServerPath(uint32_t facility, uint32_t title_id,
                                           uint64_t xuid,
                                           uint32_t leaderboard_id,
                                           std::string_view file_name) {
  switch (facility) {
    case kGameClipFacility:
      return fmt::format("//xestats/u:{:016x}/{:08x}/{:08x}", xuid, title_id,
                         leaderboard_id);
    case kTitleFacility:
      if (file_name.empty()) {
        return std::nullopt;
      }
      return fmt::format("//title.{:08x}/t:{:08x}/{}", title_id, title_id,
                         file_name);
    case kUserFacility:
      if (file_name.empty()) {
        return std::nullopt;
      }
      return fmt::format("//tuser.{:08x}/u:{:016x}/{:08x}/{}", title_id, xuid,
                         title_id, file_name);
  }
  return std::nullopt;
}

std::optional<StoredFile> FindStoredFile(std::string_view server_path) {
  const auto rest = After(server_path, "//");
  if (!rest) {
    return std::nullopt;
  }
  std::vector<std::string_view> parts;
  size_t start = 0;
  for (size_t slash; (slash = rest->find('/', start)) != rest->npos;
       start = slash + 1) {
    parts.push_back(rest->substr(start, slash - start));
  }
  parts.push_back(rest->substr(start));
  const std::filesystem::path title_dir("title");
  if (parts.size() == 4 && parts[0] == "xestats") {
    const auto xuid = HexAfter(parts[1], "u:", 16);
    const auto title_id = Hex(parts[2], 8);
    const auto leaderboard = Hex(parts[3], 8);
    if (xuid && title_id && leaderboard) {
      return StoredFile{std::filesystem::path("clips") / title_dir /
                            Title(*title_id) / Xuid(*xuid) /
                            Title(*leaderboard),
                        *xuid};
    }
    return std::nullopt;
  }
  if (parts.size() == 3) {
    const auto title_id = HexAfter(parts[0], "title.", 8);
    const auto name = FileName(parts[2]);
    if (title_id && HexAfter(parts[1], "t:", 8) == title_id && name) {
      return StoredFile{title_dir / Title(*title_id) / *name, 0};
    }
    return std::nullopt;
  }
  if (parts.size() == 4) {
    const auto title_id = HexAfter(parts[0], "tuser.", 8);
    const auto xuid = HexAfter(parts[1], "u:", 16);
    const auto name = FileName(parts[3]);
    if (title_id && xuid && Hex(parts[2], 8) == title_id && name) {
      return StoredFile{std::filesystem::path("user") / Xuid(*xuid) /
                            title_dir / Title(*title_id) / *name,
                        *xuid};
    }
  }
  return std::nullopt;
}

std::optional<StorageRequest> ParseStorageRequest(
    std::span<const uint8_t> request, bool has_buffer) {
  auto read = [&request](size_t offset) {
    return uint32_t(request[offset]) << 24 |
           uint32_t(request[offset + 1]) << 16 |
           uint32_t(request[offset + 2]) << 8 | request[offset + 3];
  };
  if (request.size() < 8) {
    return std::nullopt;
  }
  StorageRequest parsed;
  parsed.user_index = read(0);
  const size_t length = read(4);
  const size_t path_end = 8 + length * 2;
  if (request.size() < path_end + (has_buffer ? 8 : 0)) {
    return std::nullopt;
  }
  for (size_t offset = 8; offset < path_end; offset += 2) {
    const auto unit = char16_t(request[offset] << 8 | request[offset + 1]);
    if (!unit) {
      break;
    }
    parsed.path.push_back(unit);
  }
  if (has_buffer) {
    parsed.buffer_size = read(path_end);
    parsed.buffer_address = read(path_end + 4);
    if (uint64_t(parsed.buffer_address) + parsed.buffer_size > uint64_t(1)
                                                                   << 32) {
      return std::nullopt;
    }
  }
  return parsed;
}

}  // namespace xe::kernel::xam
