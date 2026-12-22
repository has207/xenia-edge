/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "xenia/base/filesystem.h"
#include "xenia/kernel/xam/live_storage.h"
#include "xenia/kernel/xam/live_storage_downloads.h"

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

uint32_t ReadBig(const Bytes& bytes, size_t offset) {
  uint32_t value = 0;
  for (size_t i = 0; i < 4; ++i) {
    value = value << 8 | bytes.at(offset + i);
  }
  return value;
}

// The terminated UTF-16 string at |offset|.
std::u16string ReadString(const Bytes& bytes, size_t offset) {
  std::u16string text;
  for (;; offset += 2) {
    const auto unit = char16_t(bytes.at(offset) << 8 | bytes.at(offset + 1));
    if (!unit) {
      return text;
    }
    text.push_back(unit);
  }
}

constexpr uint64_t kSecond = 10000000;
// A FILETIME in 2012.
constexpr uint64_t kTime = 129817188247170000;

xam::TitleFile File(std::string name, uint64_t modified, uint32_t size = 4) {
  return {.name = std::move(name),
          .size = size,
          .created = modified - kSecond,
          .modified = modified};
}

std::vector<std::string> Names(const std::vector<xam::TitleFile>& files) {
  std::vector<std::string> names;
  for (const auto& file : files) {
    names.push_back(file.name);
  }
  return names;
}

// An index of one title with "Data (1).bin", which holds "data".
constexpr std::string_view kIndex =
    R"({"url":"https://example.com/files/","titles":{"1234ABCD":{)"
    R"("version":1027,"files":[{)"
    R"("name":"Data (1).bin","size":4,"created":129817188237170000,)"
    R"("modified":129817188247170000,)"
    R"("sha1":"A17C9AAA61E80A1BF71D0D850AF4E5BAA9800BBD"}]}}})";

const Bytes kData = {'d', 'a', 't', 'a'};

// A folder of its own that goes away with the test.
class TestFolder {
 public:
  TestFolder() {
    static std::atomic<uint32_t> count = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("xenia_live_storage_" +
             std::to_string(
                 std::chrono::steady_clock::now().time_since_epoch().count()) +
             "_" + std::to_string(count++));
    std::filesystem::create_directories(path_);
  }
  ~TestFolder() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  std::filesystem::path operator/(const char* name) const {
    return path_ / name;
  }

 private:
  std::filesystem::path path_;
};

void SetModified(const std::filesystem::path& path, uint64_t modified) {
  auto file = xe::filesystem::FileHandle::OpenExisting(
      path, xe::filesystem::FileAccess::kFileWriteAttributes);
  REQUIRE(file);
  REQUIRE(file->SetTimes(0, 0, modified));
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

TEST_CASE("Live storage reads the paths titles list shared files by",
          "[live_storage]") {
  const auto title = xam::ParseTitlePath("//title.1234abcd/t:1234abcd/*.bin");
  REQUIRE(title);
  CHECK(title->title_id == kTitle);
  CHECK(title->name == "*.bin");
  for (const char* path : {
           "//title.1234abcd/t:1234abce/*",
           "//title.1234abcd/t:1234abcd",
           "//title.1234abcd/t:1234",
           "//title.1234abcd",
           "//title.1234",
           "//tuser.1234abcd/u:0009000000000001/1234abcd/*",
           "",
       }) {
    INFO(path);
    CHECK_FALSE(xam::ParseTitlePath(path));
  }
}

TEST_CASE("Live storage knows which names titles can ask for",
          "[live_storage]") {
  for (const auto* name : {"Data (1).bin", "data", "\xC3\xA9.bin"}) {
    INFO(name);
    CHECK(xam::IsTitleFileName(name));
  }
  for (const auto* name : {"", "a:b", "a/b", "a ", "con.txt", "a\xFF.bin"}) {
    INFO(name);
    CHECK_FALSE(xam::IsTitleFileName(name));
  }
}

TEST_CASE("Live storage reads requests to list files", "[live_storage]") {
  const std::u16string path = u"//title.1234abcd/t:1234abcd/*";
  Bytes request = Request(path, false);
  AppendBig(request, 5);
  AppendBig(request, 64);
  auto parsed = xam::ParseListRequest(request);
  REQUIRE(parsed);
  CHECK(parsed->user_index == 1);
  CHECK(parsed->path == path);
  CHECK(parsed->start == 5);
  CHECK(parsed->limit == 64);
  request.pop_back();
  CHECK_FALSE(xam::ParseListRequest(request));
}

TEST_CASE("Live storage lists the newer of Live's and the local file",
          "[live_storage]") {
  const std::vector<xam::TitleFile> live = {
      File("Old.bin", kTime), File("Same.bin", kTime + kSecond),
      File("Only Live.bin", kTime + 3 * kSecond)};
  const std::vector<xam::TitleFile> local = {
      File("old.bin", kTime + 4 * kSecond, 8),
      // Hosts may round to the second.
      File("same.bin", kTime / kSecond * kSecond + kSecond, 8),
      File("only local.bin", kTime + 2 * kSecond)};
  const auto files = xam::MergeTitleFiles(live, local);
  CHECK(Names(files) == std::vector<std::string>{"old.bin", "Only Live.bin",
                                                 "only local.bin", "Same.bin"});
  CHECK(files[0].size == 8);
  CHECK(files[3].size == 4);
}

TEST_CASE("Live storage knows the files Live had", "[live_storage]") {
  const auto index = xam::LiveFiles::Parse(kIndex);
  REQUIRE(index);
  CHECK(index->List(kTitle).size() == 1);
  CHECK(index->List(kTitle + 1).empty());
  CHECK(index->Version(kTitle) == 1027);
  CHECK(index->Version(kTitle + 1) == 0);
  CHECK(index->NeedsUpdate(kTitle, 0));
  CHECK(index->NeedsUpdate(kTitle, 0x307));
  CHECK_FALSE(index->NeedsUpdate(kTitle, 0x401));
  CHECK_FALSE(index->NeedsUpdate(kTitle, 0x501));
  CHECK_FALSE(index->NeedsUpdate(kTitle + 1, 0));
  const auto* file = index->Find(kTitle, "data (1).BIN");
  REQUIRE(file);
  CHECK(file->name == "Data (1).bin");
  CHECK(file->size == 4);
  CHECK(file->created == kTime - kSecond);
  CHECK(file->modified == kTime);
  CHECK(file->sha1[0] == 0xA1);
  CHECK(file->sha1[19] == 0xBD);
  CHECK(index->Url(kTitle, *file) ==
        "https://example.com/files/1234ABCD/Data%20%281%29.bin");
  CHECK_FALSE(index->Find(kTitle, "Other.bin"));
  CHECK_FALSE(index->Find(kTitle + 1, "Data (1).bin"));
  for (const char* json : {
           "",
           "[]",
           R"({"titles":{}})",
           R"({"url":"https://example.com/"})",
           R"({"url":"https://example.com/","titles":{"1234":)"
           R"({"version":1,"files":[]}}})",
           R"({"url":"https://example.com/","titles":{"1234ABCD":[]}})",
           R"({"url":"https://example.com/","titles":{"1234ABCD":)"
           R"({"files":[]}}})",
           R"({"url":"https://example.com/","titles":{"1234ABCD":)"
           R"({"version":1}}})",
           R"({"url":"https://example.com/","titles":{"1234ABCD":)"
           R"({"version":1,"files":[{}]}}})",
       }) {
    INFO(json);
    CHECK_FALSE(xam::LiveFiles::Parse(json));
  }
}

TEST_CASE("Live storage fills a title's buffer with the files listed",
          "[live_storage]") {
  constexpr uint32_t kAddress = 0x40001000;
  const std::vector<xam::TitleFile> files = {File("a.bin", kTime, 1),
                                             File("b.bin", kTime, 2),
                                             File("c.bin", kTime, 3)};
  const std::u16string path = u"//title.1234abcd/t:1234abcd/b.bin";
  const size_t file_size = 0x41 + (path.size() + 1) * 2;
  // Room for two files.
  Bytes results(0xC + file_size * 2 + 1, 0xCC);
  REQUIRE(xam::WriteTitleFiles(results, kAddress, kTitle, files, 1, 64));
  CHECK(ReadBig(results, 0) == 3);
  CHECK(ReadBig(results, 4) == 2);
  CHECK(ReadBig(results, 8) == kAddress + 0xC);
  CHECK(ReadBig(results, 0xC) == kTitle);
  CHECK(ReadBig(results, 0xC + 0x19) == 1);
  CHECK(ReadBig(results, 0xC + 0x1D) == 2);
  CHECK(ReadBig(results, 0xC + 0x21) == 2);
  CHECK(ReadBig(results, 0xC + 0x2D) == uint32_t(kTime >> 32));
  CHECK(ReadBig(results, 0xC + 0x31) == uint32_t(kTime));
  // No attributes, then the size of the path.
  CHECK(ReadBig(results, 0xC + 0x35) == (path.size() + 1) * 2);
  CHECK(ReadString(results, ReadBig(results, 0xC + 0x39) - kAddress) == path);
  CHECK(ReadBig(results, 0xC + 0x41 + 0x1D) == 3);
  CHECK(results.back() == 0xCC);

  // One that fits only some says so and one past the end lists nothing.
  results.assign(0xC + file_size, 0xCC);
  REQUIRE(xam::WriteTitleFiles(results, kAddress, kTitle, files, 0, 64));
  CHECK(ReadBig(results, 4) == 1);
  REQUIRE(xam::WriteTitleFiles(results, kAddress, kTitle, files, 3, 64));
  CHECK(ReadBig(results, 0) == 3);
  CHECK(ReadBig(results, 4) == 0);
  REQUIRE(xam::WriteTitleFiles(results, kAddress, kTitle, {}, 0, 64));
  CHECK(ReadBig(results, 0) == 0);

  results.pop_back();
  CHECK_FALSE(xam::WriteTitleFiles(results, kAddress, kTitle, files, 0, 64));
  results.resize(0xC);
  CHECK(xam::WriteTitleFiles(results, kAddress, kTitle, {}, 0, 64));
  results.resize(0xB);
  CHECK_FALSE(xam::WriteTitleFiles(results, kAddress, kTitle, {}, 0, 64));
}

TEST_CASE("Live storage downloads what's missing or older than Live's",
          "[live_storage]") {
  const auto index = xam::LiveFiles::Parse(kIndex);
  REQUIRE(index);
  const xam::TitleFile& live = index->List(kTitle)[0];
  TestFolder folder;
  const auto path = folder / "Data.bin";
  CHECK(xam::NeedsDownload(live, path));
  CHECK_FALSE(xam::HasLiveContents(live, path));
  // Newer.
  REQUIRE(xam::SaveStoredFile(path, Bytes{'n', 'e', 'w', '!'}));
  CHECK_FALSE(xam::NeedsDownload(live, path));
  CHECK_FALSE(xam::HasLiveContents(live, path));
  // As old with other contents.
  SetModified(path, kTime);
  CHECK(xam::NeedsDownload(live, path));
  SetModified(path, kTime - 10 * kSecond);
  CHECK(xam::NeedsDownload(live, path));
  // Older with the same contents.
  REQUIRE(xam::SaveStoredFile(path, kData));
  SetModified(path, kTime - 10 * kSecond);
  CHECK_FALSE(xam::NeedsDownload(live, path));
  CHECK(xam::HasLiveContents(live, path));
}

TEST_CASE("Live storage keeps a downloaded file with Live's times",
          "[live_storage]") {
  const auto index = xam::LiveFiles::Parse(kIndex);
  REQUIRE(index);
  const xam::TitleFile& live = index->List(kTitle)[0];
  TestFolder folder;
  const auto path = folder / "title" / "Data.bin";
  const auto downloads = std::make_shared<xam::StorageDownloads>();
  std::atomic<uint32_t> requests = 0;
  // Returns whether the download started, once it's done.
  auto download = [&](const Bytes& answer, bool works = true) {
    std::promise<void> done;
    const bool started = downloads->Start(
        [&, answer, works](const std::string& url, Bytes& out) {
          ++requests;
          out = answer;
          return works && url == "https://example.com/Data.bin";
        },
        "https://example.com/Data.bin", live, path,
        [&done] { done.set_value(); });
    if (started) {
      done.get_future().wait();
    }
    return started;
  };
  SECTION("which isn't downloaded again") {
    REQUIRE(download(kData));
    CHECK(xe::filesystem::ReadAllBytes(path) == kData);
    const auto info = xe::filesystem::GetInfo(path);
    REQUIRE(info);
    CHECK(info->write_timestamp / kSecond == kTime / kSecond);
    REQUIRE(download(kData));
    CHECK(requests == 1);
  }
  SECTION("unless it's another file, which isn't asked for again at once") {
    REQUIRE(download({'d', 'a', 't', 'b'}));
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK_FALSE(download(kData));
    CHECK(requests == 1);
  }
  SECTION("unless it can't be had, which leaves the local file") {
    REQUIRE(xam::SaveStoredFile(path, Bytes{'o', 'l', 'd'}));
    SetModified(path, kTime - 10 * kSecond);
    REQUIRE(download(kData, false));
    CHECK(xe::filesystem::ReadAllBytes(path) == Bytes{'o', 'l', 'd'});
  }
}

TEST_CASE("Live storage tries a URL once for all who wait on it",
          "[live_storage]") {
  const auto index = xam::LiveFiles::Parse(kIndex);
  REQUIRE(index);
  const xam::TitleFile& live = index->List(kTitle)[0];
  TestFolder folder;
  std::promise<void> entered, release;
  auto released = release.get_future().share();
  std::atomic<uint32_t> requests = 0;
  const auto downloads = std::make_shared<xam::StorageDownloads>();
  std::promise<void> first, second;
  REQUIRE(downloads->Start(
      [&](const std::string&, Bytes&) {
        ++requests;
        entered.set_value();
        released.wait();
        return false;
      },
      "https://example.com/1", live, folder / "1.bin",
      [&first] { first.set_value(); }));
  entered.get_future().wait();
  REQUIRE(downloads->Start(
      [&](const std::string&, Bytes&) {
        ++requests;
        return false;
      },
      "https://example.com/1", live, folder / "1.bin",
      [&second] { second.set_value(); }));
  release.set_value();
  first.get_future().wait();
  second.get_future().wait();
  CHECK(requests == 1);
}

TEST_CASE("Live storage drops its downloads when the title closes",
          "[live_storage]") {
  const auto index = xam::LiveFiles::Parse(kIndex);
  REQUIRE(index);
  const xam::TitleFile& live = index->List(kTitle)[0];
  TestFolder folder;
  std::promise<void> entered, release;
  auto released = release.get_future().share();
  std::atomic<uint32_t> requests = 0, completions = 0;
  // Goes away with the last thing that holds a |done|.
  auto held = std::make_shared<int>();
  const std::weak_ptr<int> holds = held;
  auto downloads = std::make_shared<xam::StorageDownloads>();
  auto done = [&completions, held] { ++completions; };
  held.reset();
  REQUIRE(downloads->Start(
      [&](const std::string&, Bytes& out) {
        ++requests;
        entered.set_value();
        released.wait();
        out = kData;
        return true;
      },
      "https://example.com/1", live, folder / "1.bin", done));
  entered.get_future().wait();
  REQUIRE(downloads->Start(
      [&](const std::string&, Bytes&) {
        ++requests;
        return false;
      },
      "https://example.com/2", live, folder / "2.bin", std::move(done)));
  downloads->Stop();
  CHECK(holds.expired());
  release.set_value();
  // The threads hold the downloads until they're through.
  const std::weak_ptr<xam::StorageDownloads> running = downloads;
  downloads.reset();
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!running.expired() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(running.expired());
  CHECK(completions == 0);
  CHECK(requests == 1);
  CHECK(xe::filesystem::ReadAllBytes(folder / "1.bin") == kData);
}

}  // namespace
