/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_INTERNET_TRANSPORT_H_
#define XENIA_NET_INTERNET_TRANSPORT_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "xenia/net/live_room.h"
#include "xenia/net/packet_transport.h"
#include "xenia/net/session_listings.h"

namespace xe::net {

namespace nostr {
class RelayPool;
}  // namespace nostr

struct InternetConfig {
  // Nostr relay URLs.
  std::vector<std::string> relays;
  // Tell what NAT this machine is behind. The room's own STUN server is
  // separate.
  std::vector<StunServer> stun_servers;
  LiveRoom::Config room;
  // The secret of a room to join from the start for testing, empty for none.
  std::vector<uint8_t> test_room;
  // Sessions are listed only with the title's secret.
  SessionListings::Config listings;
  // Has the router forward the rooms' ports with UPnP.
  bool upnp = false;
  // On the transport's thread when the relays can first be reached, and again
  // once they can after the warning that none could.
  std::function<void()> relays_reached;
  // On the transport's thread with a line telling the player what gets in the
  // way of playing online. The same line comes at most every few minutes.
  std::function<void(std::string text)> warned;
};

// Puts the Xenia instances in this console's Live sessions on |lan| as if
// they were on it too, through a room for each session. Broadcasts go to the
// LAN and every instance in the rooms. Other frames go to wherever their
// destination was last heard from. Sessions are listed on the relays.
std::unique_ptr<secure::PacketTransport> OpenInternetTransport(
    std::unique_ptr<secure::PacketTransport> lan, InternetConfig config);

// The relays an internet transport reaches, made on first use and kept for
// whatever still holds them once it's gone. Null for any other transport.
std::shared_ptr<nostr::RelayPool> InternetRelays(
    const secure::PacketTransport& transport);

// Has every internet transport leave its rooms and close its listings, as
// destroying it would, for an exit that skips destructors. Waits at most
// |timeout| for the relays to take that. The transports go on working but
// join and list nothing more.
void LeaveInternet(std::chrono::milliseconds timeout);

}  // namespace xe::net

#endif  // XENIA_NET_INTERNET_TRANSPORT_H_
