/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_NAT_PROBE_H_
#define XENIA_NET_NAT_PROBE_H_

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace xe::net {

// How the network this machine is on maps its UDP traffic to the internet,
// as STUN servers see it.
enum class NatType {
  // Too few servers answered to tell.
  kUnknown,
  // No server answered, which a firewall blocking UDP would also do.
  kNoUdp,
  // The servers see one of this machine's own addresses.
  kOpen,
  // One internet address and port for every destination, which peers can
  // aim at.
  kCone,
  // An internet port for each destination, which peers can't predict.
  kSymmetric,
};

// As peers hear of it, empty for kUnknown.
std::string_view NatName(NatType type);
NatType ParseNat(std::string_view name);

struct StunServer {
  std::string host;
  uint16_t port = 3478;
};

// Asks the first two of |servers| that answer how they see one UDP socket of
// this machine, |local| being its IPv4 addresses in host byte order. Blocks for
// a few seconds at most.
NatType ProbeNat(std::span<const StunServer> servers,
                 std::span<const uint32_t> local);

// STUN binding requests, RFC 8489.
namespace stun {

using Transaction = std::array<uint8_t, 12>;

// An IPv4 address and port, host byte order.
struct Mapped {
  uint32_t address = 0;
  uint16_t port = 0;
  bool operator==(const Mapped&) const = default;
};

std::array<uint8_t, 20> BindingRequest(const Transaction& transaction);
// The address a success response to |transaction| reports.
std::optional<Mapped> ParseBindingResponse(std::span<const uint8_t> message,
                                           const Transaction& transaction);

}  // namespace stun

}  // namespace xe::net

#endif  // XENIA_NET_NAT_PROBE_H_
