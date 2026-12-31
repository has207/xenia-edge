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
#include "xenia/kernel/xam/xam_ui.h"
#include "xenia/kernel/xam/xam_xnet.h"
#include "xenia/kernel/xconfig.h"
#include "xenia/net/live_directory.h"
#include "xenia/net/live_presence.h"

DECLARE_bool(network_live_local_only);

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

// Whether the running title is told about the Live connection.
static bool SeesLive(KernelState* kernel_state) {
  return kernel_state->title_id() != kDashboardID;
}

uint32_t LogonState(KernelState* kernel_state) {
  return SeesLive(kernel_state) && LiveConnected(kernel_state)
             ? kLogonConnected
             : kLogonDisconnected;
}

bool LiveConnectionUp(KernelState* kernel_state) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  const auto xnet = xam ? xam->started_xnet() : nullptr;
  return SeesLive(kernel_state) && xnet && xnet->online();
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
    if (changed) {
      ReportLiveConnection(kernel_state, online);
    }
    xam->RestoreLeaderboards();
  } else {
    // Signing in to Live starts the title's XNet online, which needs the title
    // loaded. Starting it reports the connection.
    changed = online && kernel_state->GetExecutableModule() && xam->xnet();
  }
  if (changed && SeesLive(kernel_state)) {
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

std::filesystem::path StorageFolder(KernelState* kernel_state) {
  return kernel_state->emulator()->storage_root() / "xstorage";
}

bool CanDownload(KernelState* kernel_state) {
  return !cvars::network_live_local_only &&
         kernel_state->emulator()->downloader();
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

// The time accepted invites and friends' invites are stamped with.
uint64_t Now() { return Clock::QueryGuestSystemTime(); }

// User |user_index| if signed in to Live.
const UserProfile* LiveProfile(KernelState* kernel_state, uint32_t user_index) {
  const auto* profile = kernel_state->xam_state()->GetUserProfile(user_index);
  return profile && profile->IsLiveEnabled() ? profile : nullptr;
}

// The first local user signed in to Live.
std::optional<uint32_t> FirstLiveUser(KernelState* kernel_state) {
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    if (LiveProfile(kernel_state, i)) {
      return i;
    }
  }
  return std::nullopt;
}

// Keeps |invite| for its game and tells the title if it runs the game.
void AcceptInvite(KernelState* kernel_state, uint32_t user_index,
                  AcceptedInvite invite) {
  const bool running =
      invite.game_title_id == kernel_state->emulator()->game_title_id();
  kernel_state->emulator()->live_friends()->Accept(std::move(invite));
  if (running) {
    kernel_state->BroadcastNotification(kXNotificationLiveInviteAccepted,
                                        user_index);
  }
}

}  // namespace

void ShowLiveToast(KernelState* kernel_state, std::string text) {
  if (SeesLive(kernel_state)) {
    ShowToast(kernel_state, "Xbox Live", std::move(text));
  }
}

void ReportLiveConnection(KernelState* kernel_state, bool online, bool show) {
  XELOGI("Live: {}", online ? "connected" : "disconnected");
  if (show) {
    ShowLiveToast(kernel_state, online ? "Connected" : "Disconnected");
  }
  kernel_state->emulator()->on_live_connection_changed();
}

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
    user.game_title_id = kernel_state->emulator()->game_title_id();
    user.rich_presence = local.rich_presence;
    user.session_info = local.sealed_info;
    user.title_session_info = local.title_sealed_info;
    users.push_back(std::move(user));
  }
  xam->set_live_users(live_users);
  auto backend = xam->presence_backend();
  if (backend && !backend->Publish(std::move(users))) {
    XELOGW("Live: the presence of the signed-in users can't be published");
  }

  // The first user's session, one that friends could join through presence or
  // an invite over one they couldn't.
  std::optional<LiveParty> party;
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    const auto* profile = LiveProfile(kernel_state, i);
    const auto& local = presence[i];
    const bool joinable =
        (local.state & (kFriendJoinable | kFriendJoinableFriendsOnly)) ||
        local.invitable;
    if (!profile || local.session == net::KeyId{} ||
        (party && (party->joinable || !joinable))) {
      continue;
    }
    party.emplace();
    party->ticket.title_id = kernel_state->title_id();
    party->ticket.game_title_id = kernel_state->emulator()->game_title_id();
    party->ticket.host = profile->GetOnlineXUID();
    party->ticket.session_info = local.session_info;
    party->filled_slots = local.filled_slots;
    party->max_slots = local.max_slots;
    party->joinable = joinable;
  }
  kernel_state->emulator()->on_live_party(party ? &*party : nullptr);
}

void SetPresenceSession(KernelState* kernel_state, uint32_t user_index,
                        const SessionInfo& info, uint32_t state, bool invitable,
                        uint32_t filled_slots, uint32_t max_slots) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  if (!xam) {
    return;
  }
  const auto keys = xam->title_keys();
  const auto title_keys =
      net::secure::DeriveTitle(kernel_state->emulator()->game_title_id());
  net::KeyId session;
  std::copy_n(info.begin(), session.size(), session.begin());
  xam->EditLocalPresence(user_index, [&](LocalPresence& local) {
    if (local.session_info != info) {
      local.session = session;
      local.session_info = info;
      local.sealed_info = keys ? net::presence::SealSessionInfo(*keys, info)
                               : std::vector<uint8_t>();
      local.title_sealed_info =
          net::presence::SealSessionInfo(title_keys, info);
    }
    local.state = state;
    local.invitable = invitable;
    local.filled_slots = filled_slots;
    local.max_slots = max_slots;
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
      local.invitable = false;
      local.session_info = {};
      local.sealed_info.clear();
      local.title_sealed_info.clear();
      local.filled_slots = 0;
      local.max_slots = 0;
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
                  const net::presence::User& user, bool online, bool on_lan) {
  // The sessions local users are in, where invites from friends end.
  std::vector<net::KeyId> own_sessions;
  if (auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex")) {
    for (const auto& local : xam->local_presence()) {
      if (local.session != net::KeyId{}) {
        own_sessions.push_back(local.session);
      }
    }
  }
  const auto change = kernel_state->emulator()->live_friends()->Update(
      user, online, Now(), own_sessions, on_lan);
  if (!change.changed) {
    return;
  }
  if (change.came_online && live_users) {
    ShowToast(kernel_state, "Friend online",
              fmt::format("{} is online", user.gamertag));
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

void ReceiveFriendInvite(KernelState* kernel_state,
                         const net::presence::Invite& invite) {
  kernel_state->emulator()->live_friends()->ReceiveInvite(invite, Now());
  ShowToast(kernel_state, "Game invite",
            fmt::format("{} invited you to play. Answer from Friends.",
                        invite.gamertag));
}

void ReceiveInviteAnswer(KernelState* kernel_state,
                         const net::presence::Answer& answer) {
  kernel_state->emulator()->live_friends()->ReceiveAnswer(answer);
}

std::optional<net::KeyId> InvitingSession(KernelState* kernel_state,
                                          uint32_t user_index) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  if (!xam || !LiveProfile(kernel_state, user_index)) {
    return std::nullopt;
  }
  const net::KeyId session = xam->local_presence()[user_index].session;
  return session != net::KeyId{} ? std::optional(session) : std::nullopt;
}

void SendInvites(KernelState* kernel_state, uint32_t user_index,
                 std::span<const uint64_t> xuids, std::u16string_view text) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  const auto* profile = LiveProfile(kernel_state, user_index);
  if (!xam || !profile) {
    return;
  }
  auto backend = xam->presence_backend();
  if (!backend) {
    return;
  }
  // Even a session friends can't join goes along, as it does on Live.
  const auto local = xam->local_presence()[user_index];
  net::presence::Invite invite;
  invite.inviter = profile->GetOnlineXUID();
  invite.gamertag = profile->name().substr(0, net::presence::kGamertagLimit);
  invite.title_id = kernel_state->title_id();
  invite.game_title_id = kernel_state->emulator()->game_title_id();
  invite.session = local.session;
  invite.text = text.substr(0, net::presence::kInviteTextLimit);
  invite.session_info = local.sealed_info;
  invite.title_session_info = local.title_sealed_info;
  auto* friends = kernel_state->emulator()->live_friends();
  for (uint64_t xuid : xuids) {
    invite.invitee = xuid;
    if (backend->SendInvite(invite)) {
      friends->SentInvite(xuid);
    }
  }
}

bool AnswerInvite(KernelState* kernel_state, uint32_t user_index,
                  uint64_t inviter, bool accepted) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  const auto* profile = LiveProfile(kernel_state, user_index);
  if (!xam || !profile) {
    return false;
  }
  const auto answered =
      kernel_state->emulator()->live_friends()->AnswerInvite(inviter, accepted);
  if (!answered) {
    return false;
  }
  if (auto backend = xam->presence_backend()) {
    backend->SendAnswer({profile->GetOnlineXUID(), inviter,
                         answered->invite_session, accepted});
  }
  if (accepted) {
    AcceptInvite(kernel_state, user_index,
                 {profile->GetOnlineXUID(), inviter, answered->invite_title_id,
                  answered->invite_game_title_id, answered->invite_session_info,
                  true, Now()});
  }
  return true;
}

bool JoinFriend(KernelState* kernel_state, uint32_t user_index,
                uint64_t friend_xuid) {
  const auto* profile = LiveProfile(kernel_state, user_index);
  const auto entry =
      kernel_state->emulator()->live_friends()->Find(friend_xuid);
  if (!profile || !entry || !(entry->state & kFriendOnline) ||
      !(entry->state & (kFriendJoinable | kFriendJoinableFriendsOnly)) ||
      entry->session_info.empty()) {
    return false;
  }
  AcceptInvite(kernel_state, user_index,
               {profile->GetOnlineXUID(), friend_xuid, entry->title_id,
                entry->game_title_id, entry->session_info, false, Now()});
  return true;
}

void AcceptJoin(KernelState* kernel_state, const JoinTicket& ticket) {
  AcceptedInvite invite{
      0,
      ticket.host,
      ticket.title_id,
      ticket.game_title_id,
      {ticket.session_info.begin(), ticket.session_info.end()},
      true,
      Now()};
  invite.open = true;
  if (const auto user = FirstLiveUser(kernel_state)) {
    AcceptInvite(kernel_state, *user, std::move(invite));
  } else {
    kernel_state->emulator()->live_friends()->Accept(std::move(invite));
  }
}

std::optional<InviteInfo> TakeAcceptedInvite(KernelState* kernel_state,
                                             uint32_t user_index) {
  auto xam = kernel_state->GetKernelModule<XamModule>("xam.xex");
  const auto* profile = LiveProfile(kernel_state, user_index);
  if (!xam || !profile) {
    return std::nullopt;
  }
  const auto invite = kernel_state->emulator()->live_friends()->TakeAccepted(
      profile->GetOnlineXUID(), kernel_state->emulator()->game_title_id(),
      Now());
  if (!invite) {
    return std::nullopt;
  }
  // Some sessions only open with the keys of the title's XNet.
  xam->xnet();
  const auto keys = xam->title_keys();
  auto session_info = invite->open
                          ? std::optional(invite->session_info)
                          : net::presence::OpenSessionInfo(
                                net::secure::DeriveTitle(invite->game_title_id),
                                invite->session_info);
  if (!session_info && keys) {
    session_info = net::presence::OpenSessionInfo(*keys, invite->session_info);
  }
  if (!session_info || session_info->size() != std::tuple_size_v<SessionInfo>) {
    return std::nullopt;
  }
  InviteInfo info{};
  xe::store_and_swap<uint64_t>(info.data(), invite->invitee
                                                ? invite->invitee
                                                : profile->GetOnlineXUID());
  xe::store_and_swap<uint64_t>(info.data() + 0x08, invite->inviter);
  xe::store_and_swap<uint32_t>(info.data() + 0x10, invite->title_id);
  std::copy(session_info->begin(), session_info->end(), info.begin() + 0x14);
  xe::store_and_swap<uint32_t>(info.data() + 0x50, invite->from_game_invite);
  return info;
}

std::optional<uint32_t> PendingInviteUser(KernelState* kernel_state) {
  const auto invitee =
      kernel_state->emulator()->live_friends()->PendingAccepted(
          kernel_state->emulator()->game_title_id(), Now());
  if (invitee && !*invitee) {
    return FirstLiveUser(kernel_state);
  }
  for (uint32_t i = 0; invitee && i < XUserMaxUserCount; ++i) {
    const auto* profile = LiveProfile(kernel_state, i);
    if (profile && profile->GetOnlineXUID() == *invitee) {
      return i;
    }
  }
  return std::nullopt;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
