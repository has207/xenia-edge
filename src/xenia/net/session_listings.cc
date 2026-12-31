/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/session_listings.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/net/nostr/event.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/nostr/seal.h"

namespace xe::net {
namespace {

using Clock = std::chrono::steady_clock;

// Larger counts aren't a real session's.
constexpr uint32_t kMaxSlots = 100;
// Listings dated further ahead are skipped too.
constexpr int64_t kAheadSeconds = 60;

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::span<const uint8_t> AsBytes(std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

// Digits and dots, as it's shown to the player and anyone can publish one.
bool ValidVersion(std::string_view version) {
  return version.size() <= 16 && std::ranges::all_of(version, [](char c) {
           return (c >= '0' && c <= '9') || c == '.';
         });
}

// The first value of the tag |name|.
const std::string* FindTag(const nostr::Event& event, std::string_view name) {
  for (const auto& tag : event.tags) {
    if (tag.size() >= 2 && tag[0] == name) {
      return &tag[1];
    }
  }
  return nullptr;
}

}  // namespace

std::optional<ListingSummary> ReadListingSummary(const nostr::Event& event) {
  const std::string* d = FindTag(event, "d");
  const std::string* t = FindTag(event, "t");
  if (event.kind != kSessionListingKind || !d || !t || t->size() != 8 ||
      !std::ranges::all_of(*t, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
      })) {
    return std::nullopt;
  }
  ListingSummary summary;
  summary.session = *d;
  std::from_chars(t->data(), t->data() + t->size(), summary.title_id, 16);
  if (event.content.empty()) {
    return summary;
  }
  const std::vector<std::string>* slots = nullptr;
  for (const auto& tag : event.tags) {
    if (tag.size() >= 5 && tag[0] == "slots") {
      slots = &tag;
      break;
    }
  }
  if (!slots) {
    return std::nullopt;
  }
  std::array<uint32_t, 4> counts;
  for (size_t i = 0; i < counts.size(); ++i) {
    const std::string& text = (*slots)[i + 1];
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), counts[i]);
    if (error != std::errc() || end != text.data() + text.size() ||
        counts[i] > kMaxSlots) {
      return std::nullopt;
    }
  }
  summary.slots =
      secure::SessionSlots{counts[0], counts[1], counts[2], counts[3]};
  return summary;
}

struct SessionListings::State {
  struct Listing {
    secure::SessionListing current;
    std::optional<secure::SessionListing> published;
    Clock::time_point published_at;
    // Relays keep the event of a listing dated last, and of two dated alike
    // the one with the lower id.
    int64_t created_at = 0;
    // When the session was first listed, which every event of it tells.
    int64_t listed_at = 0;
  };
  struct Found {
    int64_t created_at = 0;
    nostr::EventId id{};
    // Empty once the session closed, which doesn't open.
    std::string content;
    // The same sealed with the title ID, empty from hosts that don't.
    std::string details;
    std::string version;
  };
  // Follows the title's listings from the first search on, on one
  // subscription that the relays keep sending new listings to.
  struct Watch {
    nostr::RelayPool::SubscriptionId subscription = 0;
    Clock::time_point started;
    // The relays that sent everything they stored.
    std::set<std::string, std::less<>> ended;
    // Once the relays sent what they stored, or at |max_search|.
    bool current = false;
    // The newest listing of each session, by its publisher and d tag.
    std::map<std::pair<nostr::PublicKey, std::string>, Found> found;
  };

  State(nostr::RelayPool& relays, Config config)
      : relays(relays),
        config(std::move(config)),
        keys(nostr::Keys::Generate()),
        title(fmt::format("{:08X}", this->config.title_id)),
        key(nostr::Derive(this->config.title_secret, "xenia listing key")),
        title_key(nostr::Derive(AsBytes(title), "xenia title listing key")),
        context(std::to_string(kSessionListingKind)) {}

  // Publishes what |listing| is now, or closes it.
  void Publish(const KeyId& id, Listing& listing, bool open) {
    nostr::Event event;
    event.created_at = std::max(Now(), listing.created_at + 1);
    listing.created_at = event.created_at;
    event.kind = kSessionListingKind;
    event.tags = {{"d", nostr::ToHex(id)}, {"t", title}};
    if (open) {
      const auto& slots = listing.current.slots;
      event.tags.push_back({"slots", std::to_string(slots.open_public),
                            std::to_string(slots.open_private),
                            std::to_string(slots.filled_public),
                            std::to_string(slots.filled_private)});
      // NIP-23's first time an addressable event was published.
      event.tags.push_back({"published_at", std::to_string(listing.listed_at)});
      if (!config.title_version.empty()) {
        event.tags.push_back({"version", config.title_version});
      }
      for (const auto& [name, value] : listing.current.attributes) {
        event.tags.push_back({"attr", name, value});
      }
      event.tags.push_back(
          {"details",
           nostr::Seal(title_key, listing.current.details, AsBytes(context))});
      event.content =
          nostr::Seal(key, listing.current.details, AsBytes(context));
    }
    // NIP-40, which relays may ignore.
    event.tags.push_back(
        {"expiration",
         std::to_string(event.created_at + 2 * config.freshness.count())});
    nostr::Sign(event, keys);
    relays.Publish(event);
  }

  // |event| matched the watch's filter.
  void Received(const nostr::Event& event) {
    const std::string* d = FindTag(event, "d");
    if (!d || event.created_at > Now() + kAheadSeconds) {
      return;
    }
    std::lock_guard lock(mutex);
    if (!watch) {
      return;
    }
    auto [found, added] = watch->found.try_emplace({event.pubkey, *d});
    // NIP-01 keeps the newest, then the lowest id.
    auto& kept = found->second;
    if (!added &&
        (event.created_at < kept.created_at ||
         (event.created_at == kept.created_at && event.id > kept.id))) {
      return;
    }
    const std::string* version = FindTag(event, "version");
    const std::string* details = FindTag(event, "details");
    kept = {event.created_at, event.id, event.content, details ? *details : "",
            version && ValidVersion(*version) ? *version : ""};
  }

  nostr::RelayPool& relays;
  const Config config;
  const nostr::Keys keys;
  const std::string title;
  const nostr::Bytes32 key;
  const nostr::Bytes32 title_key;
  // Authenticated with the details.
  const std::string context;

  std::mutex mutex;
  std::map<KeyId, Listing> listings;
  std::optional<Watch> watch;
  // Listings the last search found that the title's key doesn't open.
  size_t unopened = 0;
  // Waiting for the watch to be current.
  std::vector<std::function<void(Details)>> searches;
};

SessionListings::SessionListings(nostr::RelayPool& relays, Config config)
    : state_(std::make_unique<State>(relays, std::move(config))) {}

SessionListings::~SessionListings() {
  std::vector<std::function<void(Details)>> searches;
  std::optional<nostr::RelayPool::SubscriptionId> subscription;
  {
    std::lock_guard lock(state_->mutex);
    for (auto& [id, listing] : state_->listings) {
      if (listing.published) {
        state_->Publish(id, listing, false);
      }
    }
    searches.swap(state_->searches);
    if (state_->watch) {
      subscription = state_->watch->subscription;
    }
  }
  // Outside the lock, which the handlers take.
  if (subscription) {
    state_->relays.Unsubscribe(*subscription);
  }
  for (auto& done : searches) {
    done({});
  }
}

void SessionListings::List(const KeyId& id,
                           const secure::SessionListing& listing) {
  std::lock_guard lock(state_->mutex);
  auto& listed = state_->listings[id];
  if (!listed.listed_at) {
    listed.listed_at = Now();
  }
  listed.current = listing;
}

void SessionListings::Unlist(const KeyId& id) {
  std::lock_guard lock(state_->mutex);
  auto listing = state_->listings.find(id);
  if (listing == state_->listings.end()) {
    return;
  }
  if (listing->second.published) {
    state_->Publish(id, listing->second, false);
    XELOGD("Nostr: unlisted Live session {}", nostr::ToHex(id));
  }
  state_->listings.erase(listing);
}

void SessionListings::Search(std::function<void(Details details)> done) {
  State* state = state_.get();
  std::lock_guard lock(state->mutex);
  state->searches.push_back(std::move(done));
  if (state->watch) {
    return;
  }
  nostr::Filter filter;
  filter.kinds = {kSessionListingKind};
  filter.tags = {{'t', {state->title}}};
  filter.since = Now() - state->config.freshness.count();
  auto& watch = state->watch.emplace();
  watch.started = Clock::now();
  // The handlers wait for the lock so they find the watch.
  nostr::RelayPool::Handlers handlers;
  handlers.event = [state](const nostr::Event& event) {
    state->Received(event);
  };
  handlers.end_of_stored = [state](std::string_view relay) {
    std::lock_guard lock(state->mutex);
    if (state->watch) {
      state->watch->ended.emplace(relay);
    }
  };
  handlers.closed = handlers.end_of_stored;
  watch.subscription = state->relays.Subscribe({filter}, std::move(handlers));
}

std::string SessionListings::HostVersion(const KeyId& id) const {
  const std::string session = nostr::ToHex(id);
  std::lock_guard lock(state_->mutex);
  if (state_->watch) {
    for (const auto& [owner, found] : state_->watch->found) {
      if (owner.second == session && !found.content.empty()) {
        return found.version;
      }
    }
  }
  return {};
}

void SessionListings::Tick() {
  State& state = *state_;
  std::vector<std::function<void(Details)>> finished;
  Details details;
  {
    std::lock_guard lock(state.mutex);
    const auto now = Clock::now();
    for (auto& [id, listing] : state.listings) {
      const auto since = now - listing.published_at;
      const bool due = !listing.published || since >= state.config.refresh ||
                       (listing.current != *listing.published &&
                        since >= state.config.republish_delay);
      if (!due) {
        continue;
      }
      if (!listing.published) {
        XELOGD("Nostr: listed Live session {}", nostr::ToHex(id));
      }
      state.Publish(id, listing, true);
      listing.published = listing.current;
      listing.published_at = now;
    }
    auto& watch = state.watch;
    if (watch && !watch->current) {
      const auto elapsed = now - watch->started;
      const bool heard = !watch->ended.empty() &&
                         watch->ended.size() >= state.relays.connected();
      watch->current = elapsed >= state.config.max_search ||
                       (elapsed >= state.config.min_search && heard);
    }
    if (watch && watch->current) {
      // Listings not refreshed for this long are of sessions gone silently.
      const int64_t oldest = Now() - state.config.freshness.count();
      std::erase_if(watch->found, [&](const auto& entry) {
        return entry.second.created_at < oldest;
      });
      if (!state.searches.empty()) {
        size_t unopened = 0;
        std::set<std::string> versions;
        for (const auto& [owner, found] : watch->found) {
          if (found.content.empty()) {
            continue;
          }
          auto opened = nostr::Open(state.title_key, found.details,
                                    AsBytes(state.context));
          if (!opened) {
            opened =
                nostr::Open(state.key, found.content, AsBytes(state.context));
          }
          if (opened) {
            details.push_back(std::move(*opened));
          } else {
            ++unopened;
            if (!found.version.empty()) {
              versions.insert(found.version);
            }
          }
        }
        if (std::exchange(state.unopened, unopened) != unopened && unopened) {
          std::string text;
          for (const auto& version : versions) {
            text += (text.empty() ? ", version " : ", ") + version;
          }
          XELOGI(
              "Nostr: {} listed Live sessions can't be joined until their "
              "hosts update Xenia, as their edition of the title has another "
              "LAN key{}",
              unopened, text);
        }
        finished.swap(state.searches);
      }
    }
  }
  // Outside the lock, which the handlers take.
  for (auto& done : finished) {
    XELOGD("Nostr: found {} listed Live sessions", details.size());
    done(details);
  }
}

}  // namespace xe::net
