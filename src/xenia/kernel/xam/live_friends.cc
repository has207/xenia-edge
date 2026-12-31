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
#include <utility>

#include "third_party/mbedtls/include/mbedtls/base64.h"

namespace xe {
namespace kernel {
namespace xam {

namespace {

// XSESSION_CREATE_* flags.
constexpr uint32_t kSessionArbitration = 0x10;
constexpr uint32_t kSessionPeerNetwork = 0x20;
constexpr uint32_t kSessionInvitesDisabled = 0x100;
constexpr uint32_t kSessionJoinViaPresenceDisabled = 0x200;
constexpr uint32_t kSessionJoinInProgressDisabled = 0x400;
constexpr uint32_t kSessionJoinViaPresenceFriendsOnly = 0x800;
// What an offline friend keeps of their state.
constexpr uint32_t kOfflineMask = 0xF4000000;
// An accepted invite is read within this many whole minutes.
constexpr uint64_t kAcceptedMinutes = 15;
constexpr uint64_t kMinute = 600000000;

void WriteBig(std::span<uint8_t> out, size_t offset, uint64_t value,
              size_t size) {
  for (size_t i = 0; i < size; ++i) {
    out[offset + i] = uint8_t(value >> (8 * (size - 1 - i)));
  }
}

uint64_t ReadBig(std::span<const uint8_t> in, size_t offset, size_t size) {
  uint64_t value = 0;
  for (size_t i = 0; i < size; ++i) {
    value = value << 8 | in[offset + i];
  }
  return value;
}

// Version, title ID, game title ID, host and XSESSION_INFO.
constexpr uint8_t kJoinTicketVersion = 2;
constexpr size_t kJoinTicketSize = 1 + 4 + 4 + 8 + 0x3C;
// Discord's limit on a join secret, in base64.
static_assert((kJoinTicketSize + 2) / 3 * 4 <= 128);

// The session info of a presence::User or Invite that most copies of its title
// open.
template <typename Record>
const std::vector<uint8_t>& BestSessionInfo(const Record& record) {
  return record.title_session_info.empty() ? record.session_info
                                           : record.title_session_info;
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

uint32_t SessionInviteError(const PresenceSession& session) {
  if (session.flags & kSessionInvitesDisabled ||
      !(session.flags & kSessionPeerNetwork) || !session.game_type ||
      (session.in_progress && session.flags & (kSessionJoinInProgressDisabled |
                                               kSessionArbitration))) {
    return 0x80155203;
  }
  if (session.filled_public_slots + session.filled_private_slots >=
      session.max_public_slots + session.max_private_slots) {
    return 0x80155202;  // X_ONLINE_E_SESSION_FULL
  }
  return 0;
}

LiveFriends::Change LiveFriends::Update(
    const net::presence::User& user, bool online, uint64_t now,
    std::span<const net::KeyId> own_sessions, bool on_lan) {
  std::lock_guard lock(mutex_);
  auto [found, first] = friends_.try_emplace(user.xuid);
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
    updated.game_title_id = user.game_title_id;
    updated.rich_presence = user.rich_presence;
    updated.session_info = BestSessionInfo(user);
  } else {
    updated.session = {};
    updated.title_id = 0;
    updated.game_title_id = 0;
    updated.rich_presence.clear();
    updated.session_info.clear();
  }
  // An invite stands while the inviter is in its session.
  updated.state &= ~kFriendReceivedInvite;
  if (updated.invite_session != net::KeyId{} &&
      updated.session == updated.invite_session) {
    updated.state |= kFriendReceivedInvite;
  }
  // Invites are done with once both are in one session.
  if (updated.session != net::KeyId{} &&
      std::ranges::find(own_sessions, updated.session) != own_sessions.end()) {
    updated.state &= ~(kFriendSentInvite | kFriendReceivedInvite |
                       kFriendInviteAccepted | kFriendInviteRejected);
  }
  if (first || std::tie(updated.state, updated.session, updated.title_id) !=
                   std::tie(entry.state, entry.session, entry.title_id)) {
    updated.user_time = now;
  }
  updated.unheard = false;
  updated.is_friend |= on_lan;
  Change change;
  if (updated.is_friend) {
    change.added = !entry.is_friend;
    change.changed = updated != entry;
    change.came_online =
        online &&
        (change.added || (!(entry.state & kFriendOnline) && !entry.unheard));
  }
  entry = std::move(updated);
  return change;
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
      entry.game_title_id = 0;
      entry.rich_presence.clear();
      entry.session_info.clear();
      entry.user_time = now;
      entry.unheard = true;
    }
  }
  return any;
}

bool LiveFriends::Contains(uint64_t xuid) const {
  std::lock_guard lock(mutex_);
  auto found = friends_.find(xuid);
  return found != friends_.end() && found->second.is_friend;
}

size_t LiveFriends::OnlineCount() const {
  std::lock_guard lock(mutex_);
  return std::ranges::count_if(friends_, [](const auto& entry) {
    return entry.second.listed() && entry.second.state & kFriendOnline;
  });
}

std::optional<LiveFriend> LiveFriends::Find(uint64_t xuid) const {
  std::lock_guard lock(mutex_);
  auto found = friends_.find(xuid);
  return found != friends_.end() ? std::optional(found->second) : std::nullopt;
}

std::vector<LiveFriend> LiveFriends::List(uint32_t title_id) const {
  auto list = Everyone(title_id);
  std::erase_if(list, [](const LiveFriend& entry) { return !entry.is_friend; });
  if (list.size() > kFriendsLimit) {
    list.resize(kFriendsLimit);
  }
  return list;
}

std::vector<LiveFriend> LiveFriends::Everyone(uint32_t title_id) const {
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
  return list;
}

void LiveFriends::ReceiveInvite(const net::presence::Invite& invite,
                                uint64_t now) {
  std::lock_guard lock(mutex_);
  LiveFriend& entry = friends_[invite.inviter];
  entry.xuid = invite.inviter;
  if (entry.gamertag.empty()) {
    entry.gamertag = invite.gamertag;
  }
  entry.state |= kFriendReceivedInvite;
  entry.session = invite.session;
  entry.title_id = invite.title_id;
  entry.game_title_id = invite.game_title_id;
  entry.invite_session = invite.session;
  entry.invite_time = now;
  entry.invite_title_id = invite.title_id;
  entry.invite_game_title_id = invite.game_title_id;
  entry.invite_session_info = BestSessionInfo(invite);
  entry.invite_text = invite.text;
}

void LiveFriends::SentInvite(uint64_t xuid) {
  std::lock_guard lock(mutex_);
  auto found = friends_.find(xuid);
  if (found != friends_.end()) {
    auto& state = found->second.state;
    state = (state & ~(kFriendInviteAccepted | kFriendInviteRejected)) |
            kFriendSentInvite;
  }
}

void LiveFriends::ReceiveAnswer(const net::presence::Answer& answer) {
  std::lock_guard lock(mutex_);
  auto found = friends_.find(answer.invitee);
  if (found != friends_.end()) {
    auto& state = found->second.state;
    state = (state & ~kFriendSentInvite) |
            (answer.accepted ? kFriendInviteAccepted : kFriendInviteRejected);
  }
}

std::optional<LiveFriend> LiveFriends::AnswerInvite(uint64_t inviter,
                                                    bool accepted) {
  std::lock_guard lock(mutex_);
  auto found = friends_.find(inviter);
  if (found == friends_.end() || found->second.invite_session == net::KeyId{}) {
    return std::nullopt;
  }
  LiveFriend& entry = found->second;
  const LiveFriend answered = entry;
  entry.state &= ~kFriendReceivedInvite;
  entry.invite_session = {};
  entry.invite_time = 0;
  entry.invite_title_id = 0;
  entry.invite_game_title_id = 0;
  entry.invite_session_info.clear();
  entry.invite_text.clear();
  // Joining one session ends every invite to others.
  if (accepted) {
    for (auto& [xuid, other] : friends_) {
      other.state &=
          ~(kFriendSentInvite | kFriendInviteAccepted | kFriendInviteRejected);
    }
  }
  return answered;
}

std::string EncodeJoinTicket(const JoinTicket& ticket) {
  std::array<uint8_t, kJoinTicketSize> bytes;
  bytes[0] = kJoinTicketVersion;
  WriteBig(bytes, 1, ticket.title_id, 4);
  WriteBig(bytes, 5, ticket.game_title_id, 4);
  WriteBig(bytes, 9, ticket.host, 8);
  std::copy(ticket.session_info.begin(), ticket.session_info.end(),
            bytes.begin() + 17);
  std::string text((bytes.size() + 2) / 3 * 4 + 1, '\0');
  size_t written = 0;
  mbedtls_base64_encode(reinterpret_cast<unsigned char*>(text.data()),
                        text.size(), &written, bytes.data(), bytes.size());
  text.resize(written);
  return text;
}

std::optional<JoinTicket> DecodeJoinTicket(std::string_view text) {
  std::array<uint8_t, kJoinTicketSize + 3> bytes;
  size_t read = 0;
  if (mbedtls_base64_decode(bytes.data(), bytes.size(), &read,
                            reinterpret_cast<const unsigned char*>(text.data()),
                            text.size()) ||
      read != kJoinTicketSize || bytes[0] != kJoinTicketVersion) {
    return std::nullopt;
  }
  JoinTicket ticket;
  ticket.title_id = uint32_t(ReadBig(bytes, 1, 4));
  ticket.game_title_id = uint32_t(ReadBig(bytes, 5, 4));
  ticket.host = ReadBig(bytes, 9, 8);
  std::copy_n(bytes.begin() + 17, ticket.session_info.size(),
              ticket.session_info.begin());
  return ticket;
}

void LiveFriends::Accept(AcceptedInvite invite) {
  std::lock_guard lock(mutex_);
  accepted_ = std::move(invite);
}

std::optional<AcceptedInvite> LiveFriends::TakeAccepted(uint64_t invitee,
                                                        uint32_t game_title_id,
                                                        uint64_t now) {
  std::lock_guard lock(mutex_);
  const auto pending = accepted_
                           ? PendingAccepted(*accepted_, game_title_id, now)
                           : std::nullopt;
  if (!pending || (*pending && *pending != invitee)) {
    return std::nullopt;
  }
  return std::exchange(accepted_, std::nullopt);
}

std::optional<uint64_t> LiveFriends::PendingAccepted(uint32_t game_title_id,
                                                     uint64_t now) const {
  std::lock_guard lock(mutex_);
  if (!accepted_) {
    return std::nullopt;
  }
  return PendingAccepted(*accepted_, game_title_id, now);
}

std::optional<uint64_t> LiveFriends::PendingAccepted(
    const AcceptedInvite& invite, uint32_t game_title_id, uint64_t now) {
  if (invite.game_title_id != game_title_id || now < invite.time ||
      (now - invite.time) / kMinute > kAcceptedMinutes) {
    return std::nullopt;
  }
  return invite.invitee;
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
