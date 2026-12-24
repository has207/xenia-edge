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

#include <memory>
#include <string>
#include <vector>

#include "xenia/kernel/xobject.h"
#include "xenia/net/xnet.h"

namespace xe {
namespace kernel {

class KernelState;
class XHostThread;

namespace xam {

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
