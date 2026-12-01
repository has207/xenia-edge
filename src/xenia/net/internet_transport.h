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

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "xenia/net/live_room.h"
#include "xenia/net/packet_transport.h"

namespace xe::net {

struct InternetConfig {
  // Nostr relay URLs.
  std::vector<std::string> relays;
  LiveRoom::Config room;
};

// Puts the Xenia instances in the room |secret| names on |lan| as if they
// were on it too. Broadcasts go to the LAN and every instance in the room
// and other frames to wherever their destination was last heard from.
std::unique_ptr<secure::PacketTransport> OpenInternetTransport(
    std::unique_ptr<secure::PacketTransport> lan,
    std::span<const uint8_t> secret, InternetConfig config);

}  // namespace xe::net

#endif  // XENIA_NET_INTERNET_TRANSPORT_H_
