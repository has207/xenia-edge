/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_SESSION_LISTINGS_H_
#define XENIA_NET_SESSION_LISTINGS_H_

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "xenia/net/packet_transport.h"

namespace xe::net {

namespace nostr {
class RelayPool;
}  // namespace nostr

// The Live sessions of one title that its instances list on Nostr relays for
// instances elsewhere to find. Methods are thread safe.
class SessionListings {
 public:
  struct Config {
    uint32_t title_id = 0;
    // What every copy of the title has, such as its LAN key, which seals the
    // details of its listings.
    std::vector<uint8_t> title_secret;
    // Listings are published again this often to show they're current.
    std::chrono::seconds refresh{60};
    // Searches skip listings older than this.
    std::chrono::seconds freshness{90};
    // A changed listing waits this long after it was last published.
    std::chrono::milliseconds republish_delay{5000};
    // A search ends once every connected relay has sent what it stored but
    // not before |min_search|, or at |max_search|.
    std::chrono::milliseconds min_search{1000};
    std::chrono::milliseconds max_search{3000};
  };

  using Details = std::vector<std::vector<uint8_t>>;

  SessionListings(nostr::RelayPool& relays, Config config);
  // Closes the listings it published and ends the searches under way with
  // nothing found.
  ~SessionListings();

  void List(const KeyId& id, const secure::SessionListing& listing);
  void Unlist(const KeyId& id);
  // |done| runs once with the details of the title's current listings, on the
  // thread calling Tick or the destructor.
  void Search(std::function<void(Details details)> done);
  // Publishes the listings that are due and ends the searches that are done.
  void Tick();

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace xe::net

#endif  // XENIA_NET_SESSION_LISTINGS_H_
