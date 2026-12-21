/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/app/app_update.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <utility>

#include "rapidjson/document.h"

namespace xe {
namespace app {

namespace {

std::optional<uint32_t> ParseDecimal(std::string_view text) {
  uint32_t value = 0;
  const char* end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(text.data(), end, value);
  if (text.empty() || ec != std::errc() || ptr != end) {
    return std::nullopt;
  }
  return value;
}

std::optional<std::string_view> StringMember(const rapidjson::Value& object,
                                             const char* name) {
  const auto member = object.FindMember(name);
  if (member == object.MemberEnd() || !member->value.IsString()) {
    return std::nullopt;
  }
  return std::string_view(member->value.GetString(),
                          member->value.GetStringLength());
}

bool IsTrue(const rapidjson::Value& object, const char* name) {
  const auto member = object.FindMember(name);
  return member != object.MemberEnd() && member->value.IsTrue();
}

// The hex of an asset digest such as "sha256:<hex>", empty for any other kind.
std::string Sha256FromDigest(std::string_view digest) {
  constexpr std::string_view kPrefix = "sha256:";
  if (!digest.starts_with(kPrefix)) {
    return {};
  }
  digest.remove_prefix(kPrefix.size());
  if (digest.size() != 64) {
    return {};
  }
  std::string hex;
  for (const char c : digest) {
    if (!std::isxdigit(static_cast<unsigned char>(c))) {
      return {};
    }
    hex += char(std::tolower(static_cast<unsigned char>(c)));
  }
  return hex;
}

}  // namespace

std::optional<AppVersion> ParseAppVersion(std::string_view text) {
  const size_t dot = text.find('.');
  if (dot == std::string_view::npos) {
    return std::nullopt;
  }
  const auto date = ParseDecimal(text.substr(0, dot));
  const auto number = ParseDecimal(text.substr(dot + 1));
  if (!date || !number) {
    return std::nullopt;
  }
  return AppVersion{*date, *number};
}

std::string AppReleaseNotesText(std::string_view markdown) {
  std::string text;
  bool after_heading = false;
  while (!markdown.empty()) {
    const size_t end = markdown.find('\n');
    std::string_view line = markdown.substr(0, end);
    markdown.remove_prefix(end == std::string_view::npos ? markdown.size()
                                                         : end + 1);
    if (line.ends_with('\r')) {
      line.remove_suffix(1);
    }
    if (line.starts_with("**Full changelog**")) {
      continue;
    }
    if (line.starts_with('#')) {
      line.remove_prefix(std::min(line.find_first_not_of("# "), line.size()));
      text += line;
      text += ":\n";
      after_heading = true;
      continue;
    }
    if (line.empty() && after_heading) {
      continue;
    }
    after_heading = false;
    if (line.starts_with("- ")) {
      line.remove_prefix(2);
      text += "\xE2\x80\xA2 ";
    }
    text += line;
    text += '\n';
  }
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.back()))) {
    text.pop_back();
  }
  return text;
}

bool FindNewestAppRelease(std::string_view releases_json,
                          std::string_view asset_suffix,
                          std::optional<AppRelease>& newest) {
  newest.reset();
  rapidjson::Document doc;
  // Iterative, since the answer comes off the network and nesting deep enough
  // would overflow the stack of the recursive parser.
  doc.Parse<rapidjson::kParseIterativeFlag>(releases_json.data(),
                                            releases_json.size());
  if (doc.HasParseError() || !doc.IsArray()) {
    return false;
  }
  for (const auto& entry : doc.GetArray()) {
    if (!entry.IsObject() || IsTrue(entry, "draft") ||
        IsTrue(entry, "prerelease")) {
      continue;
    }
    const auto tag = StringMember(entry, "tag_name");
    const auto version = tag ? ParseAppVersion(*tag) : std::nullopt;
    if (!version || (newest && newest->version >= *version)) {
      continue;
    }
    const auto assets = entry.FindMember("assets");
    if (assets == entry.MemberEnd() || !assets->value.IsArray()) {
      continue;
    }
    const std::string asset_name =
        "xenia_edge_" + std::string(*tag) + std::string(asset_suffix);
    for (const auto& asset : assets->value.GetArray()) {
      if (!asset.IsObject() || StringMember(asset, "name") != asset_name) {
        continue;
      }
      const auto url = StringMember(asset, "browser_download_url");
      if (!url) {
        break;
      }
      AppRelease release;
      release.tag = *tag;
      release.version = *version;
      release.notes =
          AppReleaseNotesText(StringMember(entry, "body").value_or(""));
      release.page_url = StringMember(entry, "html_url").value_or("");
      release.asset_url = *url;
      release.asset_sha256 =
          Sha256FromDigest(StringMember(asset, "digest").value_or(""));
      newest = std::move(release);
      break;
    }
  }
  return true;
}

}  // namespace app
}  // namespace xe
