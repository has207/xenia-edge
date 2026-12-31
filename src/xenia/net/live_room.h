/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_LIVE_ROOM_H_
#define XENIA_NET_LIVE_ROOM_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/net/nat_probe.h"

namespace xe::net {

namespace nostr {
class RelayPool;
}  // namespace nostr

// The Xenia instances that share a secret, which find each other through Nostr
// relays and connect peer to peer with ICE. Every member connects to every
// other one and what they say on the relays only members can read.
class LiveRoom {
 public:
  using PeerId = uint64_t;

  struct Config {
    // This instance in the room, the same in every room it joins so peers can
    // tell it apart from another instance. Zero picks one at random.
    PeerId id = 0;
    // Without one, peers only reach each other on the same network.
    std::string stun_host;
    uint16_t stun_port = 3478;
    std::chrono::milliseconds hello_interval{30000};
    // A peer that hasn't connected by then is dropped until it says hello
    // again.
    std::chrono::milliseconds connect_timeout{30000};
    // Has what peers sent to be confirmed wait a moment for what they sent
    // before it.
    bool ordered = false;
  };

  struct Handlers {
    // On libjuice's thread, or the room's for what waited.
    std::function<void(PeerId peer, std::span<const uint8_t> data)> received;
    // The rest on the room's thread.
    std::function<void(PeerId peer)> connected;
    std::function<void(PeerId peer)> gone;
    // The room's port was taken and it moved to another.
    std::function<void(uint16_t from, uint16_t to)> moved;
    // |peer| couldn't connect or lost the connection, |reason| tells the player
    // in one line. From the destructor too, on the thread it runs on.
    std::function<void(PeerId peer, std::string_view reason)> failed;
  };

  LiveRoom(nostr::RelayPool& relays, std::span<const uint8_t> secret,
           Config config, Handlers handlers);
  ~LiveRoom();

  PeerId id() const;
  // The UDP port the room's connections share. Each room has its own so a
  // machine in two rooms with another reaches it on two sockets.
  uint16_t port() const;
  // Offers peers |address|:|port| too, where the internet reaches port(), such
  // as a router's mapping, from the next connection on.
  void SetForwarded(std::string address, uint16_t port);
  // Tells peers what NAT this machine is behind, which tells either side why
  // they don't connect.
  void SetNat(NatType nat);
  // False unless |peer| is connected. With |confirm| it's sent again until the
  // peer confirms it, which older versions of Xenia don't.
  bool Send(PeerId peer, std::span<const uint8_t> data, bool confirm = false);
  void SendAll(std::span<const uint8_t> data);
  std::vector<PeerId> connected() const;
  // Whether no other member was heard or all of them left, none of which
  // |failed| told of.
  bool alone() const;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

// |description| with a candidate for |address|:|port| added, which a router
// forwards to the port the description's host candidates are on.
std::string AddForwardedCandidate(std::string_view description,
                                  std::string_view address, uint16_t port);

}  // namespace xe::net

#endif  // XENIA_NET_LIVE_ROOM_H_
