/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/app/app_update.h"

#include <string>

#include "third_party/catch/include/catch.hpp"

namespace xe {
namespace app {
namespace test {

namespace {

constexpr char kDigest[] =
    "sha256:"
    "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef";

std::string Asset(const std::string& name, const std::string& digest = "") {
  std::string json = "{\"name\":\"" + name +
                     "\",\"browser_download_url\":\"https://dl/" + name + "\"";
  if (!digest.empty()) {
    json += ",\"digest\":\"" + digest + "\"";
  }
  return json + "}";
}

std::string Release(const std::string& tag, const std::string& assets,
                    bool draft = false, bool prerelease = false) {
  return "{\"tag_name\":\"" + tag +
         "\",\"draft\":" + (draft ? "true" : "false") +
         ",\"prerelease\":" + (prerelease ? "true" : "false") +
         ",\"html_url\":\"https://page/" + tag + "\",\"body\":\"notes " + tag +
         "\",\"assets\":[" + assets + "]}";
}

std::optional<AppRelease> Newest(const std::string& json) {
  std::optional<AppRelease> newest;
  REQUIRE(FindNewestAppRelease(json, "_linux.AppImage", newest));
  return newest;
}

}  // namespace

TEST_CASE("ParseAppVersion", "[app_update]") {
  const auto version = ParseAppVersion("20261221.3");
  REQUIRE(version);
  CHECK(version->date == 20261221);
  CHECK(version->number == 3);
  CHECK(*ParseAppVersion("20261221.10") > *ParseAppVersion("20261221.9"));
  CHECK(*ParseAppVersion("20261222.0") > *ParseAppVersion("20261221.10"));
  for (const char* bad :
       {"", "20261221", "20261221.", ".3", "v20261221.3", "20261221.3a",
        "20261221.-3", "2026-12-21.3", "20261221.3.1"}) {
    INFO(bad);
    CHECK_FALSE(ParseAppVersion(bad));
  }
}

TEST_CASE("AppReleaseNotesText", "[app_update]") {
  CHECK(AppReleaseNotesText(
            "### Changes\n\n- [GPU] Add a thing (`e5158a6`)\n- [Vulkan] Fix a "
            "thing (`0c28179`)\n\n**Full changelog**: "
            "https://github.com/has207/xenia-edge/compare/20261221.2..."
            "20261221.3\n") ==
        "Changes:\n\xE2\x80\xA2 [GPU] Add a thing (`e5158a6`)\n\xE2\x80\xA2 "
        "[Vulkan] Fix a thing (`0c28179`)");
  CHECK(AppReleaseNotesText("### Changes\r\n\r\n- [GPU] Add a thing\r\n") ==
        "Changes:\n\xE2\x80\xA2 [GPU] Add a thing");
  CHECK(AppReleaseNotesText("Some words\n\n- a\n") ==
        "Some words\n\n\xE2\x80\xA2 a");
  CHECK(AppReleaseNotesText("") == "");
}

TEST_CASE("FindNewestAppRelease picks the highest version", "[app_update]") {
  const auto newest = Newest(
      "[" +
      Release("20261220.1", Asset("xenia_edge_20261220.1_linux.AppImage")) +
      "," +
      Release("20261221.0", Asset("xenia_edge_20261221.0_linux.AppImage")) +
      "," +
      Release("20261220.4", Asset("xenia_edge_20261220.4_linux.AppImage")) +
      "]");
  REQUIRE(newest);
  CHECK(newest->tag == "20261221.0");
  CHECK(newest->version == AppVersion{20261221, 0});
  CHECK(newest->page_url == "https://page/20261221.0");
  CHECK(newest->notes == "notes 20261221.0");
  CHECK(newest->asset_url == "https://dl/xenia_edge_20261221.0_linux.AppImage");
}

TEST_CASE("FindNewestAppRelease skips releases without this platform's asset",
          "[app_update]") {
  const auto newest = Newest(
      "[" + Release("20261221.1", Asset("xenia_edge_20261221.1_windows.zip")) +
      "," +
      Release("20261221.0", Asset("xenia_edge_20261221.0_macos.dmg") + "," +
                                Asset("xenia_edge_20261221.0_linux.AppImage")) +
      "]");
  REQUIRE(newest);
  CHECK(newest->tag == "20261221.0");
}

TEST_CASE("FindNewestAppRelease skips drafts, prereleases and other tags",
          "[app_update]") {
  const auto newest = Newest(
      "[" +
      Release("20261223.0", Asset("xenia_edge_20261223.0_linux.AppImage"),
              true) +
      "," +
      Release("20261222.0", Asset("xenia_edge_20261222.0_linux.AppImage"),
              false, true) +
      "," + Release("v2", Asset("xenia_edge_v2_linux.AppImage")) + "," +
      Release("20261221.0", Asset("xenia_edge_20261221.0_linux.AppImage")) +
      "]");
  REQUIRE(newest);
  CHECK(newest->tag == "20261221.0");
}

TEST_CASE("FindNewestAppRelease reads the asset digest", "[app_update]") {
  const auto with_digest =
      Newest("[" +
             Release("20261221.0",
                     Asset("xenia_edge_20261221.0_linux.AppImage", kDigest)) +
             "]");
  REQUIRE(with_digest);
  CHECK(with_digest->asset_sha256 ==
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");

  for (const char* digest :
       {"", "md5:0123456789abcdef0123456789abcdef", "sha256:0123",
        "sha256:"
        "z123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"}) {
    INFO(digest);
    const auto release =
        Newest("[" +
               Release("20261221.0",
                       Asset("xenia_edge_20261221.0_linux.AppImage", digest)) +
               "]");
    REQUIRE(release);
    CHECK(release->asset_sha256.empty());
  }
}

TEST_CASE("FindNewestAppRelease without a usable release", "[app_update]") {
  CHECK_FALSE(Newest("[]"));
  CHECK_FALSE(Newest(
      "[" + Release("20261221.0", Asset("xenia_edge_20261221.0_macos.dmg")) +
      "]"));
  std::optional<AppRelease> newest;
  CHECK_FALSE(FindNewestAppRelease("{\"message\":\"rate limited\"}",
                                   "_linux.AppImage", newest));
  CHECK_FALSE(FindNewestAppRelease("[{", "_linux.AppImage", newest));
  CHECK_FALSE(newest);
}

}  // namespace test
}  // namespace app
}  // namespace xe
