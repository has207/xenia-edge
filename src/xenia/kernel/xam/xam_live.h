/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XAM_LIVE_H_
#define XENIA_KERNEL_XAM_XAM_LIVE_H_

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/kernel/xam/live_sessions.h"
#include "xenia/net/xnet_secure.h"

namespace xe {
namespace net {
class LiveDirectory;
namespace presence {
struct Answer;
struct Invite;
struct User;
}  // namespace presence
}  // namespace net

namespace kernel {

class KernelState;

namespace xam {

struct JoinTicket;

// X_ONLINE_S_LOGON_CONNECTION_ESTABLISHED and X_ONLINE_S_LOGON_DISCONNECTED.
inline constexpr uint32_t kLogonConnected = 0x001510F0;
inline constexpr uint32_t kLogonDisconnected = 0x001510F1;

// Whether a Live-enabled profile is signed in.
bool LiveProfileSignedIn(KernelState* kernel_state);
// Live is connected while a Live-enabled profile is signed in and the title's
// XNet runs, which carries Live sessions to other instances.
bool LiveConnected(KernelState* kernel_state);
// The logon state the running title is told, kLogonConnected while Live is
// connected. The dashboard is always told it's disconnected since its online
// mode needs Xbox Live's web services.
uint32_t LogonState(KernelState* kernel_state);
// Whether the running title is told Live is connected, without starting its
// XNet as LogonState does.
bool LiveConnectionUp(KernelState* kernel_state);
// Takes the title's XNet online or offline with the profiles signed in and
// tells titles when the Live connection changes.
void UpdateLiveConnection(KernelState* kernel_state);
// An "Xbox Live" toast from any thread, unless the title isn't told about
// Live.
void ShowLiveToast(KernelState* kernel_state, std::string text);
// Logs that the title's Live connection came up or went down, shows it unless
// |show| is false or the title isn't told, and tells the app.
void ReportLiveConnection(KernelState* kernel_state, bool online,
                          bool show = true);

// What Live tells about the user at |user_index| in the sessions they host,
// with their gamertag, and in their searches.
std::vector<SessionAttribute> GamerAttributes(KernelState* kernel_state,
                                              uint32_t user_index,
                                              bool gamertag);

// Where Xenia keeps the files titles keep on Live.
std::filesystem::path StorageFolder(KernelState* kernel_state);
// Whether files that Live had may be downloaded.
bool CanDownload(KernelState* kernel_state);

// The Live sessions on the running title's LAN, served by its XNet from first
// use. Null without an XNet.
std::shared_ptr<net::LiveDirectory> GetLiveDirectory(KernelState* kernel_state);

// XSESSION_INFO.
using SessionInfo = std::array<uint8_t, 0x3C>;

// What a local user's presence is made of while the title runs.
struct LocalPresence {
  // X_CONTEXT_PRESENCE, none until the title sets it, with the rich presence
  // the title words it as and what that reads as now.
  std::optional<uint32_t> mode;
  std::u16string format;
  std::u16string rich_presence;
  // The presence session the user is in, zero for none, with the state bits
  // it gives them and its info sealed as net::presence::User's.
  net::KeyId session{};
  uint32_t state = 0;
  // Whether the user may invite others to it.
  bool invitable = false;
  SessionInfo session_info{};
  std::vector<uint8_t> sealed_info;
  std::vector<uint8_t> title_sealed_info;
  uint32_t filled_slots = 0;
  uint32_t max_slots = 0;
};

// Tells the LAN what each user signed in to Live is doing.
void PublishPresence(KernelState* kernel_state);
// User |user_index| is in the presence session of |info|, which gives them
// the kFriendSessionMask bits |state|, takes their invites while |invitable|
// and has |filled_slots| of |max_slots| taken.
void SetPresenceSession(KernelState* kernel_state, uint32_t user_index,
                        const SessionInfo& info, uint32_t state, bool invitable,
                        uint32_t filled_slots, uint32_t max_slots);
// User |user_index| left presence session |session|, if still in it.
void LeavePresenceSession(KernelState* kernel_state, uint32_t user_index,
                          const net::KeyId& session);
// User |user_index| set X_CONTEXT_PRESENCE to |mode|.
void SetPresenceMode(KernelState* kernel_state, uint32_t user_index,
                     uint32_t mode);
// User |user_index| set context or property |id|, which their rich presence
// may show.
void UpdateRichPresence(KernelState* kernel_state, uint32_t user_index,
                        uint32_t id);
// A user of another console appeared, changed or went offline. They are a
// friend once heard |on_lan|. Bit i of |live_users| is set while local user i
// is signed in to Live, as they are told of a friend's change. Runs on XNet's
// worker.
void UpdateFriend(KernelState* kernel_state, uint32_t live_users,
                  const net::presence::User& user, bool online, bool on_lan);

// A friend's invite or answer arrived. Run on XNet's worker.
void ReceiveFriendInvite(KernelState* kernel_state,
                         const net::presence::Invite& invite);
void ReceiveInviteAnswer(KernelState* kernel_state,
                         const net::presence::Answer& answer);
// The presence session user |user_index| may invite friends to, none when
// they're in none.
std::optional<net::KeyId> InvitingSession(KernelState* kernel_state,
                                          uint32_t user_index);
// Invites the friends |xuids| to the presence session user |user_index| is
// in, or to none.
void SendInvites(KernelState* kernel_state, uint32_t user_index,
                 std::span<const uint64_t> xuids, std::u16string_view text);
// User |user_index| answered |inviter|'s invite. An accepted one waits for
// the title it's for. False when there's no invite.
bool AnswerInvite(KernelState* kernel_state, uint32_t user_index,
                  uint64_t inviter, bool accepted);
// User |user_index| joins the session of |friend_xuid| as if invited. False
// when it can't be joined.
bool JoinFriend(KernelState* kernel_state, uint32_t user_index,
                uint64_t friend_xuid);
// The first local user signed in to Live, now or when the title starts,
// accepts an invite to |ticket|'s session.
void AcceptJoin(KernelState* kernel_state, const JoinTicket& ticket);

// XINVITE_INFO.
using InviteInfo = std::array<uint8_t, 0x54>;
// What user |user_index| accepted for the running title, given out once.
std::optional<InviteInfo> TakeAcceptedInvite(KernelState* kernel_state,
                                             uint32_t user_index);
// The user whose accepted invite the running title has yet to read.
std::optional<uint32_t> PendingInviteUser(KernelState* kernel_state);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_XAM_LIVE_H_
