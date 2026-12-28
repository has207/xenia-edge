/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xsession.h"

#include <algorithm>
#include <cstring>
#include <span>
#include <string>
#include <tuple>

#include "xenia/base/logging.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/game_info_database.h"
#include "xenia/kernel/xam/live_friends.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/user_tracker.h"
#include "xenia/kernel/xam/xam_live.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xam/xam_xnet.h"
#include "xenia/kernel/xam/xdbf/spa_info.h"
#include "xenia/net/live_directory.h"
#include "xenia/net/xnet.h"

namespace xe {
namespace kernel {

namespace {

constexpr uint32_t kContextGameType = 0x800A;
constexpr uint32_t kContextGameMode = 0x800B;
constexpr uint32_t kGameTypeRanked = 0;

// The join and invite flags, which XSessionModify may change.
constexpr uint32_t kModifiableFlags =
    SessionFlags::INVITES_DISABLED | SessionFlags::JOIN_VIA_PRESENCE_DISABLED |
    SessionFlags::JOIN_IN_PROGRESS_DISABLED |
    SessionFlags::JOIN_VIA_PRESENCE_FRIENDS_ONLY;

constexpr uint32_t kMemberPrivateSlot = 1;

struct XSESSION_LOCAL_DETAILS {
  xe::be<uint32_t> user_index_host;
  xe::be<uint32_t> game_type;
  xe::be<uint32_t> game_mode;
  xe::be<uint32_t> flags;
  xe::be<uint32_t> max_public_slots;
  xe::be<uint32_t> max_private_slots;
  xe::be<uint32_t> available_public_slots;
  xe::be<uint32_t> available_private_slots;
  xe::be<uint32_t> actual_member_count;
  xe::be<uint32_t> returned_member_count;
  xe::be<uint32_t> state;
  xe::be<uint32_t> padding;
  xe::be<uint64_t> nonce;
  XSESSION_INFO session_info;
  net::KeyId arbitration_id;
  xe::be<uint32_t> members_ptr;
};
static_assert_size(XSESSION_LOCAL_DETAILS, 0x80);

struct XSESSION_MEMBER {
  xe::be<uint64_t> online_xuid;
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> flags;
};
static_assert_size(XSESSION_MEMBER, 0x10);

struct XSESSION_VIEW_PROPERTIES {
  xe::be<uint32_t> view_id;
  xe::be<uint32_t> property_count;
  xe::be<uint32_t> properties_ptr;
};
static_assert_size(XSESSION_VIEW_PROPERTIES, 0xC);

}  // namespace

XSession::XSession(KernelState* kernel_state)
    : XObject(kernel_state, kObjectType) {}

XSession::~XSession() {
  std::lock_guard lock(mutex_);
  Withdraw();
  // Closing the session without deleting it leaves its presence too.
  state_ = kDeleted;
  UpdatePresence();
}

X_STATUS XSession::Initialize() {
  // ObDereferenceObject finds the object by the handle CreateNative stashes.
  if (!CreateNative(sizeof(X_DISPATCH_HEADER))) {
    return X_STATUS_NO_MEMORY;
  }
  return X_STATUS_SUCCESS;
}

object_ref<XSession> XSession::FromGuest(KernelState* kernel_state,
                                         uint32_t guest_ptr) {
  if (!guest_ptr) {
    return nullptr;
  }
  auto header =
      kernel_state->memory()->TranslateVirtual<X_DISPATCH_HEADER*>(guest_ptr);
  if (header->wait_list.flink_ptr != kXObjSignature) {
    return nullptr;
  }
  auto session = kernel_state->object_table()->LookupObject<XSession>(
      header->wait_list.blink_ptr);
  // The handle may have been recycled for another object.
  if (!session || session->guest_object() != guest_ptr) {
    return nullptr;
  }
  return session;
}

X_RESULT XSession::Create(uint32_t flags, uint32_t user_index,
                          uint32_t max_public_slots, uint32_t max_private_slots,
                          uint32_t session_info_ptr, uint32_t nonce_ptr) {
  {
    std::lock_guard lock(mutex_);
    flags_ = flags;
    user_index_ = user_index;
    max_public_slots_ = max_public_slots;
    max_private_slots_ = max_private_slots;
    game_type_ = CreatorContext(kContextGameType);
    if (flags & SessionFlags::HOST) {
      net::Random(
          std::span(reinterpret_cast<uint8_t*>(&nonce_), sizeof(nonce_)));
      if (nonce_ptr) {
        xe::store_and_swap<uint64_t>(memory()->TranslateVirtual(nonce_ptr),
                                     nonce_);
      }
    }
  }
  if (!session_info_ptr) {
    return X_ERROR_SUCCESS;
  }

  auto info = memory()->TranslateVirtual<XSESSION_INFO*>(session_info_ptr);
  const bool peer_network = flags & SessionFlags::PEER_NETWORK;
  const bool host = flags & SessionFlags::HOST;
  // The host of a presence or matchmaking session gets an online key.
  const bool live_host =
      host && (flags & (SessionFlags::PRESENCE | SessionFlags::MATCHMAKING));
  auto xnet = peer_network || live_host ? xam::GetXNet(kernel_state_) : nullptr;
  if (host) {
    if (live_host) {
      net::XNet::CreateOnlineKey(info->session_id, info->key_exchange_key);
    } else {
      net::XNet::CreateSystemLinkKey(
          info->session_id, info->key_exchange_key,
          xnet ? xnet->cross_platform()
               : xam::CrossPlatformSystemLink(kernel_state_));
    }
    // The address XNetGetTitleXnAddr gives.
    info->host_address = {};
    if (xnet) {
      info->host_address =
          xnet->online() ? xnet->online_identity() : xnet->identity();
    }
  } else if (!peer_network) {
    *info = {};
  }
  {
    std::lock_guard lock(mutex_);
    info_ = *info;
  }
  // Only a peer network session registers its key.
  if (xnet && peer_network) {
    // The title may have registered the key itself.
    const uint32_t error =
        xnet->RegisterKey(info->session_id, info->key_exchange_key);
    if (error && error != net::kWsaAlready) {
      XELOGW("XSession: XNet refused the session key, error {}", error);
      return 0x8015520D;
    }
    xnet_ = xnet;
    registered_key_ = info->session_id;
  }
  if (live_host) {
    auto directory = xam::GetLiveDirectory(kernel_state_);
    std::lock_guard lock(mutex_);
    directory_ = directory;
    listed_ = true;
    UpdateListing();
  }
  return X_ERROR_SUCCESS;
}

X_RESULT XSession::DeleteSession() {
  {
    std::lock_guard lock(mutex_);
    state_ = kDeleted;
    Withdraw();
    UpdatePresence();
  }
  if (registered_key_) {
    if (auto xnet = xnet_.lock()) {
      xnet->UnregisterKey(*registered_key_);
    }
    registered_key_.reset();
  }
  return X_ERROR_SUCCESS;
}

void XSession::Join(uint32_t count, uint32_t xuids_ptr,
                    uint32_t user_indices_ptr, uint32_t private_slots_ptr) {
  auto* xam = kernel_state_->xam_state();
  std::lock_guard lock(mutex_);
  for (uint32_t i = 0; i < count; ++i) {
    Member member;
    if (user_indices_ptr) {
      const uint32_t user_index = xe::load_and_swap<uint32_t>(
          memory()->TranslateVirtual(user_indices_ptr + i * 4));
      const auto* profile = xam->GetUserProfile(user_index);
      if (!profile) {
        continue;
      }
      member.xuid = profile->GetLogonXUID();
      member.user_index = user_index;
    } else if (xuids_ptr) {
      member.xuid = xe::load_and_swap<uint64_t>(
          memory()->TranslateVirtual(xuids_ptr + i * 8));
      // A signed-in user's XUID joins them as a local member.
      const uint8_t local =
          xam->profile_manager()->GetUserIndexAssignedToProfile(member.xuid);
      member.user_index = local < XUserMaxUserCount ? local : XUserIndexNone;
    } else {
      return;
    }
    // A private slot request takes a public slot once none are left.
    if (private_slots_ptr && UsedSlots().second < max_private_slots_) {
      member.private_slot =
          xe::load_and_swap<uint32_t>(
              memory()->TranslateVirtual(private_slots_ptr + i * 4)) != 0;
    }
    if (std::ranges::none_of(members_, [&](const Member& joined) {
          return joined.xuid == member.xuid;
        })) {
      members_.push_back(member);
    }
  }
  UpdateListing();
  UpdatePresence();
}

void XSession::Leave(uint32_t count, uint32_t xuids_ptr,
                     uint32_t user_indices_ptr) {
  std::lock_guard lock(mutex_);
  for (uint32_t i = 0; i < count; ++i) {
    if (user_indices_ptr) {
      const uint32_t user_index = xe::load_and_swap<uint32_t>(
          memory()->TranslateVirtual(user_indices_ptr + i * 4));
      std::erase_if(members_, [&](const Member& member) {
        return member.user_index == user_index;
      });
    } else if (xuids_ptr) {
      const uint64_t xuid = xe::load_and_swap<uint64_t>(
          memory()->TranslateVirtual(xuids_ptr + i * 8));
      std::erase_if(members_,
                    [&](const Member& member) { return member.xuid == xuid; });
    }
  }
  UpdateListing();
  UpdatePresence();
}

X_RESULT XSession::GetInvitationData(KernelState* kernel_state,
                                     uint32_t user_index, uint32_t info_ptr) {
  auto* info =
      info_ptr
          ? kernel_state->memory()->TranslateVirtual<XSESSION_INFO*>(info_ptr)
          : nullptr;
  if (info) {
    *info = {};
  }
  if (!kernel_state->xam_state()->GetUserProfile(user_index)) {
    return 0x80070490;  // HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
  }
  for (const auto& session :
       kernel_state->object_table()->GetObjectsByType<XSession>(
           XObject::Type::Session)) {
    std::lock_guard lock(session->mutex_);
    if (!(session->flags_ & SessionFlags::PRESENCE) ||
        session->state_ == kDeleted ||
        std::ranges::none_of(session->members_, [&](const Member& member) {
          return member.user_index == user_index;
        })) {
      continue;
    }
    if (!info) {
      return X_E_INVALIDARG;
    }
    *info = session->info_;
    return xam::SessionInviteError(session->DescribePresence());
  }
  return 0x80155200;  // X_ONLINE_E_SESSION_NOT_FOUND
}

void XSession::SettingChanged(KernelState* kernel_state, uint32_t user_index,
                              uint32_t id) {
  const auto* database = kernel_state->emulator()->game_info_database();
  if (!database || !database->IsValid()) {
    return;
  }
  const auto schema = database->GetMatchmakingCollection();
  if (!schema.contexts.contains(id) && !schema.properties.contains(id)) {
    return;
  }
  for (const auto& session :
       kernel_state->object_table()->GetObjectsByType<XSession>(
           XObject::Type::Session)) {
    std::lock_guard lock(session->mutex_);
    if (session->user_index_ == user_index) {
      session->UpdateListing();
    }
  }
}

X_RESULT XSession::RegisterArbitration() {
  std::lock_guard lock(mutex_);
  if (state_ >= kInGame) {
    return 0x80155206;  // X_ONLINE_E_SESSION_WRONG_STATE
  }
  if (flags_ & SessionFlags::ARBITRATION) {
    XELOGW("XSession: instances can't arbitrate a session between them");
    return X_E_FAIL;
  }
  state_ = kRegistration;
  UpdatePresence();
  return X_ERROR_SUCCESS;
}

void XSession::Start() {
  std::lock_guard lock(mutex_);
  if (state_ >= kInGame) {
    return;
  }
  if (flags_ & SessionFlags::STATS) {
    game_mode_ = CreatorContext(kContextGameMode);
  }
  state_ = kInGame;
  UpdateListing();
  UpdatePresence();
}

void XSession::End() {
  ViewStats stats;
  {
    std::lock_guard lock(mutex_);
    if (state_ != kInGame) {
      return;
    }
    stats.swap(stats_);
    state_ = kLobby;
    UpdateListing();
    UpdatePresence();
  }
  PublishStats(stats);
}

X_RESULT XSession::MigrateHost(uint32_t user_index, uint32_t info_ptr) {
  if (!info_ptr) {
    return X_E_INVALIDARG;
  }
  auto* info = memory()->TranslateVirtual<XSESSION_INFO*>(info_ptr);
  // Got first, as they can start XNet.
  auto xnet = xam::GetXNet(kernel_state_);
  auto directory = xam::GetLiveDirectory(kernel_state_);
  XSESSION_INFO old_info, new_info;
  {
    std::lock_guard lock(mutex_);
    if (state_ == kDeleted || info_.session_id == net::KeyId{} ||
        !(flags_ & (SessionFlags::PRESENCE | SessionFlags::MATCHMAKING)) ||
        !(flags_ & SessionFlags::PEER_NETWORK)) {
      return 0x80155206;  // X_ONLINE_E_SESSION_WRONG_STATE
    }
    const bool was_host = flags_ & SessionFlags::HOST;
    const bool host = user_index <= XUserMaxUserCount;
    if (host) {
      const auto* profile =
          kernel_state_->xam_state()->GetUserProfile(user_index);
      if (!profile) {
        return X_E_INVALIDARG;
      }
      if (!profile->IsLiveEnabled()) {
        return 0x80155209;  // X_ONLINE_E_SESSION_NOT_LOGGED_ON
      }
      if (was_host && user_index_ == user_index) {
        return X_ERROR_SUCCESS;
      }
    }
    if (was_host) {
      Withdraw();
    }
    old_info = info_;
    if (host) {
      // A new session for this console to host.
      net::XNet::CreateOnlineKey(info_.session_id, info_.key_exchange_key);
      info_.host_address = {};
      if (xnet) {
        info_.host_address =
            xnet->online() ? xnet->online_identity() : xnet->identity();
      }
      flags_ |= SessionFlags::HOST;
      user_index_ = user_index;
      *info = info_;
    } else {
      info_ = *info;
      flags_ &= ~SessionFlags::HOST;
    }
    new_info = info_;
    if (host &&
        (flags_ & (SessionFlags::PRESENCE | SessionFlags::MATCHMAKING))) {
      directory_ = directory;
      listed_ = true;
      UpdateListing();
    }
    UpdatePresence();
  }
  // Outside the lock, which XNet's callbacks can wait on.
  if (xnet &&
      xnet->ReplaceKey(old_info.session_id, new_info.session_id,
                       new_info.key_exchange_key) == 0 &&
      registered_key_ == old_info.session_id) {
    registered_key_ = new_info.session_id;
    xnet_ = xnet;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT XSession::WriteStats(uint64_t xuid, uint32_t view_count,
                              uint32_t views_ptr) {
  std::lock_guard lock(mutex_);
  if (!(flags_ & SessionFlags::STATS)) {
    return 0x80155204;  // X_ONLINE_E_SESSION_INVALID_FLAGS
  }
  if (state_ != kInGame) {
    return 0x80155206;  // X_ONLINE_E_SESSION_WRONG_STATE
  }
  if (!xuid) {
    return X_ERROR_SUCCESS;
  }
  // A member by either of their XUIDs.
  const xam::UserProfile* profile = nullptr;
  if (std::ranges::none_of(members_, [&](const Member& member) {
        profile =
            member.user_index < XUserMaxUserCount
                ? kernel_state_->xam_state()->GetUserProfile(member.user_index)
                : nullptr;
        return member.xuid == xuid || (profile && profile->xuid() == xuid);
      })) {
    return 0x80159003;
  }
  // Each console sends the stats of its own users.
  if (!profile || !profile->IsLiveEnabled()) {
    return X_ERROR_SUCCESS;
  }

  const auto* database = kernel_state_->emulator()->game_info_database();
  const auto* views =
      memory()->TranslateVirtual<const XSESSION_VIEW_PROPERTIES*>(views_ptr);
  // The first view's that fails, as the others are still written.
  X_RESULT result = X_ERROR_SUCCESS;
  const auto fail = [&](X_RESULT error) {
    if (result == X_ERROR_SUCCESS) {
      result = error;
    }
  };
  for (uint32_t i = 0; i < view_count; ++i) {
    const uint32_t view_id = views[i].view_id;
    // TODO(has207): Skill views, which take rating players against each other.
    if (xam::IsLeaderboardIdSkill(view_id)) {
      continue;
    }
    const auto view = database ? database->GetStatsView(view_id) : std::nullopt;
    if (!view) {
      fail(0x80159002);
      continue;
    }
    if (view->view.arbitrated) {
      // TODO(has207): Arbitrated views, which take every member's report.
      if (!(flags_ & SessionFlags::ARBITRATION)) {
        fail(0x80155205);
      }
      continue;
    }
    xam::AddWrittenStats(
        {memory()->TranslateVirtual<const xam::XUSER_PROPERTY*>(
             views[i].properties_ptr),
         views[i].property_count},
        stats_[profile->GetOnlineXUID()][view_id]);
  }
  return result;
}

X_RESULT XSession::FlushStats() {
  ViewStats stats;
  {
    std::lock_guard lock(mutex_);
    if (state_ != kInGame) {
      return 0x80155206;  // X_ONLINE_E_SESSION_WRONG_STATE
    }
    stats.swap(stats_);
  }
  PublishStats(stats);
  return X_ERROR_SUCCESS;
}

void XSession::PublishStats(const ViewStats& stats) {
  const auto* database = kernel_state_->emulator()->game_info_database();
  const auto store = stats.empty() || !database
                         ? nullptr
                         : xam::GetLeaderboards(kernel_state_);
  if (!store) {
    return;
  }
  for (const auto& [xuid, views] : stats) {
    const auto* profile = kernel_state_->xam_state()->GetUserProfileLive(xuid);
    if (!profile) {
      continue;
    }
    const xam::StatsUser user{xuid, profile->name()};
    for (const auto& [view_id, written] : views) {
      // The same names whichever language the player has.
      const auto view = database->GetEnglishStatsView(view_id);
      if (!view) {
        continue;
      }
      store->Write(
          xam::LeaderboardPlayer(*profile), view_id,
          [view = *view, user, written](const net::Standing* current) {
            auto standing = xam::MergeStats(view, user, written, current);
            if (standing) {
              XELOGI(
                  "Leaderboards: view {:08X} \"{}\" has rating {} with "
                  "{} columns",
                  view.view.id, view.view.name,
                  standing->rating ? std::to_string(*standing->rating) : "none",
                  standing->columns.size());
            }
            return standing;
          });
    }
  }
}

X_RESULT XSession::Modify(uint32_t flags, uint32_t max_public_slots,
                          uint32_t max_private_slots) {
  std::lock_guard lock(mutex_);
  uint32_t changed = flags ^ flags_;
  if (changed & ~(kModifiableFlags | SessionFlags::ARBITRATION)) {
    return 0x80155204;  // X_ONLINE_E_SESSION_INVALID_FLAGS
  }
  if (state_ == kDeleted) {
    return 0x80155206;  // X_ONLINE_E_SESSION_WRONG_STATE
  }
  // Only an unranked session may change these, arbitration only in the lobby.
  const bool ranked =
      game_type_ == kGameTypeRanked && (flags_ & SessionFlags::ARBITRATION);
  if (!ranked) {
    changed &= ~kModifiableFlags;
    if (state_ == kLobby) {
      changed &= ~uint32_t(SessionFlags::ARBITRATION);
    }
  }
  if (changed) {
    return 0x80155204;  // X_ONLINE_E_SESSION_INVALID_FLAGS
  }
  flags_ = flags;

  const auto [used_public, used_private] = UsedSlots();
  if (max_public_slots < used_public || max_private_slots < used_private) {
    UpdateListing();
    UpdatePresence();
    return 0x80155202;  // X_ONLINE_E_SESSION_FULL
  }
  max_public_slots_ = max_public_slots;
  max_private_slots_ = max_private_slots;
  UpdateListing();
  UpdatePresence();
  return X_ERROR_SUCCESS;
}

X_RESULT XSession::GetDetails(uint32_t size_ptr, uint32_t details_ptr) {
  if (!size_ptr || !details_ptr) {
    return X_E_INVALIDARG;
  }
  const uint32_t size =
      xe::load_and_swap<uint32_t>(memory()->TranslateVirtual(size_ptr));
  if (size < sizeof(XSESSION_LOCAL_DETAILS)) {
    return X_E_INVALIDARG;
  }

  std::lock_guard lock(mutex_);
  auto* details =
      memory()->TranslateVirtual<XSESSION_LOCAL_DETAILS*>(details_ptr);
  details->user_index_host =
      flags_ & SessionFlags::HOST ? user_index_ : XUserIndexNone;
  details->game_type = game_type_;
  // The mode follows the creator's context while the session is in the lobby.
  if (state_ == kLobby) {
    game_mode_ = CreatorContext(kContextGameMode);
  }
  details->game_mode = game_mode_;
  details->flags = flags_;
  details->max_public_slots = max_public_slots_;
  details->max_private_slots = max_private_slots_;

  // Only a matchmaking session reports free slots.
  const auto [available_public, available_private] =
      flags_ & SessionFlags::MATCHMAKING ? OpenSlots()
                                         : std::pair<uint32_t, uint32_t>{};
  details->available_public_slots = available_public;
  details->available_private_slots = available_private;
  details->state = state_;
  details->nonce = nonce_;
  details->session_info = info_;
  details->arbitration_id = {};

  // Members follow the details and those that don't fit are only counted.
  const uint32_t members_ptr =
      details_ptr + uint32_t(sizeof(XSESSION_LOCAL_DETAILS));
  const uint32_t room = uint32_t((size - sizeof(XSESSION_LOCAL_DETAILS)) /
                                 sizeof(XSESSION_MEMBER));
  auto* members = memory()->TranslateVirtual<XSESSION_MEMBER*>(members_ptr);
  uint32_t returned = 0;
  for (const auto& member : members_) {
    if (returned == room) {
      break;
    }
    members[returned].online_xuid = member.xuid;
    members[returned].user_index = member.user_index;
    members[returned].flags = member.private_slot ? kMemberPrivateSlot : 0;
    ++returned;
  }
  details->actual_member_count = uint32_t(members_.size());
  details->returned_member_count = returned;
  details->members_ptr = members_ptr;
  return X_E_SUCCESS;
}

std::pair<uint32_t, uint32_t> XSession::UsedSlots() const {
  const auto used_private = uint32_t(std::ranges::count_if(
      members_, [](const Member& member) { return member.private_slot; }));
  return {uint32_t(members_.size()) - used_private, used_private};
}

std::pair<uint32_t, uint32_t> XSession::OpenSlots() const {
  // A session in progress may be closed to joiners.
  const bool closed = (flags_ & (SessionFlags::JOIN_IN_PROGRESS_DISABLED |
                                 SessionFlags::ARBITRATION)) &&
                      state_ == kInGame;
  if (closed || state_ == kDeleted) {
    return {0, 0};
  }
  const auto [used_public, used_private] = UsedSlots();
  return {max_public_slots_ - std::min(used_public, max_public_slots_),
          max_private_slots_ - std::min(used_private, max_private_slots_)};
}

xam::SessionDescription XSession::Describe() const {
  xam::SessionDescription session;
  std::memcpy(session.info.data(), &info_, sizeof(info_));
  session.flags = flags_;
  std::tie(session.open_public_slots, session.open_private_slots) = OpenSlots();
  std::tie(session.filled_public_slots, session.filled_private_slots) =
      UsedSlots();
  session.attributes = xam::GamerAttributes(kernel_state_, user_index_, true);
  auto* xam = kernel_state_->xam_state();
  const auto* profile = xam->GetUserProfile(user_index_);
  const auto* database = kernel_state_->emulator()->game_info_database();
  if (!profile || !database || !database->IsValid()) {
    return session;
  }
  // The title's matchmaking contexts, at its defaults where the host hasn't set
  // them, and the properties the host set.
  const auto schema = database->GetMatchmakingCollection();
  const auto* tracker = xam->user_tracker();
  for (uint32_t id : schema.contexts) {
    std::optional<uint32_t> value;
    if (id == kContextGameType) {
      value = game_type_;
    } else if (id == kContextGameMode) {
      // The mode follows the creator's context while the session is in the
      // lobby.
      value = state_ == kLobby ? CreatorContext(id) : game_mode_;
    } else if (const auto set = tracker->GetUserContext(profile->xuid(), id)) {
      value = set;
    } else if (const auto context = database->GetContext(id)) {
      value = context->default_value;
    }
    if (value) {
      session.attributes.push_back({id, *value, {}});
    }
  }
  for (uint32_t id : schema.properties) {
    const auto* property = tracker->GetProperty(profile->xuid(), id);
    if (!property ||
        std::ranges::find(session.attributes, id, &xam::SessionAttribute::id) !=
            session.attributes.end()) {
      continue;
    }
    xam::SessionAttribute attribute{id};
    const auto type = property->get_type();
    if (property->requires_additional_data()) {
      const auto data = property->get_extended_data();
      attribute.data.assign(data.begin(), data.end());
    } else if (type == xam::X_USER_DATA_TYPE::INT64 ||
               type == xam::X_USER_DATA_TYPE::DOUBLE ||
               type == xam::X_USER_DATA_TYPE::DATETIME) {
      attribute.value = property->get_data()->data.filetime;
    } else {
      attribute.value = property->get_data()->data.u32;
    }
    session.attributes.push_back(std::move(attribute));
  }
  return session;
}

void XSession::UpdateListing() {
  auto directory = directory_.lock();
  if (!listed_ || !directory) {
    return;
  }
  const auto session = Describe();
  // Searches find only matchmaking sessions with public slots. Only those are
  // listed where anyone with the title reads them, keys included.
  std::optional<net::secure::SessionSlots> slots;
  net::secure::ListingAttributes attributes;
  if ((flags_ & SessionFlags::MATCHMAKING) && max_public_slots_) {
    slots = net::secure::SessionSlots{
        session.open_public_slots, session.open_private_slots,
        session.filled_public_slots, session.filled_private_slots};
    const auto* database = kernel_state_->emulator()->game_info_database();
    attributes = xam::PublicAttributes(
        game_type_, session.attributes,
        [&](uint32_t id) {
          return database ? database->GetAttributeName(id) : std::string();
        },
        [&](uint32_t id, uint32_t value) {
          return database ? database->GetContextValueName(id, value)
                          : std::string();
        },
        [&](uint32_t id) {
          return database && database->NamesContextValues(id);
        });
  }
  const uint32_t error =
      directory->Advertise(info_.session_id, SerializeSession(session), slots,
                           std::move(attributes));
  if (error) {
    XELOGW("XSession: the Live directory can't list the session, error {}",
           error);
  }
}

void XSession::Withdraw() {
  if (!listed_) {
    return;
  }
  listed_ = false;
  if (auto directory = directory_.lock()) {
    directory->Withdraw(info_.session_id);
  }
}

void XSession::UpdatePresence() {
  if (!(flags_ & SessionFlags::PRESENCE)) {
    return;
  }
  std::vector<uint32_t> users;
  if (state_ != kDeleted) {
    for (const auto& member : members_) {
      if (member.user_index < XUserMaxUserCount) {
        users.push_back(member.user_index);
      }
    }
  }
  for (uint32_t user : presence_users_) {
    if (std::ranges::find(users, user) == users.end()) {
      xam::LeavePresenceSession(kernel_state_, user, info_.session_id);
    }
  }
  const auto session = DescribePresence();
  const uint32_t state = xam::SessionPresenceState(session);
  const bool invitable = !xam::SessionInviteError(session);
  xam::SessionInfo info;
  std::memcpy(info.data(), &info_, sizeof(info_));
  for (uint32_t user : users) {
    xam::SetPresenceSession(
        kernel_state_, user, info, state, invitable,
        session.filled_public_slots + session.filled_private_slots,
        session.max_public_slots + session.max_private_slots);
  }
  presence_users_ = std::move(users);
}

xam::PresenceSession XSession::DescribePresence() const {
  xam::PresenceSession session;
  session.flags = flags_;
  session.in_progress = state_ == kInGame;
  session.deleted = state_ == kDeleted;
  session.max_public_slots = max_public_slots_;
  session.max_private_slots = max_private_slots_;
  std::tie(session.filled_public_slots, session.filled_private_slots) =
      UsedSlots();
  session.game_type = game_type_;
  return session;
}

uint32_t XSession::CreatorContext(uint32_t id) const {
  auto* xam = kernel_state_->xam_state();
  const auto* profile = xam->GetUserProfile(user_index_);
  if (!profile) {
    return 0;
  }
  return xam->user_tracker()->GetUserContext(profile->xuid(), id).value_or(0);
}

}  // namespace kernel
}  // namespace xe
