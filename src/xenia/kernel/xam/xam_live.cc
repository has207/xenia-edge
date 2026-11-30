/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xam_live.h"

#include "xenia/base/string.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/user_settings.h"
#include "xenia/kernel/xam/user_tracker.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xam/xam_xnet.h"
#include "xenia/kernel/xconfig.h"
#include "xenia/net/live_directory.h"

namespace xe {
namespace kernel {
namespace xam {

bool LiveProfileSignedIn(KernelState* kernel_state) {
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    const auto* profile = kernel_state->xam_state()->GetUserProfile(i);
    if (profile && profile->IsLiveEnabled()) {
      return true;
    }
  }
  return false;
}

bool LiveConnected(KernelState* kernel_state) {
  if (!LiveProfileSignedIn(kernel_state)) {
    return false;
  }
  auto xnet = GetXNet(kernel_state);
  return xnet && xnet->online();
}

void UpdateLiveConnection(KernelState* kernel_state) {
  if (!XNetEnabled()) {
    return;
  }
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  const bool online = LiveProfileSignedIn(kernel_state);
  bool changed;
  if (auto xnet = xam->started_xnet()) {
    changed = xnet->SetOnline(online);
  } else {
    // Signing in to Live starts the title's XNet online, which needs the title
    // loaded.
    changed = online && kernel_state->GetExecutableModule() && xam->xnet();
  }
  if (changed) {
    kernel_state->BroadcastNotification(
        kXNotificationLiveConnectionChanged,
        online ? kLogonConnected : kLogonDisconnected);
  }
}

std::vector<SessionAttribute> GamerAttributes(KernelState* kernel_state,
                                              uint32_t user_index,
                                              bool gamertag) {
  // X_PROPERTY_GAMER_ZONE, _COUNTRY, _LANGUAGE, _RATING, _PUID and _HOSTNAME.
  constexpr uint32_t kZone = 0x10008101, kCountry = 0x10008102,
                     kLanguage = 0x10008103, kRating = 0x50008104,
                     kPuid = 0x20008107, kHostname = 0x40008109;
  auto* xam = kernel_state->xam_state();
  auto* profile = xam->GetUserProfile(user_index);
  if (!profile) {
    return {};
  }
  std::vector<SessionAttribute> attributes;
  // Only what is set goes along.
  const auto* tracker = xam->user_tracker();
  if (const auto zone =
          tracker->GetSetting(profile, kDashboardID,
                              uint32_t(UserSettingId::XPROFILE_GAMERCARD_ZONE));
      zone && zone->get_data()->data.u32) {
    attributes.push_back({kZone, zone->get_data()->data.u32, {}});
  }
  if (const auto rating =
          tracker->GetSetting(profile, kDashboardID,
                              uint32_t(UserSettingId::XPROFILE_GAMERCARD_REP));
      rating && rating->get_data()->data.f32 > 0.0f) {
    attributes.push_back({kRating, rating->get_data()->data.u32, {}});
  }
  auto* config = kernel_state->xconfig();
  if (const auto country = config->ReadSetting<uint8_t>(XCONFIG_USER_CATEGORY,
                                                        XCONFIG_USER_COUNTRY)) {
    attributes.push_back({kCountry, country, {}});
  }
  if (const auto language = config->ReadSetting<uint32_t>(
          XCONFIG_USER_CATEGORY, XCONFIG_USER_LANGUAGE)) {
    attributes.push_back({kLanguage, language, {}});
  }
  attributes.push_back({kPuid, profile->GetLogonXUID(), {}});
  if (gamertag) {
    // A terminated big-endian UTF-16 string.
    std::vector<uint8_t> name;
    for (char16_t c : xe::to_utf16(profile->name())) {
      name.push_back(uint8_t(c >> 8));
      name.push_back(uint8_t(c));
    }
    name.resize(name.size() + 2, 0);
    attributes.push_back({kHostname, 0, std::move(name)});
  }
  return attributes;
}

std::shared_ptr<net::LiveDirectory> GetLiveDirectory(
    KernelState* kernel_state) {
  if (!XNetEnabled()) {
    return nullptr;
  }
  return kernel_state->GetKernelModule<XamModule>("xam.xex")->live_directory();
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
