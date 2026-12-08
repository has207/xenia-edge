/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/patcher/patch_db.h"
#include "xenia/patcher/patch_file_editor.h"

#include "third_party/catch/include/catch.hpp"

namespace {

using xe::patcher::EnumeratePatchesForTitle;
using xe::patcher::MergePatchFiles;
using xe::patcher::PatchDB;
using xe::patcher::PatchFileEditor;
using xe::patcher::PatchFileEntry;

constexpr std::string_view kHeader =
    "title_name = \"Test Title\"\n"
    "title_id = \"12345678\"\n"
    "hash = \"0123456789ABCDEF\"\n";

std::string Patch(std::string_view name, bool enabled, uint32_t value) {
  return fmt::format(
      "\n[[patch]]\n"
      "    name = \"{}\"\n"
      "    is_enabled = {}\n"
      "\n"
      "    [[patch.be32]]\n"
      "        address = 0x82000000\n"
      "        value = 0x{:08X}\n",
      name, enabled, value);
}

std::string PatchWithoutEnabled(std::string_view name, uint32_t value) {
  return fmt::format(
      "\n[[patch]]\n"
      "    name = \"{}\"\n"
      "\n"
      "    [[patch.be32]]\n"
      "        address = 0x82000000\n"
      "        value = 0x{:08X}\n",
      name, value);
}

std::string Crlf(std::string_view text) {
  std::string out;
  for (const char c : text) {
    if (c == '\n') {
      out += '\r';
    }
    out += c;
  }
  return out;
}

PatchFileEntry Parse(std::string_view text) {
  return PatchDB(std::filesystem::path())
      .ReadPatchFromString("12345678 - Test Title.patch.toml", text);
}

// Each patch's name and whether it's enabled, in file order.
std::vector<std::pair<std::string, bool>> Patches(std::string_view text) {
  std::vector<std::pair<std::string, bool>> patches;
  for (const auto& patch : Parse(text).patch_info) {
    patches.emplace_back(patch.patch_name, patch.is_enabled);
  }
  return patches;
}

// The value the named patch writes, as the guest reads it.
uint32_t Value(std::string_view text, std::string_view name) {
  for (const auto& patch : Parse(text).patch_info) {
    if (patch.patch_name == name && patch.patch_data.size() == 1 &&
        patch.patch_data[0].data.patch_data.size() == 4) {
      const auto& bytes = patch.patch_data[0].data.patch_data;
      return uint32_t(bytes[0]) << 24 | uint32_t(bytes[1]) << 16 |
             uint32_t(bytes[2]) << 8 | uint32_t(bytes[3]);
    }
  }
  return 0;
}

// The merge of two files that are expected to merge.
std::string Merge(std::string_view base, std::string_view extra,
                  bool keep_extra_enabled) {
  auto merged = MergePatchFiles(base, extra, keep_extra_enabled);
  REQUIRE(merged);
  return *merged;
}

// A path in the temp directory no other test uses.
std::filesystem::path TempPath(std::string_view name) {
  return std::filesystem::temp_directory_path() /
         fmt::format(
             "xenia-{}-{}", name,
             std::chrono::steady_clock::now().time_since_epoch().count());
}

// The file the editor saves after it sets whether patch |index| of |text| is
// enabled.
std::string Edited(std::string_view text, size_t index, bool enabled) {
  const auto path = TempPath("patch-editor.patch.toml");
  PatchFileEditor editor(text, path);
  REQUIRE(editor.SetEnabled(index, enabled));
  std::ifstream file(path, std::ios::binary);
  std::string saved{std::istreambuf_iterator<char>(file), {}};
  file.close();
  std::filesystem::remove(path);
  return saved;
}

using Enabled = std::vector<std::pair<std::string, bool>>;

TEST_CASE("Patch file merging", "[patcher]") {
  const std::string bundled =
      std::string(kHeader) + Patch("A", true, 1) + Patch("B", true, 2);

  SECTION("A saved patch keeps its enabled state") {
    const std::string saved = std::string(kHeader) + Patch("A", false, 1);
    const auto merged = Merge(bundled, saved, true);
    REQUIRE(Patches(merged) == Enabled{{"A", false}, {"B", true}});
  }

  SECTION("A saved patch takes the bundled data") {
    const std::string saved = std::string(kHeader) + Patch("A", false, 9);
    const auto merged = Merge(bundled, saved, true);
    REQUIRE(Patches(merged) == Enabled{{"A", false}, {"B", true}});
    REQUIRE(Value(merged, "A") == 1);
  }

  SECTION("Patches only the saved copy has are kept after the bundled ones") {
    const std::string saved =
        std::string(kHeader) + Patch("C", false, 3) + Patch("A", true, 1);
    const auto merged = Merge(bundled, saved, true);
    REQUIRE(Patches(merged) == Enabled{{"A", true}, {"B", true}, {"C", false}});
    REQUIRE(Value(merged, "C") == 3);
  }

  SECTION("Without keep_extra_enabled the base's state stays") {
    const std::string other = std::string(kHeader) + Patch("A", false, 1);
    const auto merged = Merge(bundled, other, false);
    REQUIRE(Patches(merged) == Enabled{{"A", true}, {"B", true}});
  }

  SECTION("A patch with no is_enabled gets one") {
    const std::string base = std::string(kHeader) + PatchWithoutEnabled("A", 1);
    const std::string saved = std::string(kHeader) + Patch("A", true, 1);
    const auto merged = Merge(base, saved, true);
    REQUIRE(Patches(merged) == Enabled{{"A", true}});
  }

  SECTION("Patches of the same name pair up in order") {
    const std::string base =
        std::string(kHeader) + Patch("A", true, 1) + Patch("A", true, 2);
    const std::string saved =
        std::string(kHeader) + Patch("A", true, 1) + Patch("A", false, 2);
    const auto merged = Merge(base, saved, true);
    REQUIRE(Patches(merged) == Enabled{{"A", true}, {"A", false}});
  }

  SECTION("CRLF files merge") {
    const std::string saved = std::string(kHeader) + Patch("B", false, 2);
    const auto merged = Merge(Crlf(bundled), Crlf(saved), true);
    REQUIRE(Patches(merged) == Enabled{{"A", true}, {"B", false}});
    REQUIRE(merged.find("is_enabled = false\r\n") != std::string::npos);
  }

  SECTION("A patch header with a comment starts a patch") {
    std::string commented = bundled;
    commented.replace(commented.rfind("[[patch]]"), 9, "[[patch]] # note");
    const std::string saved = std::string(kHeader) + Patch("B", false, 2);
    const auto merged = Merge(Crlf(commented), saved, true);
    REQUIRE(Patches(merged) == Enabled{{"A", true}, {"B", false}});
  }

  SECTION("Merging a merged file again changes nothing") {
    const std::string saved =
        std::string(kHeader) + Patch("A", false, 1) + Patch("C", true, 3);
    const auto merged = Merge(bundled, saved, true);
    REQUIRE(Merge(bundled, merged, true) == merged);
  }

  SECTION("A saved copy that doesn't parse doesn't merge") {
    REQUIRE_FALSE(MergePatchFiles(bundled, "[[patch", true));
  }
}

TEST_CASE("Patch file editing", "[patcher]") {
  const std::string text =
      std::string(kHeader) + Patch("A", false, 1) + Patch("B", false, 2);
  const std::string b_enabled =
      std::string(kHeader) + Patch("A", false, 1) + Patch("B", true, 2);

  SECTION("Only the enabled state changes") {
    REQUIRE(Edited(text, 1, true) == b_enabled);
  }

  SECTION("A file with CRLF line endings keeps them") {
    const std::string edited = Edited(Crlf(text), 1, true);
    REQUIRE(Patches(edited) == Enabled{{"A", false}, {"B", true}});
    REQUIRE(edited == Crlf(b_enabled));
  }
}

TEST_CASE("Patch file reading", "[patcher]") {
  SECTION("A CRLF file without its last newline still loads") {
    const std::string text = Crlf(std::string(kHeader) + Patch("A", true, 1));
    const auto dir = TempPath("patches");
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "12345678 - Test Title.patch.toml", std::ios::binary)
        << text.substr(0, text.size() - 1);
    const auto files = EnumeratePatchesForTitle(dir, 0x12345678);
    std::filesystem::remove_all(dir);
    REQUIRE(files.size() == 1);
    REQUIRE(files[0].entry.patch_info.size() == 1);
    REQUIRE(files[0].toml_content == text);
  }
}

}  // namespace
