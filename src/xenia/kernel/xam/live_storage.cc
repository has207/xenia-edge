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
#include <cstring>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/rapidjson/include/rapidjson/document.h"
#include "third_party/utfcpp/source/utf8.h"
#include "xenia/base/memory.h"
#include "xenia/base/string.h"
#include "xenia/base/utf8.h"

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
      !::utf8::is_valid(name) || DeviceName(name) ||
      std::ranges::any_of(name, [](char c) {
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

// Reads the user index and path requests start with. Returns where the path
// ends or nullopt if fewer than |tail| bytes follow.
std::optional<size_t> ReadPath(std::span<const uint8_t> request, size_t tail,
                               uint32_t& user_index, std::u16string& path) {
  if (request.size() < 8) {
    return std::nullopt;
  }
  user_index = xe::load_and_swap<uint32_t>(request.data());
  const size_t length = xe::load_and_swap<uint32_t>(request.data() + 4);
  const size_t path_end = 8 + length * 2;
  if (request.size() < path_end + tail) {
    return std::nullopt;
  }
  for (size_t offset = 8; offset < path_end; offset += 2) {
    const auto unit =
        char16_t(xe::load_and_swap<uint16_t>(request.data() + offset));
    if (!unit) {
      break;
    }
    path.push_back(unit);
  }
  return path_end;
}

std::optional<TitleFile> ParseTitleFile(const rapidjson::Value& value) {
  if (!value.IsObject()) {
    return std::nullopt;
  }
  auto member = [&value](const char* name) -> const rapidjson::Value* {
    const auto it = value.FindMember(name);
    return it != value.MemberEnd() ? &it->value : nullptr;
  };
  const auto* name = member("name");
  const auto* size = member("size");
  const auto* created = member("created");
  const auto* modified = member("modified");
  const auto* sha1 = member("sha1");
  if (!name || !name->IsString() || !size || !size->IsUint() || !created ||
      !created->IsUint64() || !modified || !modified->IsUint64() || !sha1 ||
      !sha1->IsString()) {
    return std::nullopt;
  }
  TitleFile file;
  file.name.assign(name->GetString(), name->GetStringLength());
  file.size = size->GetUint();
  file.created = created->GetUint64();
  file.modified = modified->GetUint64();
  const std::string_view digits(sha1->GetString(), sha1->GetStringLength());
  if (digits.size() != file.sha1.size() * 2) {
    return std::nullopt;
  }
  for (size_t i = 0; i < file.sha1.size(); ++i) {
    const auto byte = Hex(digits.substr(i * 2, 2), 2);
    if (!byte) {
      return std::nullopt;
    }
    file.sha1[i] = uint8_t(*byte);
  }
  return file;
}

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
  if (const auto title = ParseTitlePath(server_path)) {
    const auto name = FileName(title->name);
    if (!name) {
      return std::nullopt;
    }
    return StoredFile{TitleFolder(title->title_id) / *name, 0};
  }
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

std::optional<TitlePath> ParseTitlePath(std::string_view server_path) {
  constexpr std::string_view kTitle = "//title.", kFacility = "/t:";
  constexpr size_t kIdDigits = 8;
  const auto rest = After(server_path, kTitle);
  if (!rest) {
    return std::nullopt;
  }
  const auto title_id = Hex(rest->substr(0, kIdDigits), kIdDigits);
  const auto facility =
      After(rest->substr(std::min(kIdDigits, rest->size())), kFacility);
  if (!title_id || !facility ||
      Hex(facility->substr(0, kIdDigits), kIdDigits) != title_id) {
    return std::nullopt;
  }
  const auto name = After(facility->substr(kIdDigits), "/");
  if (!name) {
    return std::nullopt;
  }
  return TitlePath{uint32_t(*title_id), *name};
}

bool IsTitleFileName(std::string_view name) {
  return FileName(name).has_value();
}

std::filesystem::path TitleFolder(uint32_t title_id) {
  return std::filesystem::path("title") / Title(title_id);
}

std::optional<StorageRequest> ParseStorageRequest(
    std::span<const uint8_t> request, bool has_buffer) {
  StorageRequest parsed;
  const auto path_end =
      ReadPath(request, has_buffer ? 8 : 0, parsed.user_index, parsed.path);
  if (!path_end) {
    return std::nullopt;
  }
  if (has_buffer) {
    const uint8_t* buffer = request.data() + *path_end;
    parsed.buffer_size = xe::load_and_swap<uint32_t>(buffer);
    parsed.buffer_address = xe::load_and_swap<uint32_t>(buffer + 4);
    if (uint64_t(parsed.buffer_address) + parsed.buffer_size > uint64_t(1)
                                                                   << 32) {
      return std::nullopt;
    }
  }
  return parsed;
}

std::optional<ListRequest> ParseListRequest(std::span<const uint8_t> request) {
  ListRequest parsed;
  const auto path_end = ReadPath(request, 8, parsed.user_index, parsed.path);
  if (!path_end) {
    return std::nullopt;
  }
  const uint8_t* range = request.data() + *path_end;
  parsed.start = xe::load_and_swap<uint32_t>(range);
  parsed.limit = xe::load_and_swap<uint32_t>(range + 4);
  return parsed;
}

bool NewerThanLive(const TitleFile& local, const TitleFile& live) {
  constexpr uint64_t kSecond = 10000000;
  return local.modified / kSecond > live.modified / kSecond;
}

std::vector<TitleFile> MergeTitleFiles(std::span<const TitleFile> live,
                                       std::span<const TitleFile> local) {
  std::vector<TitleFile> files(live.begin(), live.end());
  for (const TitleFile& file : local) {
    const auto same =
        std::ranges::find_if(files, [&file](const TitleFile& other) {
          return xe::utf8::equal_case(file.name, other.name);
        });
    if (same == files.end()) {
      files.push_back(file);
    } else if (NewerThanLive(file, *same)) {
      *same = file;
    }
  }
  std::ranges::stable_sort(files, std::ranges::greater{}, &TitleFile::modified);
  return files;
}

std::optional<LiveFiles> LiveFiles::Parse(std::string_view json) {
  rapidjson::Document document;
  document.Parse(json.data(), json.size());
  if (document.HasParseError() || !document.IsObject()) {
    return std::nullopt;
  }
  const auto url = document.FindMember("url");
  const auto titles = document.FindMember("titles");
  const auto end = document.MemberEnd();
  if (url == end || !url->value.IsString() || titles == end ||
      !titles->value.IsObject()) {
    return std::nullopt;
  }
  LiveFiles parsed;
  parsed.url_ = url->value.GetString();
  for (const auto& title : titles->value.GetObject()) {
    const auto title_id = Hex(title.name.GetString(), 8);
    if (!title_id || !title.value.IsObject()) {
      return std::nullopt;
    }
    const auto version = title.value.FindMember("version");
    const auto files = title.value.FindMember("files");
    const auto title_end = title.value.MemberEnd();
    if (version == title_end || !version->value.IsUint() ||
        files == title_end || !files->value.IsArray()) {
      return std::nullopt;
    }
    auto& parsed_title = parsed.titles_[uint32_t(*title_id)];
    parsed_title.version = version->value.GetUint();
    for (const auto& value : files->value.GetArray()) {
      auto file = ParseTitleFile(value);
      if (!file) {
        return std::nullopt;
      }
      parsed_title.files.push_back(std::move(*file));
    }
  }
  return parsed;
}

std::span<const TitleFile> LiveFiles::List(uint32_t title_id) const {
  const auto it = titles_.find(title_id);
  return it != titles_.end() ? std::span<const TitleFile>(it->second.files)
                             : std::span<const TitleFile>();
}

uint32_t LiveFiles::Version(uint32_t title_id) const {
  const auto it = titles_.find(title_id);
  return it != titles_.end() ? it->second.version : 0;
}

bool LiveFiles::NeedsUpdate(uint32_t title_id, uint32_t version) const {
  return version >> 8 < Version(title_id) >> 8;
}

const TitleFile* LiveFiles::Find(uint32_t title_id,
                                 std::string_view name) const {
  const auto files = List(title_id);
  const auto it = std::ranges::find_if(files, [name](const TitleFile& file) {
    return xe::utf8::equal_case(file.name, name);
  });
  return it != files.end() ? &*it : nullptr;
}

std::string LiveFiles::Url(uint32_t title_id, const TitleFile& file) const {
  std::string url = url_ + Title(title_id) + "/";
  for (const char c : file.name) {
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
        (c >= 'a' && c <= 'z') || c == '-' || c == '.' || c == '_' ||
        c == '~') {
      url.push_back(c);
    } else {
      url += fmt::format("%{:02X}", uint8_t(c));
    }
  }
  return url;
}

bool WriteTitleFiles(std::span<uint8_t> results, uint32_t address,
                     uint32_t title_id, std::span<const TitleFile> files,
                     uint32_t start, uint32_t limit) {
  // The results' header, then an XSTORAGE_FILE_INFO for each file, then their
  // server paths. All are packed.
  constexpr size_t kHeaderSize = 0xC, kInfoSize = 0x41;
  // XONLINE_CONTENT_TYPE of every file titles share.
  constexpr uint32_t kContentType = 1;
  if (results.size() < kHeaderSize) {
    return false;
  }
  const auto wanted = files.subspan(std::min<size_t>(start, files.size()));
  std::vector<std::u16string> paths;
  size_t size = kHeaderSize;
  for (const TitleFile& file :
       wanted.first(std::min<size_t>(limit, wanted.size()))) {
    paths.push_back(xe::to_utf16(
        *BuildServerPath(kTitleFacility, title_id, 0, 0, file.name)));
    const size_t file_size = kInfoSize + (paths.back().size() + 1) * 2;
    if (size + file_size > results.size()) {
      if (paths.size() == 1) {
        return false;
      }
      paths.pop_back();
      break;
    }
    size += file_size;
  }
  uint8_t* out = results.data();
  std::memset(out, 0, size);
  xe::store_and_swap<uint32_t>(out, uint32_t(files.size()));
  xe::store_and_swap<uint32_t>(out + 4, uint32_t(paths.size()));
  xe::store_and_swap<uint32_t>(out + 8, address + uint32_t(kHeaderSize));
  size_t path_offset = kHeaderSize + paths.size() * kInfoSize;
  for (size_t i = 0; i < paths.size(); ++i) {
    const TitleFile& file = wanted[i];
    uint8_t* info = out + kHeaderSize + i * kInfoSize;
    const size_t path_size = (paths[i].size() + 1) * 2;
    xe::store_and_swap<uint32_t>(info, title_id);
    xe::store_and_swap<uint32_t>(info + 0x19, kContentType);
    // As stored, then as installed.
    xe::store_and_swap<uint32_t>(info + 0x1D, file.size);
    xe::store_and_swap<uint32_t>(info + 0x21, file.size);
    xe::store_and_swap<uint64_t>(info + 0x25, file.created);
    xe::store_and_swap<uint64_t>(info + 0x2D, file.modified);
    xe::store_and_swap<uint16_t>(info + 0x37, uint16_t(path_size));
    xe::store_and_swap<uint32_t>(info + 0x39, address + uint32_t(path_offset));
    for (const char16_t unit : paths[i]) {
      xe::store_and_swap<uint16_t>(out + path_offset, uint16_t(unit));
      path_offset += 2;
    }
    path_offset += 2;
  }
  return true;
}

}  // namespace xe::kernel::xam
