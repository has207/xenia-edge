/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/live_friends.h"

#include <algorithm>
#include <tuple>

namespace xe {
namespace kernel {
namespace xam {

namespace {

// XSESSION_CREATE_* flags.
constexpr uint32_t kSessionArbitration = 0x10;
constexpr uint32_t kSessionPeerNetwork = 0x20;
constexpr uint32_t kSessionJoinViaPresenceDisabled = 0x200;
constexpr uint32_t kSessionJoinInProgressDisabled = 0x400;
constexpr uint32_t kSessionJoinViaPresenceFriendsOnly = 0x800;
// What an offline friend keeps of their state.
constexpr uint32_t kOfflineMask = 0xF4000000;

void WriteBig(std::span<uint8_t> out, size_t offset, uint64_t value,
              size_t size) {
  for (size_t i = 0; i < size; ++i) {
    out[offset + i] = uint8_t(value >> (8 * (size - 1 - i)));
  }
}

// What titles see of a friend's state and whether they see the rest of their
// presence.
uint32_t VisibleState(uint32_t state) {
  if (state & kFriendCloaked) {
    state = state & (kFriendReceivedInvite | kFriendInviteAccepted)
                ? state & ~kFriendCloaked
                : state & kFriendRequestMask;
  }
  return state & kFriendOnline ? state : state & kOfflineMask;
}

// Writes |entry| from its state on, as X_ONLINE_FRIEND and X_ONLINE_PRESENCE
// share it up to the rich presence. Only the friend has the invite and the
// request bits.
void WritePresenceFields(const LiveFriend& entry, std::span<uint8_t> out,
                         size_t state_offset, bool invite) {
  const uint32_t state =
      VisibleState(invite ? entry.state : entry.state & ~kFriendRequestMask);
  const bool online = state & kFriendOnline;
  size_t offset = state_offset;
  WriteBig(out, offset, state, 4);
  offset += 4;
  if (online) {
    std::copy(entry.session.begin(), entry.session.end(), out.begin() + offset);
    WriteBig(out, offset + 8, entry.title_id, 4);
  }
  offset += 12;
  WriteBig(out, offset, entry.user_time, 8);
  offset += 8;
  if (invite) {
    std::copy(entry.invite_session.begin(), entry.invite_session.end(),
              out.begin() + offset);
    if (online) {
      WriteBig(out, offset + 8, entry.invite_time, 8);
    }
    offset += 16;
  }
  if (!online) {
    return;
  }
  const size_t length =
      std::min(entry.rich_presence.size(), net::presence::kRichPresenceLimit);
  WriteBig(out, offset, length, 4);
  for (size_t i = 0; i < length; ++i) {
    WriteBig(out, offset + 4 + 2 * i, entry.rich_presence[i], 2);
  }
}

bool LessGamertag(const std::string& a, const std::string& b) {
  return std::lexicographical_compare(
      a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
        const auto lower = [](char c) {
          return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
        };
        return lower(x) < lower(y);
      });
}

}  // namespace

uint32_t SessionPresenceState(const PresenceSession& session) {
  if (session.deleted) {
    return 0;
  }
  uint32_t state = session.in_progress ? kFriendPlaying : 0;
  const bool closed =
      !(session.flags & kSessionPeerNetwork) ||
      session.flags & kSessionJoinViaPresenceDisabled ||
      session.filled_public_slots >= session.max_public_slots ||
      !session.game_type ||
      (session.in_progress &&
       session.flags & (kSessionJoinInProgressDisabled | kSessionArbitration));
  if (!closed) {
    state |= session.flags & kSessionJoinViaPresenceFriendsOnly
                 ? kFriendJoinableFriendsOnly
                 : kFriendJoinable;
  }
  return state;
}

LiveFriends::Change LiveFriends::Update(const net::presence::User& user,
                                        bool online, uint64_t now) {
  std::lock_guard lock(mutex_);
  auto [found, added] = friends_.try_emplace(user.xuid);
  LiveFriend& entry = found->second;
  LiveFriend updated = entry;
  updated.xuid = user.xuid;
  if (!user.gamertag.empty()) {
    updated.gamertag = user.gamertag;
  }
  updated.state = entry.state & kFriendRequestMask;
  if (online) {
    updated.state |= (user.state & ~kFriendRequestMask) | kFriendOnline;
    updated.session = user.session;
    updated.title_id = user.title_id;
    updated.rich_presence = user.rich_presence;
    updated.session_info = user.session_info;
  } else {
    updated.session = {};
    updated.title_id = 0;
    updated.rich_presence.clear();
    updated.session_info.clear();
  }
  if (added || std::tie(updated.state, updated.session, updated.title_id) !=
                   std::tie(entry.state, entry.session, entry.title_id)) {
    updated.user_time = now;
  }
  const bool changed = added || updated != entry;
  entry = std::move(updated);
  return {added, changed};
}

bool LiveFriends::SetAllOffline(uint64_t now) {
  std::lock_guard lock(mutex_);
  bool any = false;
  for (auto& [xuid, entry] : friends_) {
    if (entry.state & kFriendOnline) {
      any = true;
      entry.state &= kFriendRequestMask;
      entry.session = {};
      entry.title_id = 0;
      entry.rich_presence.clear();
      entry.session_info.clear();
      entry.user_time = now;
    }
  }
  return any;
}

bool LiveFriends::Contains(uint64_t xuid) const {
  std::lock_guard lock(mutex_);
  return friends_.contains(xuid);
}

std::optional<LiveFriend> LiveFriends::Find(uint64_t xuid) const {
  std::lock_guard lock(mutex_);
  auto found = friends_.find(xuid);
  return found != friends_.end() ? std::optional(found->second) : std::nullopt;
}

std::vector<LiveFriend> LiveFriends::List(uint32_t title_id) const {
  std::vector<LiveFriend> list;
  {
    std::lock_guard lock(mutex_);
    for (const auto& [xuid, entry] : friends_) {
      list.push_back(entry);
    }
  }
  // Invites and requests first, then those online, in this title first.
  const auto rank = [&](const LiveFriend& entry) {
    const uint32_t state = entry.state;
    const bool online = state & kFriendOnline;
    return std::tuple(
        !(state & kFriendReceivedInvite), !(state & kFriendInviteAccepted),
        !((state & kFriendSentInvite) && !(state & kFriendInviteRejected)),
        !(state & kFriendReceivedRequest), !(state & kFriendSentRequest),
        !(online && !(state & kFriendCloaked)),
        !(online && entry.title_id == title_id));
  };
  std::stable_sort(list.begin(), list.end(),
                   [&](const LiveFriend& a, const LiveFriend& b) {
                     const auto rank_a = rank(a), rank_b = rank(b);
                     if (rank_a != rank_b) {
                       return rank_a < rank_b;
                     }
                     return LessGamertag(a.gamertag, b.gamertag);
                   });
  if (list.size() > kFriendsLimit) {
    list.resize(kFriendsLimit);
  }
  return list;
}

void WriteOnlineFriend(const LiveFriend& entry, std::span<uint8_t> out) {
  std::fill_n(out.begin(), kOnlineFriendSize, 0);
  WriteBig(out, 0, entry.xuid, 8);
  std::copy_n(entry.gamertag.begin(),
              std::min(entry.gamertag.size(), net::presence::kGamertagLimit),
              out.begin() + 8);
  WritePresenceFields(entry, out, 0x18, true);
}

void WriteOnlinePresence(const LiveFriend& entry, std::span<uint8_t> out) {
  std::fill_n(out.begin(), kOnlinePresenceSize, 0);
  WriteBig(out, 0, entry.xuid, 8);
  WritePresenceFields(entry, out, 0x08, false);
}

std::u16string RenderRichPresence(
    std::u16string_view format,
    const std::function<std::u16string(uint32_t id)>& context,
    const std::function<std::u16string(uint32_t id)>& property) {
  std::u16string text;
  for (size_t i = 0; i < format.size();) {
    // A field is {c<decimal>} or {p0x<hex>}.
    const auto rest = format.substr(i);
    const bool is_context = rest.starts_with(u"{c");
    const bool is_property = rest.starts_with(u"{p0x");
    const size_t start = is_context ? 2 : is_property ? 4 : 0;
    const size_t end = rest.find(u'}');
    uint64_t id = 0;
    bool valid = start && end != rest.npos && end > start && end - start <= 10;
    for (size_t j = start; valid && j < end; ++j) {
      const char16_t c = rest[j];
      uint32_t digit;
      if (c >= u'0' && c <= u'9') {
        digit = uint32_t(c - u'0');
      } else if (is_property && c >= u'a' && c <= u'f') {
        digit = uint32_t(c - u'a' + 10);
      } else if (is_property && c >= u'A' && c <= u'F') {
        digit = uint32_t(c - u'A' + 10);
      } else {
        valid = false;
        break;
      }
      id = id * (is_property ? 16 : 10) + digit;
      valid = id <= UINT32_MAX;
    }
    if (!valid) {
      text += format[i++];
      continue;
    }
    text += is_context ? context(uint32_t(id)) : property(uint32_t(id));
    i += end + 1;
  }
  if (text.size() > net::presence::kRichPresenceLimit) {
    text.resize(net::presence::kRichPresenceLimit);
  }
  return text;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
