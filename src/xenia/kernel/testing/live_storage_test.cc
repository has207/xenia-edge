/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "xenia/kernel/xam/live_storage.h"

#include "third_party/catch/include/catch.hpp"

namespace {

namespace xam = xe::kernel::xam;
using Bytes = std::vector<uint8_t>;

constexpr uint32_t kTitle = 0x1234ABCD;
constexpr uint64_t kXuid = 0x0009000000000001;

void AppendBig(Bytes& out, uint32_t value) {
  for (int shift = 24; shift >= 0; shift -= 8) {
    out.push_back(uint8_t(value >> shift));
  }
}

// A storage request for |path|, followed by a buffer when |buffer| is set. A
// nonzero |length| replaces the path's length.
Bytes Request(const std::u16string& path, bool buffer = true,
              uint32_t length = 0) {
  Bytes request;
  AppendBig(request, 1);
  AppendBig(request, length ? length : uint32_t(path.size()));
  for (char16_t unit : path) {
    request.push_back(uint8_t(unit >> 8));
    request.push_back(uint8_t(unit));
  }
  if (buffer) {
    AppendBig(request, 0x400);
    AppendBig(request, 0x40001000);
  }
  return request;
}

// |request| with a buffer of |size| bytes at |address|.
Bytes WithBuffer(Bytes request, uint32_t size, uint32_t address) {
  request.resize(request.size() - 8);
  AppendBig(request, size);
  AppendBig(request, address);
  return request;
}

TEST_CASE("Live storage names files by where Live keeps them",
          "[live_storage]") {
  CHECK(xam::BuildServerPath(3, kTitle, kXuid, 0, "Profile.bin") ==
        "//tuser.1234abcd/u:0009000000000001/1234abcd/Profile.bin");
  CHECK(xam::BuildServerPath(2, kTitle, kXuid, 0, "Settings.bnd") ==
        "//title.1234abcd/t:1234abcd/Settings.bnd");
  CHECK(xam::BuildServerPath(1, kTitle, kXuid, 7, "") ==
        "//xestats/u:0009000000000001/1234abcd/00000007");
  // Files need a name.
  CHECK_FALSE(xam::BuildServerPath(3, kTitle, kXuid, 0, ""));
  CHECK_FALSE(xam::BuildServerPath(2, kTitle, kXuid, 0, ""));
  CHECK_FALSE(xam::BuildServerPath(4, kTitle, kXuid, 0, "Profile.bin"));
}

TEST_CASE("Live storage keeps files in folders of their user and title",
          "[live_storage]") {
  auto user = xam::FindStoredFile(
      "//tuser.1234abcd/u:0009000000000001/1234abcd/Profile.bin");
  REQUIRE(user);
  CHECK(user->path == std::filesystem::path("user") / "0009000000000001" /
                          "title" / "1234ABCD" / "Profile.bin");
  CHECK(user->owner == kXuid);
  auto title = xam::FindStoredFile("//title.1234abcd/t:1234abcd/Settings.bnd");
  REQUIRE(title);
  CHECK(title->path ==
        std::filesystem::path("title") / "1234ABCD" / "Settings.bnd");
  CHECK(title->owner == 0);
  auto clip =
      xam::FindStoredFile("//xestats/u:0009000000000001/1234abcd/00000007");
  REQUIRE(clip);
  CHECK(clip->path == std::filesystem::path("clips") / "title" / "1234ABCD" /
                          "0009000000000001" / "00000007");
  CHECK(clip->owner == kXuid);
  // Names that only start with a device name are fine.
  auto named = xam::FindStoredFile(
      "//tuser.1234abcd/u:0009000000000001/1234abcd/Console.bin");
  REQUIRE(named);
  CHECK(named->path.filename() == "Console.bin");
}

TEST_CASE("Live storage keeps no files outside their folders",
          "[live_storage]") {
  for (const char* path : {
           "//tuser.1234abcd/u:0009000000000001/1234abcd/..",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/.",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/a/b.bin",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/a\\b.bin",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/c:b.bin",
           "//tuser.1234abcd/u:../1234abcd/Profile.bin",
           "//tuser.1234abcd/u:000900000000001/1234abcd/Profile.bin",
           "//tuser.1234abcz/u:0009000000000001/1234abcd/Profile.bin",
           "//title.1234abcd/t:1234abcd/../Settings.bnd",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/NUL",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/con.txt",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/Aux.tar.gz",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/prn",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/Com1.bin",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/LPT9",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/Profile.bin.",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/Profile.bin ",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/a\x7F.bin",
           "//tuser.1234abcd/u:0009000000000001/1234abce/Profile.bin",
           "//title.1234abcd/t:1234abce/Settings.bnd",
           "//xestats/u:0009000000000001/1234abcd/..",
           "/tuser.1234abcd/u:0009000000000001/1234abcd/Profile.bin",
           "//other/Profile.bin",
           "",
       }) {
    INFO(path);
    CHECK_FALSE(xam::FindStoredFile(path));
  }
}

TEST_CASE("Live storage reads the requests titles send", "[live_storage]") {
  const std::u16string path = u"//title.1234abcd/t:1234abcd/Settings.bnd";
  auto request = xam::ParseStorageRequest(Request(path), true);
  REQUIRE(request);
  CHECK(request->user_index == 1);
  CHECK(request->path == path);
  CHECK(request->buffer_size == 0x400);
  CHECK(request->buffer_address == 0x40001000);
  // Deletes have no buffer.
  request = xam::ParseStorageRequest(Request(path, false), false);
  REQUIRE(request);
  CHECK(request->path == path);
  CHECK(request->buffer_size == 0);
  // The length may count the terminator.
  request = xam::ParseStorageRequest(Request(path + u'\0'), true);
  REQUIRE(request);
  CHECK(request->path == path);
  // The path ends at a terminator.
  request = xam::ParseStorageRequest(Request(path + u'\0' + u"tail"), true);
  REQUIRE(request);
  CHECK(request->path == path);
  // A buffer may end at the top of memory.
  CHECK(xam::ParseStorageRequest(WithBuffer(Request(path), 0x1000, 0xFFFFF000),
                                 true));
}

TEST_CASE("Live storage turns down requests cut short", "[live_storage]") {
  const std::u16string path = u"//title.1234abcd/t:1234abcd/Settings.bnd";
  Bytes request = Request(path);
  request.pop_back();
  CHECK_FALSE(xam::ParseStorageRequest(request, true));
  CHECK_FALSE(xam::ParseStorageRequest(Request(path, false), true));
  CHECK_FALSE(xam::ParseStorageRequest(Request(path, true, 0x1000), true));
  CHECK_FALSE(xam::ParseStorageRequest(Bytes(7), false));
}

TEST_CASE("Live storage turns down buffers past the top of memory",
          "[live_storage]") {
  const Bytes request = Request(u"//title.1234abcd/t:1234abcd/Settings.bnd");
  CHECK_FALSE(
      xam::ParseStorageRequest(WithBuffer(request, 0x1001, 0xFFFFF000), true));
  CHECK_FALSE(xam::ParseStorageRequest(
      WithBuffer(request, 0xFFFFFFFF, 0x40001000), true));
}

}  // namespace
