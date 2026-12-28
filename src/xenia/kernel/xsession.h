/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XSESSION_H_
#define XENIA_KERNEL_XSESSION_H_

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "xenia/kernel/xam/leaderboards.h"
#include "xenia/kernel/xam/live_sessions.h"
#include "xenia/kernel/xobject.h"
#include "xenia/net/xnet_secure.h"

namespace xe {
namespace net {
class LiveDirectory;
class XNet;
}  // namespace net

namespace kernel {
namespace xam {
struct PresenceSession;
}  // namespace xam

enum SessionFlags {
  HOST = 0x01,
  PRESENCE = 0x02,
  STATS = 0x04,
  MATCHMAKING = 0x08,
  ARBITRATION = 0x10,
  PEER_NETWORK = 0x20,
  SOCIAL_MATCHMAKING_ALLOWED = 0x80,
  INVITES_DISABLED = 0x0100,
  JOIN_VIA_PRESENCE_DISABLED = 0x0200,
  JOIN_IN_PROGRESS_DISABLED = 0x0400,
  JOIN_VIA_PRESENCE_FRIENDS_ONLY = 0x0800,
  UNKNOWN = 0x1000,  // 4156091D and 5841128F sets this flag?

  SINGLEPLAYER_WITH_STATS = PRESENCE | STATS | INVITES_DISABLED |
                            JOIN_VIA_PRESENCE_DISABLED |
                            JOIN_IN_PROGRESS_DISABLED,

  LIVE_MULTIPLAYER_STANDARD = PRESENCE | STATS | MATCHMAKING | PEER_NETWORK,
  LIVE_MULTIPLAYER_RANKED = LIVE_MULTIPLAYER_STANDARD | ARBITRATION,
  SYSTEMLINK = PEER_NETWORK,
  GROUP_LOBBY = PRESENCE | PEER_NETWORK,
  GROUP_GAME = STATS | MATCHMAKING | PEER_NETWORK,

  // HELPERS
  SYSTEMLINK_FEATURES = HOST | SYSTEMLINK,
};

struct XSESSION_INFO {
  net::KeyId session_id;
  net::secure::Address host_address;
  net::Key key_exchange_key;
};
static_assert_size(XSESSION_INFO, 0x3C);

class XSession : public XObject {
 public:
  static const Type kObjectType = Type::Session;

  explicit XSession(KernelState* kernel_state);
  ~XSession() override;

  X_STATUS Initialize();

  // The session whose guest body is at |guest_ptr|.
  static object_ref<XSession> FromGuest(KernelState* kernel_state,
                                        uint32_t guest_ptr);

  // A host gets a new key and its own XNADDR in the session info. A peer
  // network session keeps the key registered until DeleteSession, even after
  // its handle closes. Instances on the LAN find the presence and
  // matchmaking sessions a Live user hosts until DeleteSession or the handle
  // closes.
  X_RESULT Create(uint32_t flags, uint32_t user_index,
                  uint32_t max_public_slots, uint32_t max_private_slots,
                  uint32_t session_info_ptr, uint32_t nonce_ptr);
  X_RESULT DeleteSession();
  // Local users join and leave by index, remote ones by XUID.
  void Join(uint32_t count, uint32_t xuids_ptr, uint32_t user_indices_ptr,
            uint32_t private_slots_ptr);
  void Leave(uint32_t count, uint32_t xuids_ptr, uint32_t user_indices_ptr);
  // XSessionGetInvitationData: the info of the presence session local user
  // |user_index| is in, which friends may have to be told they can't join.
  static X_RESULT GetInvitationData(KernelState* kernel_state,
                                    uint32_t user_index, uint32_t info_ptr);
  // Local user |user_index| sets context or property |id|. Listings carry
  // their host's matchmaking contexts and properties. The sessions the user
  // hosts are listed again when |id| is one of them.
  static void SettingChanged(KernelState* kernel_state, uint32_t user_index,
                             uint32_t id);
  // XSessionArbitrationRegister, which moves the session to registration
  // before it starts. Instances can't arbitrate a session between them, so
  // one with XSESSION_CREATE_USES_ARBITRATION fails.
  X_RESULT RegisterArbitration();
  void Start();
  void End();
  // XSessionMigrateHost: local user |user_index| hosts the session anew and
  // gets its info to pass on, or for no user the info passed on is taken.
  // Connections carry on under the new key.
  X_RESULT MigrateHost(uint32_t user_index, uint32_t info_ptr);
  // XSessionWriteStats of |view_count| XSESSION_VIEW_PROPERTIES for |xuid|, or
  // for 0 the skills of every member, which go nowhere. Leaderboards get them
  // with the next flush.
  X_RESULT WriteStats(uint64_t xuid, uint32_t view_count, uint32_t views_ptr);
  // XSessionFlushStats, which XSessionEnd does too.
  X_RESULT FlushStats();
  X_RESULT Modify(uint32_t flags, uint32_t max_public_slots,
                  uint32_t max_private_slots);
  // Fills XSESSION_LOCAL_DETAILS and as many members as fit in the buffer.
  X_RESULT GetDetails(uint32_t size_ptr, uint32_t details_ptr);

 private:
  enum State : uint32_t {
    kLobby = 0,
    kRegistration = 1,
    kInGame = 2,
    kReporting = 3,
    kDeleted = 4,
  };

  struct Member {
    uint64_t xuid = 0;
    uint32_t user_index = 0;
    bool private_slot = false;
  };

  // What titles wrote to views, by the member's XUID and the view.
  using ViewStats = std::map<uint64_t, std::map<uint32_t, xam::WrittenStats>>;

  // Adds |stats| to the leaderboards. Not under mutex_.
  void PublishStats(const ViewStats& stats);
  // A context of the user who created the session, 0 when unset.
  uint32_t CreatorContext(uint32_t id) const;
  // The rest expect mutex_ held.
  // Public and private slots the members take.
  std::pair<uint32_t, uint32_t> UsedSlots() const;
  // Public and private slots others may still join.
  std::pair<uint32_t, uint32_t> OpenSlots() const;
  xam::SessionDescription Describe() const;
  xam::PresenceSession DescribePresence() const;
  // Lists the session as it is now, if it is listed.
  void UpdateListing();
  void Withdraw();
  // Tells friends what the local members of a presence session do in it.
  void UpdatePresence();

  std::weak_ptr<net::XNet> xnet_;
  std::optional<net::KeyId> registered_key_;
  std::weak_ptr<net::LiveDirectory> directory_;

  // Requests for one session can arrive on several threads.
  std::mutex mutex_;
  uint32_t flags_ = 0;
  uint32_t user_index_ = XUserIndexNone;
  uint32_t max_public_slots_ = 0;
  uint32_t max_private_slots_ = 0;
  uint32_t game_type_ = 0;
  uint32_t game_mode_ = 0;
  State state_ = kLobby;
  uint64_t nonce_ = 0;
  XSESSION_INFO info_{};
  std::vector<Member> members_;
  bool listed_ = false;
  // Not flushed yet.
  ViewStats stats_;
  // Local users whose presence the session sets.
  std::vector<uint32_t> presence_users_;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XSESSION_H_
