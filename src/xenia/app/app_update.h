/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APP_APP_UPDATE_H_
#define XENIA_APP_APP_UPDATE_H_

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "xenia/base/platform.h"

namespace xe {
namespace app {

// GitHub's list of xenia-edge releases, newest first.
inline constexpr std::string_view kAppReleasesUrl =
    "https://api.github.com/repos/has207/xenia-edge/releases?per_page=10";

// The end of this platform's release asset name, after the tag.
#if XE_PLATFORM_WIN32
inline constexpr std::string_view kAppReleaseAssetSuffix = "_windows.zip";
#elif XE_PLATFORM_MAC
inline constexpr std::string_view kAppReleaseAssetSuffix = "_macos.dmg";
#else
inline constexpr std::string_view kAppReleaseAssetSuffix = "_linux.AppImage";
#endif

// A release number, the UTC date it was made and that day's count from 0, as
// in 20261221.3.
struct AppVersion {
  uint32_t date = 0;
  uint32_t number = 0;

  auto operator<=>(const AppVersion&) const = default;
};

std::optional<AppVersion> ParseAppVersion(std::string_view text);

// Release notes as publish-release.sh writes them, as plain text: headings
// end in a colon, list items get bullets and the compare link is dropped.
std::string AppReleaseNotesText(std::string_view markdown);

struct AppRelease {
  std::string tag;
  AppVersion version;
  // Plain text, from AppReleaseNotesText.
  std::string notes;
  std::string page_url;
  std::string asset_url;
  // Lowercase hex, empty when GitHub gives none.
  std::string asset_sha256;
};

// Whether |releases_json| reads as a GitHub release list. |newest| gets its
// newest published release with an asset named xenia_edge_<tag><asset_suffix>,
// and stays empty when none has one.
bool FindNewestAppRelease(std::string_view releases_json,
                          std::string_view asset_suffix,
                          std::optional<AppRelease>& newest);

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_APP_UPDATE_H_
