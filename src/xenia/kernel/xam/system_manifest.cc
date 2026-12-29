/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/system_manifest.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/memory.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/vfs/entry.h"
#include "xenia/vfs/file.h"

namespace xe {
namespace kernel {
namespace xam {

constexpr size_t kSystemVersionOffset = 0x14C;

// The offsets in the manifest count from the end of its signature.
constexpr size_t kTablesOffset = 0x138;
constexpr size_t kEntryTableOffset = 0x28;
constexpr uint32_t kPackageEntry = 2;

struct X_SYSTEM_MANIFEST_ENTRY {
  be<uint32_t> name_offset;
  be<uint32_t> unk_04[2];
  be<uint32_t> version_offset;
  be<uint32_t> unk_10[2];
  be<uint32_t> type;
  be<uint32_t> unk_1C[12];
  be<uint32_t> content_type;
  be<uint32_t> title_id;
  be<uint32_t> unk_54[2];
  be<uint32_t> file_names_offset;
};
static_assert_size(X_SYSTEM_MANIFEST_ENTRY, 0x60);

constexpr char LowerAscii(char c) {
  return c >= 'A' && c <= 'Z' ? char(c | 0x20) : c;
}

static bool EqualsWithoutCase(std::string_view a, std::string_view b) {
  return std::ranges::equal(
      a, b, [](char x, char y) { return LowerAscii(x) == LowerAscii(y); });
}

static std::vector<uint8_t> ReadSystemManifest() {
  auto entry = kernel_state()->file_system()->ResolvePath(
      fmt::format("{}\\{}", kSystemExtPartition, kSystemManifestName));
  if (!entry) {
    return {};
  }
  vfs::File* file = nullptr;
  if (XFAILED(entry->Open(vfs::FileAccess::kFileReadData, &file))) {
    return {};
  }
  std::vector<uint8_t> manifest(entry->size());
  size_t bytes_read = 0;
  const X_STATUS status = file->ReadSync(manifest, 0, &bytes_read);
  file->Destroy();
  if (XFAILED(status) || bytes_read != manifest.size()) {
    return {};
  }
  return manifest;
}

std::optional<uint32_t> GetSystemManifestVersion(
    std::span<const uint8_t> manifest) {
  if (manifest.size() < kSystemVersionOffset + sizeof(uint32_t) ||
      std::memcmp(manifest.data(), "XMNP", 4) != 0) {
    return std::nullopt;
  }
  return xe::load_and_swap<uint32_t>(&manifest[kSystemVersionOffset]);
}

std::optional<uint32_t> FindSystemManifestFile(
    std::span<const uint8_t> manifest, std::string_view name) {
  if (name.empty() || !GetSystemManifestVersion(manifest)) {
    return std::nullopt;
  }
  // The first copy of a file's name, a big-endian length that counts the
  // terminator and then the string, is followed by its version. It compares
  // bytes rather than decoding UTF-8, as the scan also meets binary data.
  const size_t name_size = name.size() + 1;
  for (size_t i = 0; i + 2 + name_size + 4 <= manifest.size(); ++i) {
    if (xe::load_and_swap<uint16_t>(&manifest[i]) != name_size ||
        manifest[i + 2 + name.size()]) {
      continue;
    }
    const std::string_view listed(
        reinterpret_cast<const char*>(&manifest[i + 2]), name.size());
    if (EqualsWithoutCase(listed, name)) {
      return xe::load_and_swap<uint32_t>(&manifest[i + 2 + name_size]);
    }
  }
  return std::nullopt;
}

std::string SystemExtFolderName(uint32_t version) {
  return fmt::format("{:08x}", version);
}

std::string FindSystemExtFile(std::string_view name) {
  const auto version = FindSystemManifestFile(ReadSystemManifest(), name);
  if (!version) {
    return {};
  }
  return fmt::format("{}\\{}\\{}", kSystemExtPartition,
                     SystemExtFolderName(*version), name);
}

std::optional<SystemPackage> FindSystemManifestPackage(
    std::span<const uint8_t> manifest, std::string_view file_name) {
  if (file_name.empty() || !GetSystemManifestVersion(manifest)) {
    return std::nullopt;
  }
  const auto tables = manifest.subspan(kTablesOffset);
  auto read_u32 = [tables](size_t offset) -> uint32_t {
    return offset + sizeof(uint32_t) <= tables.size()
               ? xe::load_and_swap<uint32_t>(&tables[offset])
               : 0;
  };
  // A length that counts the terminator and then the string.
  auto read_name = [tables](size_t offset) -> std::string_view {
    if (offset + sizeof(uint16_t) > tables.size()) {
      return {};
    }
    const size_t size = xe::load_and_swap<uint16_t>(&tables[offset]);
    offset += sizeof(uint16_t);
    if (!size || offset + size > tables.size()) {
      return {};
    }
    return {reinterpret_cast<const char*>(&tables[offset]), size - 1};
  };
  // The offsets of the items in a table that starts with its item count.
  auto list_items = [&](size_t table, size_t item_size) {
    std::vector<size_t> items;
    const uint32_t count = read_u32(table);
    size_t offset = table + sizeof(uint32_t);
    while (items.size() < count && offset + item_size <= tables.size()) {
      items.push_back(offset);
      offset += item_size;
    }
    return items;
  };

  for (const size_t offset : list_items(read_u32(kEntryTableOffset),
                                        sizeof(X_SYSTEM_MANIFEST_ENTRY))) {
    X_SYSTEM_MANIFEST_ENTRY entry;
    std::memcpy(&entry, &tables[offset], sizeof(entry));
    if (entry.type != kPackageEntry || !entry.file_names_offset) {
      continue;
    }
    for (const size_t name_offset :
         list_items(entry.file_names_offset, sizeof(uint32_t))) {
      if (EqualsWithoutCase(read_name(read_u32(name_offset)), file_name)) {
        return SystemPackage{
            fmt::format("Content\\0000000000000000\\{:08X}\\{:08X}\\{}",
                        uint32_t(entry.title_id), uint32_t(entry.content_type),
                        read_name(entry.name_offset)),
            read_u32(entry.version_offset)};
      }
    }
  }
  return std::nullopt;
}

std::optional<SystemPackage> FindSystemExtPackage(std::string_view file_name) {
  auto package = FindSystemManifestPackage(ReadSystemManifest(), file_name);
  if (package) {
    package->path = fmt::format("{}\\{}", kSystemExtPartition, package->path);
  }
  return package;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
