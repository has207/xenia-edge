/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_PACKET_TRANSPORT_H_
#define XENIA_NET_PACKET_TRANSPORT_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "xenia/net/host_interfaces.h"
#include "xenia/net/xnet_secure.h"

namespace xe::net::secure {

struct SessionSlots {
  uint32_t open_public = 0, open_private = 0;
  uint32_t filled_public = 0, filled_private = 0;
  bool operator==(const SessionSlots&) const = default;
};

// A session's settings as names and how their values read.
using ListingAttributes = std::vector<std::pair<std::string, std::string>>;

// A Live session as it's listed beyond the LAN. Anyone can read its slots and
// attributes, only the title's copies its details.
struct SessionListing {
  SessionSlots slots;
  std::vector<uint8_t> details;
  ListingAttributes attributes;
  bool operator==(const SessionListing&) const = default;
};

// Carries this console's Ethernet frames to and from the LAN.
class PacketTransport {
 public:
  virtual ~PacketTransport() = default;
  virtual Mac identity() const = 0;
  virtual uint32_t mtu() const = 0;
  virtual bool healthy() const { return true; }
  // Returns the bytes sent or -1.
  virtual int Send(std::span<const uint8_t> frame) = 0;
  // False on timeout, error or Wake().
  virtual bool Receive(std::vector<uint8_t>& frame, uint32_t timeout_ms) = 0;
  // Ends the Receive waiting on another thread, or the next one if none is.
  // Thread safe.
  virtual void Wake() = 0;
  // Whether |machine| was heard on the LAN, or what stands in for one, rather
  // than only in a Live session over the internet.
  virtual bool OnLan(const Mac& machine) const { return true; }
  // Moves a transport on the host network to another UDP port.
  virtual bool SetPort(uint16_t port) { return false; }
  // A Live session this console takes part in, by its key, whose other
  // members an internet transport reaches.
  virtual void JoinSession(const KeyId& id, const Key& key) {}
  virtual void LeaveSession(const KeyId& id) {}
  // A machine this console tried to connect to in a Live session it takes part
  // in never answered.
  virtual void Unanswered(const KeyId& id) {}
  // Lists a Live session this console hosts beyond the LAN, replacing what it
  // was listed with, until it's unlisted.
  virtual void ListSession(const KeyId& id, const SessionListing& listing) {}
  virtual void UnlistSession(const KeyId& id) {}
  // Runs |done| once with the details of the sessions listed beyond the LAN,
  // before this returns when the transport lists none.
  virtual void SearchSessions(
      std::function<void(std::vector<std::vector<uint8_t>> details)> done) {
    done({});
  }
};

// Host byte order.
struct UdpEndpoint {
  uint32_t address = 0;
  uint16_t port = 0;
};

inline constexpr UdpEndpoint kKaiEngine{0x7F000001, 34523};

// Exchanges frames with an XLink Kai engine over its DDS protocol. Kai drops
// frames whose source MAC is not from a console vendor.
std::unique_ptr<PacketTransport> OpenKaiTransport(const Mac& mac,
                                                  UdpEndpoint engine,
                                                  std::string& error);

// Sends every frame as a UDP datagram to |destinations| and receives on
// |port|, which several instances on one machine can share. Reaches other
// Xenia instances only.
std::unique_ptr<PacketTransport> OpenUdpTunnelTransport(
    const Mac& mac, uint16_t port, std::vector<UdpEndpoint> destinations,
    std::string& error);

// Sends the datagram of each cross-platform frame on the host network from
// |host|'s address, on UDP |port| both ways, and receives the datagrams that
// arrive there as frames.
std::unique_ptr<PacketTransport> OpenHostTransport(const HostInterface& host,
                                                   uint16_t port,
                                                   std::string& error);

}  // namespace xe::net::secure

#endif  // XENIA_NET_PACKET_TRANSPORT_H_
