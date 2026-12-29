/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_XAM_XNET_H_
#define XENIA_KERNEL_XAM_XAM_XNET_H_

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/kernel/xam/leaderboards.h"
#include "xenia/kernel/xobject.h"
#include "xenia/net/leaderboard_store.h"
#include "xenia/net/xnet.h"

namespace xe {
namespace kernel {

class KernelState;
class XHostThread;

namespace xam {

class UserProfile;

// Whether XNet is on, which is also whether the console has a network
// link.
bool XNetEnabled();

// Whether the running title has cross-platform System Link.
bool CrossPlatformTitle(KernelState* kernel_state);
// Whether the running title uses cross-platform System Link.
bool CrossPlatformSystemLink(KernelState* kernel_state);

// Starts XNet for the running title over the configured transport, on
// UDP |port| for cross-platform System Link. Null when it is off or cannot
// start.
std::unique_ptr<net::XNet> CreateXNet(KernelState* kernel_state, uint16_t port);

// The running title's XNet, started on first use. Null when it is off
// or could not start, then the title gets no network at all.
std::shared_ptr<net::XNet> GetXNet(KernelState* kernel_state);

// Opens the running title's leaderboards on the relays |xnet| reaches, if any.
// Null without the title's LAN key.
std::shared_ptr<net::LeaderboardStore> CreateLeaderboards(
    KernelState* kernel_state, const net::XNet& xnet);
// The running title's leaderboards, opened on first use. Null without them,
// then nobody is ranked.
std::shared_ptr<net::LeaderboardStore> GetLeaderboards(
    KernelState* kernel_state);
// The leaderboards a title reads for title |title_id|, 0 for its own. Null when
// those aren't open here or Live isn't connected.
std::shared_ptr<net::LeaderboardStore> GetReadableLeaderboards(
    KernelState* kernel_state, uint32_t title_id);
// Reads |view_ids| of the running title from |store|, which takes a second or
// more. |done| gets their boards in the same order, on the store's thread.
void ReadLeaderboards(KernelState* kernel_state, net::LeaderboardStore& store,
                      const std::vector<uint32_t>& view_ids,
                      std::function<void(std::vector<StatsBoard> boards)> done);
// Who |profile| is to the leaderboards.
std::string LeaderboardPlayer(const UserProfile& profile);
// Everyone signed in to Live here.
std::vector<std::string> LeaderboardPlayers(KernelState* kernel_state);
// Where the running title's records of |player| are kept, in their profile.
std::filesystem::path LeaderboardFile(KernelState* kernel_state,
                                      std::string_view player);

// XTitleServerCreateEnumerator opens an XLIVEBASE enumerator with this
// message.
inline constexpr uint32_t kTitleServerEnumerateMessage = 0x58039;
// That enumerator, which lists the servers network_title_servers names.
X_STATUS CreateTitleServerEnumerator(KernelState* kernel_state,
                                     uint32_t user_index, uint32_t item_count,
                                     uint32_t flags, uint32_t extra_size,
                                     uint32_t& handle);

// A title server: its IPv4 in host order and its info.
struct ListedTitleServer {
  uint32_t address = 0;
  std::string info;
};
// The servers listed in network_title_servers, or else the one Xenia serves the
// title, if any.
std::vector<ListedTitleServer> ListTitleServers(KernelState* kernel_state);

// Hands a title with its own network stack, such as the original Xbox
// emulator, the raw Ethernet frames that arrive on the LAN.
class EthernetIntercept {
 public:
  explicit EthernetIntercept(KernelState* kernel_state);
  ~EthernetIntercept();

  // XnpEthernetInterceptSetCallbacks: |receive| gets |context| and each frame
  // that arrives on |xnet|, at DISPATCH_LEVEL as xam calls it. 0 removes the
  // callback of |caller|. Returns a Winsock error.
  uint32_t SetCallbacks(net::XNet& xnet, uint32_t caller, uint32_t receive,
                        uint32_t context);

 private:
  struct Queue;

  bool Start();
  // |queue| is a reference since a fiber's stack is freed without unwinding.
  static void Deliver(KernelState* kernel_state, Queue& queue, uint32_t buffer);

  KernelState* kernel_state_;
  std::shared_ptr<Queue> queue_;
  object_ref<XHostThread> thread_;
  // Guest memory the frame is in while |receive| runs.
  uint32_t buffer_ = 0;
};

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_XAM_XNET_H_
