/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/xam_live.h"

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/clock.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/game_info_database.h"
#include "xenia/kernel/xam/live_friends.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/user_property.h"
#include "xenia/kernel/xam/user_settings.h"
#include "xenia/kernel/xam/user_tracker.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xam/xam_xnet.h"
#include "xenia/kernel/xconfig.h"
#include "xenia/net/live_directory.h"
#include "xenia/net/live_presence.h"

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
  PublishPresence(kernel_state);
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

namespace {

// How a property reads in rich presence.
std::u16string PropertyText(const Property* property) {
  if (!property) {
    return {};
  }
  const auto& data = property->get_data()->data;
  switch (property->get_type()) {
    case X_USER_DATA_TYPE::INT32:
      return xe::to_utf16(fmt::format("{}", int32_t(data.s32)));
    case X_USER_DATA_TYPE::INT64:
      return xe::to_utf16(fmt::format("{}", int64_t(data.s64)));
    case X_USER_DATA_TYPE::DOUBLE:
      return xe::to_utf16(fmt::format("{}", double(data.f64)));
    case X_USER_DATA_TYPE::FLOAT:
      return xe::to_utf16(fmt::format("{}", float(data.f32)));
    case X_USER_DATA_TYPE::WSTRING: {
      auto text = std::get<std::u16string>(property->get_host_data());
      text.resize(std::min(text.find(u'\0'), text.size()));
      return text;
    }
    default:
      return {};
  }
}

// Renders user |user_index|'s rich presence from what the title set.
void RenderPresence(KernelState* kernel_state, XamModule& xam,
                    uint32_t user_index) {
  const auto format = xam.local_presence()[user_index].format;
  const auto* profile = kernel_state->xam_state()->GetUserProfile(user_index);
  const auto* database = kernel_state->emulator()->game_info_database();
  std::u16string text;
  if (!format.empty() && profile && database && database->IsValid()) {
    const XLanguage language = xeGetLanguage(true);
    const auto* tracker = kernel_state->xam_state()->user_tracker();
    const uint64_t xuid = profile->xuid();
    text = RenderRichPresence(
        format,
        [&](uint32_t id) {
          const auto value = tracker->GetUserContext(xuid, id);
          return value ? database->GetContextValueString(id, *value, language)
                       : std::u16string();
        },
        [&](uint32_t id) {
          return PropertyText(tracker->GetProperty(xuid, id));
        });
  }
  xam.EditLocalPresence(user_index, [&](LocalPresence& local) {
    local.rich_presence = std::move(text);
  });
  PublishPresence(kernel_state);
}

}  // namespace

void PublishPresence(KernelState* kernel_state) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  if (!xam) {
    return;
  }
  const auto presence = xam->local_presence();
  uint32_t live_users = 0;
  std::vector<net::presence::User> users;
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    const auto* profile = kernel_state->xam_state()->GetUserProfile(i);
    if (!profile || !profile->IsLiveEnabled()) {
      continue;
    }
    live_users |= 1u << i;
    const auto& local = presence[i];
    net::presence::User user;
    user.xuid = profile->GetOnlineXUID();
    user.gamertag = profile->name().substr(0, net::presence::kGamertagLimit);
    user.state = kFriendOnline | local.state;
    user.session = local.session;
    user.title_id = kernel_state->title_id();
    user.rich_presence = local.rich_presence;
    user.session_info = local.sealed_info;
    users.push_back(std::move(user));
  }
  xam->set_live_users(live_users);
  auto backend = xam->presence_backend();
  if (backend && !backend->Publish(std::move(users))) {
    XELOGW("Live: the presence of the signed-in users can't be published");
  }
}

void SetPresenceSession(KernelState* kernel_state, uint32_t user_index,
                        const SessionInfo& info, uint32_t state) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  if (!xam) {
    return;
  }
  const auto keys = xam->title_keys();
  net::KeyId session;
  std::copy_n(info.begin(), session.size(), session.begin());
  xam->EditLocalPresence(user_index, [&](LocalPresence& local) {
    if (local.session_info != info) {
      local.session = session;
      local.session_info = info;
      // Only consoles of the title can join it.
      local.sealed_info = keys ? net::presence::SealSessionInfo(*keys, info)
                               : std::vector<uint8_t>();
    }
    local.state = state;
  });
  PublishPresence(kernel_state);
}

void LeavePresenceSession(KernelState* kernel_state, uint32_t user_index,
                          const net::KeyId& session) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  if (!xam) {
    return;
  }
  xam->EditLocalPresence(user_index, [&](LocalPresence& local) {
    if (local.session == session) {
      local.session = {};
      local.state = 0;
      local.session_info = {};
      local.sealed_info.clear();
    }
  });
  PublishPresence(kernel_state);
}

void SetPresenceMode(KernelState* kernel_state, uint32_t user_index,
                     uint32_t mode) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  if (!xam || user_index >= XUserMaxUserCount) {
    return;
  }
  // Friends read it as the title words it for this console.
  const auto* database = kernel_state->emulator()->game_info_database();
  auto format = database && database->IsValid()
                    ? database->GetRichPresenceFormat(mode, xeGetLanguage(true))
                    : std::u16string();
  xam->EditLocalPresence(user_index, [&](LocalPresence& local) {
    local.mode = mode;
    local.format = std::move(format);
  });
  RenderPresence(kernel_state, *xam, user_index);
}

void UpdateRichPresence(KernelState* kernel_state, uint32_t user_index,
                        uint32_t id) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  if (!xam || user_index >= XUserMaxUserCount) {
    return;
  }
  // Contexts have no type in their top bits, properties do.
  const bool context = !(id >> 28);
  bool shown = false;
  RenderRichPresence(
      xam->local_presence()[user_index].format,
      [&](uint32_t field) {
        shown |= context && field == id;
        return std::u16string();
      },
      [&](uint32_t field) {
        shown |= !context && field == id;
        return std::u16string();
      });
  if (shown) {
    RenderPresence(kernel_state, *xam, user_index);
  }
}

void UpdateFriend(KernelState* kernel_state, uint32_t live_users,
                  const net::presence::User& user, bool online) {
  const auto change = kernel_state->emulator()->live_friends()->Update(
      user, online, Clock::QueryGuestSystemTime());
  if (!change.changed) {
    return;
  }
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    if (!(live_users & (1u << i))) {
      continue;
    }
    if (change.added) {
      kernel_state->BroadcastNotification(kXNotificationFriendsFriendAdded, i);
    }
    kernel_state->BroadcastNotification(kXNotificationFriendsPresenceChanged,
                                        i);
  }
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
