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
#include <optional>
#include <string>
#include <vector>

#include "xenia/net/packet_transport.h"

namespace xe::net {

namespace nostr {
class RelayPool;
struct Event;
}  // namespace nostr

// Addressable, NIP-01's 30000-39999, so relays keep only a session's newest
// listing.
inline constexpr uint32_t kSessionListingKind = 35360;

// What anyone can read of a session's listing.
struct ListingSummary {
  // Names the session among its publisher's listings.
  std::string session;
  uint32_t title_id = 0;
  // None once the session closed.
  std::optional<secure::SessionSlots> slots;
};

// Null unless |event| is a well-formed listing.
std::optional<ListingSummary> ReadListingSummary(const nostr::Event& event);

// The Live sessions of one title that its instances list on Nostr relays for
// instances elsewhere to find. Methods are thread safe.
class SessionListings {
 public:
  struct Config {
    uint32_t title_id = 0;
    // Which of the title's versions runs, which anyone can read in listings.
    std::string title_version;
    // What copies of the title share, such as its LAN key, which seals the
    // details of its listings. Its title ID seals them too, as editions of a
    // title may have LAN keys of their own.
    std::vector<uint8_t> title_secret;
    // Listings are published again this often to show they're current.
    std::chrono::seconds refresh{60};
    // Searches skip listings older than this.
    std::chrono::seconds freshness{90};
    // A changed listing waits this long after it was last published.
    std::chrono::milliseconds republish_delay{5000};
    // The first search ends once every connected relay has sent what it
    // stored but not before |min_search|, or at |max_search|.
    std::chrono::milliseconds min_search{1000};
    std::chrono::milliseconds max_search{3000};
  };

  using Details = std::vector<std::vector<uint8_t>>;

  SessionListings(nostr::RelayPool& relays, Config config);
  // Closes the listings it published and its subscription, and ends the
  // searches under way with nothing found.
  ~SessionListings();

  void List(const KeyId& id, const secure::SessionListing& listing);
  void Unlist(const KeyId& id);
  // |done| runs once with the details of the title's current listings, on the
  // thread calling Tick or the destructor. The first search subscribes to the
  // title's listings, which relays then keep sending so later ones end on the
  // next Tick.
  void Search(std::function<void(Details details)> done);
  // Which of the title's versions the host of |id| runs, empty unless searches
  // have found the session.
  std::string HostVersion(const KeyId& id) const;
  // Publishes the listings that are due and ends the searches that are done.
  void Tick();

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace xe::net

#endif  // XENIA_NET_SESSION_LISTINGS_H_
