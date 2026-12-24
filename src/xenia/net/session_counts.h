/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_SESSION_COUNTS_H_
#define XENIA_NET_SESSION_COUNTS_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace xe::net {

// The Live sessions listed on Nostr relays now, and the players seen on title
// servers, counted by title from what anyone can read of their listings and
// posts. Every title's are counted, whoever has it. It connects to the relays
// when made.
class SessionCounts {
 public:
  struct Title {
    // A title server counts as one, of everyone seen on it.
    uint32_t sessions = 0;
    // The filled slots of each host's fullest session, or those seen on the
    // title server when more.
    uint32_t players = 0;
    uint32_t open_public_slots = 0;
    bool operator==(const Title&) const = default;
  };
  // By title ID, only titles with sessions.
  using Counts = std::map<uint32_t, Title>;

  struct Config {
    // Nostr relay URLs.
    std::vector<std::string> relays;
    // Listings older than this don't count.
    std::chrono::seconds freshness{90};
    // Changes are reported at most this often.
    std::chrono::milliseconds interval{1000};
  };

  // |changed| runs on a thread of the counts' own each time they change.
  SessionCounts(Config config,
                std::function<void(const Counts& counts)> changed);
  // No |changed| runs once it returns.
  ~SessionCounts();

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace xe::net

#endif  // XENIA_NET_SESSION_COUNTS_H_
