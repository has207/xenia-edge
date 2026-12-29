/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

#include "xenia/base/memory.h"
#include "xenia/kernel/xam/system_manifest.h"

#include "third_party/catch/include/catch.hpp"

namespace {

using xe::kernel::xam::FindSystemManifestFile;
using xe::kernel::xam::FindSystemManifestPackage;
using xe::kernel::xam::GetSystemManifestVersion;
using xe::kernel::xam::SystemExtFolderName;

void AppendName(std::vector<uint8_t>& manifest, std::string_view name) {
  const size_t offset = manifest.size();
  manifest.resize(offset + 2 + name.size() + 1);
  xe::store_and_swap<uint16_t>(&manifest[offset], uint16_t(name.size() + 1));
  std::memcpy(&manifest[offset + 2], name.data(), name.size());
}

void AppendFile(std::vector<uint8_t>& manifest, std::string_view name,
                uint32_t version) {
  AppendName(manifest, name);
  const size_t offset = manifest.size();
  manifest.resize(offset + 4 + 0x10);
  xe::store_and_swap<uint32_t>(&manifest[offset], version);
}

// Laid out like the 2.0.17559 manifest, which names each file again later
// without its version. Its records start with binary data that can look like a
// name, as at 0x2F0 there.
std::vector<uint8_t> MakeManifest() {
  std::vector<uint8_t> manifest(0x150);
  std::memcpy(manifest.data(), "XMNP", 4);
  xe::store_and_swap<uint32_t>(&manifest[0x14C], 0x20449700);
  for (const uint8_t byte :
       {0x00, 0x09, 0x90, 0x00, 0x00, 0x00, 0x3A, 0x95, 0x00, 0x00, 0x00}) {
    manifest.push_back(byte);
  }
  AppendFile(manifest, "dash.xex", 0x20447600);
  AppendName(manifest, "dash.xex");
  AppendFile(manifest, "Title.Zune.xex", 0x20417F00);
  AppendName(manifest, "Title.Zune.xex");
  return manifest;
}

constexpr size_t kTablesOffset = 0x138;
constexpr size_t kEntrySize = 0x60;

struct ManifestEntry {
  std::string_view name;
  uint32_t type;
  uint32_t version;
  std::vector<std::string_view> file_names;
};

std::vector<uint8_t> MakePackageManifest(
    const std::vector<ManifestEntry>& entries) {
  std::vector<uint8_t> manifest(0x168 + entries.size() * kEntrySize);
  auto store = [&manifest](size_t offset, size_t value) {
    xe::store_and_swap<uint32_t>(&manifest[offset], uint32_t(value));
  };
  // Appended data is referred to by its offset from the tables.
  auto end = [&manifest] { return manifest.size() - kTablesOffset; };

  std::memcpy(manifest.data(), "XMNP", 4);
  store(0x14C, 0x20449700);
  store(kTablesOffset + 0x28, 0x2C);
  store(kTablesOffset + 0x2C, entries.size());
  size_t offset = 0x168;
  for (const ManifestEntry& entry : entries) {
    store(offset, end());
    AppendName(manifest, entry.name);
    store(offset + 0xC, end());
    manifest.resize(manifest.size() + 0x10);
    store(manifest.size() - 0x10, entry.version);
    store(offset + 0x18, entry.type);
    store(offset + 0x4C, 0x8000);
    store(offset + 0x50, 0xFFFE1234);

    std::vector<size_t> name_offsets;
    for (const std::string_view file_name : entry.file_names) {
      name_offsets.push_back(end());
      AppendName(manifest, file_name);
    }
    store(offset + 0x5C, end());
    manifest.resize(manifest.size() + 4 + name_offsets.size() * 4);
    size_t list = manifest.size() - 4 - name_offsets.size() * 4;
    store(list, name_offsets.size());
    for (const size_t name_offset : name_offsets) {
      store(list += 4, name_offset);
    }
    offset += kEntrySize;
  }
  return manifest;
}

TEST_CASE("System manifest packages", "[system_manifest]") {
  const auto manifest = MakePackageManifest(
      {{"flash", 2, 0x20449700, {}},
       {"FFFE123400000001", 2, 0x20447600, {"First.toc"}},
       {"FFFE123400000002", 2, 0x20449700, {"Second.xma", "SecondIndex"}},
       {"plain.xex", 3, 0x20449700, {"PlainIndex"}}});

  SECTION("A file is found in the package that lists it") {
    const auto first = FindSystemManifestPackage(manifest, "First.toc");
    REQUIRE(first);
    REQUIRE(first->path ==
            "Content\\0000000000000000\\FFFE1234\\00008000\\FFFE123400000001");
    REQUIRE(first->version == 0x20447600);

    const auto second = FindSystemManifestPackage(manifest, "SecondIndex");
    REQUIRE(second);
    REQUIRE(second->path ==
            "Content\\0000000000000000\\FFFE1234\\00008000\\FFFE123400000002");
    REQUIRE(second->version == 0x20449700);
  }

  SECTION("Names match whole and without case") {
    REQUIRE(FindSystemManifestPackage(manifest, "secondindex"));
    REQUIRE_FALSE(FindSystemManifestPackage(manifest, "Second"));
    REQUIRE_FALSE(FindSystemManifestPackage(manifest, ""));
    REQUIRE_FALSE(FindSystemManifestPackage(manifest, "Third.toc"));
  }

  SECTION("Only packages are searched") {
    REQUIRE_FALSE(FindSystemManifestPackage(manifest, "PlainIndex"));
    REQUIRE_FALSE(FindSystemManifestPackage(manifest, "FFFE123400000001"));
  }

  SECTION("Every shorter manifest is read within its bounds") {
    for (size_t size = 0; size < manifest.size(); ++size) {
      const std::vector<uint8_t> cut(manifest.begin(), manifest.begin() + size);
      REQUIRE_FALSE(FindSystemManifestPackage(cut, "Third.toc"));
    }
  }

  SECTION("Counts and offsets past the end are read within its bounds") {
    for (size_t offset = 0x150; offset + 4 <= manifest.size(); ++offset) {
      auto corrupt = manifest;
      xe::store_and_swap<uint32_t>(&corrupt[offset], 0xFFFFFFFF);
      REQUIRE_FALSE(FindSystemManifestPackage(corrupt, "Third.toc"));
    }
  }
}

TEST_CASE("System manifest", "[system_manifest]") {
  const auto manifest = MakeManifest();

  SECTION("It describes a system version") {
    REQUIRE(GetSystemManifestVersion(manifest) == 0x20449700);
  }

  SECTION("A file has the version it is listed with") {
    REQUIRE(FindSystemManifestFile(manifest, "dash.xex") == 0x20447600);
    REQUIRE(FindSystemManifestFile(manifest, "Title.Zune.xex") == 0x20417F00);
  }

  SECTION("Names match without case") {
    REQUIRE(FindSystemManifestFile(manifest, "title.zune.xex") == 0x20417F00);
  }

  SECTION("Only whole names match") {
    REQUIRE_FALSE(FindSystemManifestFile(manifest, "dash"));
    REQUIRE_FALSE(FindSystemManifestFile(manifest, "Zune.xex"));
    REQUIRE_FALSE(FindSystemManifestFile(manifest, "PlayReady.xex"));
  }

  SECTION("Other files aren't manifests") {
    auto other = manifest;
    other[0] = 'Y';
    REQUIRE_FALSE(GetSystemManifestVersion(other));
    REQUIRE_FALSE(FindSystemManifestFile(other, "dash.xex"));
    REQUIRE_FALSE(GetSystemManifestVersion(
        std::span<const uint8_t>(manifest.data(), 0x14C)));
  }

  SECTION("A name with no room for a version after it isn't listed") {
    auto cut = manifest;
    AppendName(cut, "last.xex");
    REQUIRE_FALSE(FindSystemManifestFile(cut, "last.xex"));
  }

  SECTION("A version names its folder") {
    REQUIRE(SystemExtFolderName(0x20417F00) == "20417f00");
  }
}

}  // namespace
