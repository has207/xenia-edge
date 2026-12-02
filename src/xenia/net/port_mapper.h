/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_PORT_MAPPER_H_
#define XENIA_NET_PORT_MAPPER_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace xe::net {

// Has the router forward UDP ports from the internet to this machine, with
// UPnP. Its own thread finds the router and asks it, so no call waits on the
// network. Methods are thread safe.
class PortMapper {
 public:
  // Where the internet reaches a port.
  struct Mapping {
    // IPv4.
    std::string address;
    uint16_t port = 0;
  };
  // On the mapper's thread. No mapping when the router won't forward the
  // port.
  using Mapped =
      std::function<void(uint16_t port, std::optional<Mapping> mapping)>;

  PortMapper();
  // Removes its mappings.
  ~PortMapper();

  void Map(uint16_t port, Mapped mapped);
  void Unmap(uint16_t port);
  // Removes every mapping, waiting at most |timeout|. For an exit that skips
  // the destructor.
  void UnmapAll(std::chrono::milliseconds timeout);

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace xe::net

#endif  // XENIA_NET_PORT_MAPPER_H_
