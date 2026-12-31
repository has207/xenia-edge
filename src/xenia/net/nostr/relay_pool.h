/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_NOSTR_RELAY_POOL_H_
#define XENIA_NET_NOSTR_RELAY_POOL_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/net/nostr/event.h"

namespace xe::net::nostr {

// The entries of a list setting, separated by commas.
std::vector<std::string> SplitRelayList(std::string_view text);

// Connections to a set of relays, kept open on a thread of the pool's own.
// Subscriptions go to every relay, again after each reconnect and a while after
// a relay closes them, and every verified event that matches one reaches its
// handler once.
class RelayPool {
 public:
  struct Timing {
    std::chrono::milliseconds connect_timeout{15000};
    std::chrono::milliseconds first_retry{2000};
    std::chrono::milliseconds max_retry{300000};
    std::chrono::milliseconds ping_interval{30000};
    // A relay silent for this long is reconnected.
    std::chrono::milliseconds idle_timeout{90000};
  };

  // All run on the pool's thread.
  struct Handlers {
    std::function<void(const Event& event)> event;
    // |relay| sent |event|, whether others did too or not. It isn't
    // verified, and this must not unsubscribe.
    std::function<void(std::string_view relay, const Event& event)> sent;
    // |relay| has sent everything it stored that matches.
    std::function<void(std::string_view relay)> end_of_stored;
    // |relay| closed the subscription, maybe without sending anything.
    std::function<void(std::string_view relay)> closed;
  };

  using SubscriptionId = uint64_t;

  // Relays whose URL doesn't parse are logged and left out.
  explicit RelayPool(const std::vector<std::string>& relays);
  RelayPool(const std::vector<std::string>& relays, Timing timing);
  ~RelayPool();

  SubscriptionId Subscribe(std::vector<Filter> filters, Handlers handlers);
  // Waits for a handler that is running so it must not be called holding a
  // lock the handlers take. No handler runs once it returns.
  void Unsubscribe(SubscriptionId id);
  // Goes to each relay now, or when it connects if that is within a minute.
  void Publish(const Event& event);
  // Waits until each relay with an open connection has answered every event
  // published to it, at most |timeout|. Not on the pool's thread.
  void Flush(std::chrono::milliseconds timeout);
  // Relays with an open connection.
  size_t connected() const;
  // Relays with an open connection and those that may get one soon, which
  // leaves out the ones that the last attempt to connect to failed.
  size_t reachable() const;
  // How far this machine's clock was ahead of the relays' as they connected,
  // negative when behind. Going by the relay it's closest to, so one relay
  // with a wrong clock doesn't matter. None until two relays told the time.
  std::optional<std::chrono::seconds> clock_offset() const;

 private:
  class Relay;
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace xe::net::nostr

#endif  // XENIA_NET_NOSTR_RELAY_POOL_H_
