/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_LIVE_FRIENDS_H_
#define XENIA_KERNEL_XAM_LIVE_FRIENDS_H_

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/net/live_presence.h"

namespace xe {
namespace kernel {
namespace xam {

// XONLINE_FRIENDSTATE_FLAG_* bits of a friend's state.
inline constexpr uint32_t kFriendOnline = 0x00000001;
inline constexpr uint32_t kFriendPlaying = 0x00000002;
inline constexpr uint32_t kFriendCloaked = 0x00000004;
inline constexpr uint32_t kFriendJoinable = 0x00000010;
inline constexpr uint32_t kFriendJoinableFriendsOnly = 0x00000100;
inline constexpr uint32_t kFriendSentInvite = 0x04000000;
inline constexpr uint32_t kFriendReceivedInvite = 0x08000000;
inline constexpr uint32_t kFriendInviteAccepted = 0x10000000;
inline constexpr uint32_t kFriendInviteRejected = 0x20000000;
inline constexpr uint32_t kFriendSentRequest = 0x40000000;
inline constexpr uint32_t kFriendReceivedRequest = 0x80000000;
// What a presence session sets of its local members' state.
inline constexpr uint32_t kFriendSessionMask =
    kFriendPlaying | kFriendJoinable | kFriendJoinableFriendsOnly;
// Invites and friend requests, which presence leaves alone.
inline constexpr uint32_t kFriendRequestMask = 0xFC000000;

inline constexpr size_t kFriendsLimit = 100;
// X_ONLINE_FRIEND and X_ONLINE_PRESENCE.
inline constexpr size_t kOnlineFriendSize = 0xC4;
inline constexpr size_t kOnlinePresenceSize = 0xA4;

// A session with XSESSION_CREATE_USES_PRESENCE as its local members are in.
struct PresenceSession {
  uint32_t flags = 0;
  bool in_progress = false;
  bool deleted = false;
  uint32_t max_public_slots = 0;
  uint32_t filled_public_slots = 0;
  uint32_t max_private_slots = 0;
  uint32_t filled_private_slots = 0;
  // X_CONTEXT_GAME_TYPE, 0 for ranked.
  uint32_t game_type = 0;
};
// Its kFriendSessionMask bits, which say whether friends may join it.
uint32_t SessionPresenceState(const PresenceSession& session);
// Zero when its local members may invite others, else why they can't.
uint32_t SessionInviteError(const PresenceSession& session);

struct LiveFriend {
  uint64_t xuid = 0;
  std::string gamertag;
  uint32_t state = 0;
  net::KeyId session{};
  uint32_t title_id = 0;
  // As net::presence::User's.
  uint32_t game_title_id = 0;
  // FILETIME of the last change of state, title or session.
  uint64_t user_time = 0;
  net::KeyId invite_session{};
  uint64_t invite_time = 0;
  std::u16string rich_presence;
  // The session to join, sealed for every edition of the friend's title or,
  // from consoles that don't send that, for their own.
  std::vector<uint8_t> session_info;
  // What came with the friend's invite, sealed the same way.
  uint32_t invite_title_id = 0;
  uint32_t invite_game_title_id = 0;
  std::vector<uint8_t> invite_session_info;
  std::u16string invite_text;
  // Offline only because this console stopped hearing the LAN.
  bool unheard = false;
  // Heard on the LAN this run. Anyone else was only met in an internet session.
  bool is_friend = false;
  bool operator==(const LiveFriend&) const = default;

  // Whether the Friends page has them, which is where the invite of anyone
  // still heard is answered.
  bool listed() const {
    return is_friend || (state & kFriendReceivedInvite && !unheard);
  }
};

// An invite a local user accepted, or a friend's session they chose to join,
// which the title it's for reads once.
struct AcceptedInvite {
  // Zero for whoever is first signed in to Live when the title reads it.
  uint64_t invitee = 0;
  uint64_t inviter = 0;
  // The title reads |title_id| and the game it runs takes the invite.
  uint32_t title_id = 0;
  uint32_t game_title_id = 0;
  // Sealed as LiveFriend's unless |open|.
  std::vector<uint8_t> session_info;
  bool from_game_invite = false;
  // FILETIME of the accept.
  uint64_t time = 0;
  bool open = false;
  bool operator==(const AcceptedInvite&) const = default;
};

// A Live session to join from another network, as text that fits a Discord
// join secret.
struct JoinTicket {
  uint32_t title_id = 0;
  // The game to run, as net::presence::User's.
  uint32_t game_title_id = 0;
  // The online XUID of the user who hands it out.
  uint64_t host = 0;
  // XSESSION_INFO.
  std::array<uint8_t, 0x3C> session_info{};
  bool operator==(const JoinTicket&) const = default;
};

std::string EncodeJoinTicket(const JoinTicket& ticket);
std::optional<JoinTicket> DecodeJoinTicket(std::string_view text);

// The Live session a local user is in as a party others see, which friends
// on other networks may join while |joinable|.
struct LiveParty {
  JoinTicket ticket;
  uint32_t filled_slots = 0;
  uint32_t max_slots = 0;
  bool joinable = false;
  bool operator==(const LiveParty&) const = default;
};

// The users of other consoles heard this run. Every local user counts those
// heard on the LAN as friends. Thread safe.
class LiveFriends {
 public:
  // What an update means to local users, nothing unless it's of a friend.
  struct Change {
    // Became a friend.
    bool added = false;
    bool changed = false;
    // Online after being offline, or added, but not after this console only
    // stopped hearing them.
    bool came_online = false;
  };

  // A user of another console appeared, changed or went offline at |now|, a
  // FILETIME. Offline friends stay listed. Invites between them and local
  // users end once they're in one of |own_sessions|, those local users are
  // in. Being heard |on_lan| once makes a friend for the rest of the run.
  Change Update(const net::presence::User& user, bool online, uint64_t now,
                std::span<const net::KeyId> own_sessions = {},
                bool on_lan = true);
  // Everyone went offline at |now|. Whether anyone was online.
  bool SetAllOffline(uint64_t now);
  // Whether |xuid| is a friend.
  bool Contains(uint64_t xuid) const;
  // How many the Friends page has online.
  size_t OnlineCount() const;
  // A friend or anyone else heard.
  std::optional<LiveFriend> Find(uint64_t xuid) const;
  // At most kFriendsLimit friends, in the order titles get them while
  // |title_id| runs.
  std::vector<LiveFriend> List(uint32_t title_id) const;
  // Everyone heard, in the same order.
  std::vector<LiveFriend> Everyone(uint32_t title_id) const;

  // A friend's invite arrived at |now|.
  void ReceiveInvite(const net::presence::Invite& invite, uint64_t now);
  // A local user invited |xuid|.
  void SentInvite(uint64_t xuid);
  // A friend answered an invite a local user sent.
  void ReceiveAnswer(const net::presence::Answer& answer);
  // A local user answered |inviter|'s invite, which this returns with the
  // friend. None when there's no invite from them.
  std::optional<LiveFriend> AnswerInvite(uint64_t inviter, bool accepted);

  // Keeps what a local user accepted in place of what was there.
  void Accept(AcceptedInvite invite);
  // The invite |invitee| accepted for |game_title_id| at most 15 minutes
  // before |now|, or one for anyone, which goes out once.
  std::optional<AcceptedInvite> TakeAccepted(uint64_t invitee,
                                             uint32_t game_title_id,
                                             uint64_t now);
  // The invitee of such an invite not taken yet, zero for anyone.
  std::optional<uint64_t> PendingAccepted(uint32_t game_title_id,
                                          uint64_t now) const;

 private:
  static std::optional<uint64_t> PendingAccepted(const AcceptedInvite& invite,
                                                 uint32_t game_title_id,
                                                 uint64_t now);

  mutable std::mutex mutex_;
  std::map<uint64_t, LiveFriend> friends_;
  std::optional<AcceptedInvite> accepted_;
};

// What titles read of a friend.
void WriteOnlineFriend(const LiveFriend& entry, std::span<uint8_t> out);
void WriteOnlinePresence(const LiveFriend& entry, std::span<uint8_t> out);

// A rich presence string from a title's format, which names contexts as
// {c<decimal id>} and properties as {p0x<hex id>}. Fields that render empty
// are dropped. At most net::presence::kRichPresenceLimit units.
std::u16string RenderRichPresence(
    std::u16string_view format,
    const std::function<std::u16string(uint32_t id)>& context,
    const std::function<std::u16string(uint32_t id)>& property);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_LIVE_FRIENDS_H_
