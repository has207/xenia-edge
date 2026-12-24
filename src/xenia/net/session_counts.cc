/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/session_counts.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

#include "xenia/base/threading.h"
#include "xenia/net/nostr/event.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/session_listings.h"
#include "xenia/net/title_servers/relay_store.h"

namespace xe::net {
namespace {

// Listings dated further ahead don't count.
constexpr int64_t kAheadSeconds = 60;
// Listings beyond this many are left out, whoever publishes them, and so are
// players seen beyond as many.
constexpr size_t kMaxListings = 10000;

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace

struct SessionCounts::State {
  struct Listing {
    int64_t created_at = 0;
    nostr::EventId id{};
    ListingSummary summary;
  };

  State(Config config, std::function<void(const Counts&)> changed)
      : config(std::move(config)),
        changed(std::move(changed)),
        relays(this->config.relays) {}

  void Received(const nostr::Event& event) {
    if (event.kind == title_servers::kPostKind) {
      Played(event);
      return;
    }
    auto summary = ReadListingSummary(event);
    if (!summary || event.created_at > Now() + kAheadSeconds) {
      return;
    }
    std::lock_guard lock(mutex);
    std::pair key{event.pubkey, summary->session};
    auto found = listings.find(key);
    if (found == listings.end()) {
      if (listings.size() < kMaxListings) {
        listings.emplace(std::move(key), Listing{event.created_at, event.id,
                                                 std::move(*summary)});
      }
      return;
    }
    // NIP-01 keeps the newest, then the lowest id.
    auto& kept = found->second;
    if (event.created_at < kept.created_at ||
        (event.created_at == kept.created_at && event.id > kept.id)) {
      return;
    }
    kept = {event.created_at, event.id, std::move(*summary)};
  }

  // Notes the author of |event| playing on a title server until it shows no
  // longer that they still do.
  void Played(const nostr::Event& event) {
    const auto summary = title_servers::ReadPostSummary(event);
    if (!summary || !summary->playing_until ||
        event.created_at > Now() + kAheadSeconds) {
      return;
    }
    const int64_t until = *summary->playing_until;
    if (until <= Now()) {
      return;
    }
    std::lock_guard lock(mutex);
    std::pair key{summary->title_id, event.pubkey};
    const auto found = seen.find(key);
    if (found != seen.end()) {
      found->second = std::max(found->second, until);
    } else if (seen.size() < kMaxListings) {
      seen.emplace(key, until);
    }
  }

  // Drops the stale listings and the players no longer seen.
  Counts Count() {
    const int64_t now = Now();
    const int64_t oldest = now - config.freshness.count();
    std::lock_guard lock(mutex);
    std::erase_if(listings, [&](const auto& entry) {
      return entry.second.created_at < oldest;
    });
    std::erase_if(seen, [&](const auto& entry) { return entry.second <= now; });
    Counts counts;
    // A host's sessions of a title hold the same players, such as a party and
    // the game it plays, so a host counts as many as its fullest session. A
    // title may join no one to its sessions, yet someone plays it on the host.
    std::map<std::pair<uint32_t, nostr::PublicKey>, uint32_t> fullest;
    for (const auto& [key, listing] : listings) {
      const auto& slots = listing.summary.slots;
      if (!slots) {
        continue;
      }
      auto& title = counts[listing.summary.title_id];
      ++title.sessions;
      title.open_public_slots += slots->open_public;
      auto& players = fullest[{listing.summary.title_id, key.first}];
      players =
          std::max({players, 1u, slots->filled_public + slots->filled_private});
    }
    for (const auto& [host, players] : fullest) {
      counts[host.first].players += players;
    }
    std::map<uint32_t, uint32_t> on_server;
    for (const auto& [player, until] : seen) {
      ++on_server[player.first];
    }
    // Those in the title's sessions play on its title server too.
    for (const auto& [title_id, players] : on_server) {
      auto& title = counts[title_id];
      ++title.sessions;
      title.players = std::max(title.players, players);
    }
    return counts;
  }

  void Run() {
    xe::threading::set_name("Session Counts");
    Counts reported;
    std::unique_lock lock(stop_mutex);
    while (
        !stop_cv.wait_for(lock, config.interval, [this] { return stopping; })) {
      lock.unlock();
      Counts counts = Count();
      if (counts != reported) {
        reported = std::move(counts);
        changed(reported);
      }
      lock.lock();
    }
  }

  const Config config;
  const std::function<void(const Counts&)> changed;
  nostr::RelayPool relays;
  nostr::RelayPool::SubscriptionId subscription = 0;

  std::mutex mutex;
  // By publisher and session.
  std::map<std::pair<nostr::PublicKey, std::string>, Listing> listings;
  // Until when each player was seen on each title's server, by title and the
  // key they post with.
  std::map<std::pair<uint32_t, nostr::PublicKey>, int64_t> seen;

  std::mutex stop_mutex;
  std::condition_variable stop_cv;
  bool stopping = false;
  std::thread thread;
};

SessionCounts::SessionCounts(Config config,
                             std::function<void(const Counts& counts)> changed)
    : state_(std::make_unique<State>(std::move(config), std::move(changed))) {
  State* state = state_.get();
  nostr::Filter filter;
  filter.kinds = {kSessionListingKind};
  filter.since = Now() - state->config.freshness.count();
  state->subscription = state->relays.Subscribe(
      {filter, title_servers::PlayingFilter()},
      {[state](const nostr::Event& event) { state->Received(event); }, {}});
  state->thread = std::thread([state] { state->Run(); });
}

SessionCounts::~SessionCounts() {
  State& state = *state_;
  state.relays.Unsubscribe(state.subscription);
  {
    std::lock_guard lock(state.stop_mutex);
    state.stopping = true;
  }
  state.stop_cv.notify_one();
  state.thread.join();
}

}  // namespace xe::net
