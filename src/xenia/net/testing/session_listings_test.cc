/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <chrono>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "xenia/net/nostr/event.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/nostr/seal.h"
#include "xenia/net/nostr/testing/fake_relay.h"
#include "xenia/net/session_listings.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::test {
namespace {

using namespace std::chrono_literals;
using nostr::test::FakeRelay;
using nostr::test::WaitFor;
using Details = SessionListings::Details;

constexpr uint32_t kTitle = 0x584109DD;
constexpr std::string_view kSecret = "the title's LAN key";
constexpr KeyId kId = {0x80, 1, 2, 3, 4, 5, 6, 7};

std::span<const uint8_t> AsBytes(std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

nostr::RelayPool::Timing FastRelays() {
  nostr::RelayPool::Timing timing;
  timing.first_retry = 20ms;
  timing.max_retry = 100ms;
  return timing;
}

SessionListings::Config Fast(uint32_t title = kTitle,
                             std::string_view secret = kSecret) {
  SessionListings::Config config;
  config.title_id = title;
  config.title_secret.assign(secret.begin(), secret.end());
  config.min_search = 50ms;
  return config;
}

secure::SessionListing Listing(std::vector<uint8_t> details,
                               uint32_t open_public = 3) {
  return {{open_public, 1, 1, 0}, std::move(details)};
}

// An instance with its own relay connections.
struct Instance {
  explicit Instance(const FakeRelay& relay,
                    SessionListings::Config config = Fast())
      : relays({relay.url()}, FastRelays()), listings(relays, config) {}

  // Ticks until a search ends.
  Details Search() {
    std::mutex mutex;
    std::optional<Details> found;
    listings.Search([&](Details details) {
      std::lock_guard lock(mutex);
      found = std::move(details);
    });
    REQUIRE(WaitFor([&] {
      listings.Tick();
      std::lock_guard lock(mutex);
      return found.has_value();
    }));
    return *found;
  }

  // Ticks until the relay has taken |count| events.
  void Publish(FakeRelay& relay, size_t count) {
    REQUIRE(WaitFor([&] {
      listings.Tick();
      return relay.events().size() >= count;
    }));
  }

  nostr::RelayPool relays;
  SessionListings listings;
};

const std::vector<std::string>* Tag(const nostr::Event& event,
                                    std::string_view name) {
  for (const auto& tag : event.tags) {
    if (!tag.empty() && tag[0] == name) {
      return &tag;
    }
  }
  return nullptr;
}

// A listing of |id| as another instance would publish it.
std::string ListingJson(const nostr::Keys& keys, const KeyId& id,
                        int64_t created_at, std::span<const uint8_t> details,
                        std::string_view secret = kSecret) {
  nostr::Event event;
  event.created_at = created_at;
  event.kind = 35360;
  event.tags = {{"d", nostr::ToHex(id)}, {"t", "584109DD"}};
  event.content =
      nostr::Seal(nostr::Derive(AsBytes(secret), "xenia listing key"), details,
                  AsBytes("35360"));
  nostr::Sign(event, keys);
  const std::string message = nostr::EventMessage(event);
  // Without ["EVENT", and the closing bracket.
  return message.substr(9, message.size() - 10);
}

}  // namespace

TEST_CASE("Searches find the sessions listed for their title",
          "[net][live][listings]") {
  FakeRelay relay;
  relay.Store();
  Instance host(relay), searcher(relay);
  Instance other_title(relay, Fast(0x4D5307E6));
  Instance other_secret(relay, Fast(kTitle, "another key"));

  host.listings.List(kId, Listing({1, 2, 3}));
  host.Publish(relay, 1);
  const auto event = relay.events()[0];
  CHECK(event.kind == 35360);
  REQUIRE(Tag(event, "d"));
  CHECK(Tag(event, "d")->at(1) == nostr::ToHex(kId));
  REQUIRE(Tag(event, "t"));
  CHECK(Tag(event, "t")->at(1) == "584109DD");
  REQUIRE(Tag(event, "slots"));
  CHECK(*Tag(event, "slots") ==
        std::vector<std::string>{"slots", "3", "1", "1", "0"});
  REQUIRE(Tag(event, "expiration"));
  CHECK(std::stoll(Tag(event, "expiration")->at(1)) > event.created_at);

  CHECK(searcher.Search() == Details{{1, 2, 3}});
  CHECK(other_title.Search().empty());
  // An edition with a LAN key of its own.
  CHECK(other_secret.Search() == Details{{1, 2, 3}});
}

TEST_CASE("Listings open with the LAN key alone", "[net][live][listings]") {
  FakeRelay relay;
  relay.Store();
  Instance host(relay);
  host.listings.List(kId, Listing({1, 2, 3}));
  host.Publish(relay, 1);
  CHECK(nostr::Open(nostr::Derive(AsBytes(kSecret), "xenia listing key"),
                    relay.events()[0].content,
                    AsBytes("35360")) == std::vector<uint8_t>{1, 2, 3});

  // Hosts that seal with nothing else are found by copies with their key.
  const std::vector<uint8_t> details{4}, foreign{5};
  relay.AddStored(
      ListingJson(nostr::Keys::Generate(), {0x80, 8}, Now(), details));
  relay.AddStored(ListingJson(nostr::Keys::Generate(), {0x80, 9}, Now(),
                              foreign, "another key"));
  Instance searcher(relay);
  auto found = searcher.Search();
  std::ranges::sort(found);
  CHECK(found == Details{{1, 2, 3}, {4}});
}

TEST_CASE("Listings show anyone the title's version and session's settings",
          "[net][live][listings]") {
  FakeRelay relay;
  auto config = Fast();
  config.title_version = "1.0.0.5";
  Instance host(relay, config);
  auto listing = Listing({1});
  listing.attributes = {{"Game Type", "Ranked Match"}, {"Map", "Gridlock"}};
  host.listings.List(kId, listing);
  host.Publish(relay, 1);
  auto event = relay.events()[0];
  REQUIRE(Tag(event, "version"));
  CHECK(*Tag(event, "version") ==
        std::vector<std::string>{"version", "1.0.0.5"});
  std::vector<std::vector<std::string>> attributes;
  for (const auto& tag : event.tags) {
    if (tag[0] == "attr") {
      attributes.push_back(tag);
    }
  }
  CHECK(attributes == std::vector<std::vector<std::string>>{
                          {"attr", "Game Type", "Ranked Match"},
                          {"attr", "Map", "Gridlock"}});

  // A closed listing shows neither.
  host.listings.Unlist(kId);
  host.Publish(relay, 2);
  event = relay.events()[1];
  CHECK_FALSE(Tag(event, "version"));
  CHECK_FALSE(Tag(event, "attr"));
}

TEST_CASE("Searches tell which version a session's host runs",
          "[net][live][listings]") {
  constexpr KeyId kOther = {0x80, 9};
  FakeRelay relay;
  relay.Store();
  auto config = Fast();
  config.title_version = "1.0.0.5";
  Instance host(relay, config);
  // Not one to show anyone.
  config.title_version = "at example.com";
  Instance joker(relay, config);
  Instance searcher(relay);
  host.listings.List(kId, Listing({1}));
  host.Publish(relay, 1);
  joker.listings.List(kOther, Listing({2}));
  joker.Publish(relay, 2);
  CHECK(searcher.listings.HostVersion(kId).empty());
  CHECK(searcher.Search().size() == 2);
  CHECK(searcher.listings.HostVersion(kId) == "1.0.0.5");
  CHECK(searcher.listings.HostVersion(kOther).empty());
  CHECK(searcher.listings.HostVersion({0x80, 10}).empty());

  host.listings.Unlist(kId);
  CHECK(WaitFor([&] { return searcher.listings.HostVersion(kId).empty(); }));
}

TEST_CASE("Listings tell when the session was first listed",
          "[net][live][listings]") {
  FakeRelay relay;
  auto config = Fast();
  config.republish_delay = 0ms;
  Instance host(relay, config);
  const int64_t before = Now();
  host.listings.List(kId, Listing({1}));
  host.Publish(relay, 1);
  host.listings.List(kId, Listing({2}));
  host.Publish(relay, 2);
  const auto events = relay.events();
  REQUIRE(Tag(events[0], "published_at"));
  const std::string listed = Tag(events[0], "published_at")->at(1);
  CHECK(std::stoll(listed) >= before);
  CHECK(std::stoll(listed) <= events[0].created_at);
  // Later events of the listing keep it.
  REQUIRE(Tag(events[1], "published_at"));
  CHECK(Tag(events[1], "published_at")->at(1) == listed);
  CHECK(events[1].created_at > events[0].created_at);

  // A closed listing doesn't.
  host.listings.Unlist(kId);
  host.Publish(relay, 3);
  CHECK_FALSE(Tag(relay.events()[2], "published_at"));
}

TEST_CASE("Unlisted sessions close for searches", "[net][live][listings]") {
  FakeRelay relay;
  relay.Store();
  Instance host(relay), searcher(relay);
  host.listings.List(kId, Listing({1}));
  host.Publish(relay, 1);
  REQUIRE(searcher.Search().size() == 1);

  host.listings.Unlist(kId);
  host.Publish(relay, 2);
  const auto closed = relay.events()[1];
  CHECK(closed.content.empty());
  CHECK(Tag(closed, "d")->at(1) == nostr::ToHex(kId));
  CHECK_FALSE(Tag(closed, "slots"));
  // The relay sends the close to the searcher's subscription.
  CHECK(WaitFor([&] { return searcher.Search().empty(); }));

  // A session never published leaves nothing to close.
  host.listings.List({0x80, 9}, Listing({2}));
  host.listings.Unlist({0x80, 9});
  for (int i = 0; i < 10; ++i) {
    host.listings.Tick();
  }
  std::this_thread::sleep_for(200ms);
  CHECK(relay.events().size() == 2);
}

TEST_CASE("Changed listings wait to go out again and unchanged ones refresh",
          "[net][live][listings]") {
  FakeRelay relay;
  auto config = Fast();
  config.republish_delay = 300ms;
  config.refresh = 1s;
  Instance host(relay, config);
  host.listings.List(kId, Listing({1}, 3));
  host.Publish(relay, 1);

  // The change waits out the delay, then the newest one goes.
  const auto changed = std::chrono::steady_clock::now();
  host.listings.List(kId, Listing({2}, 2));
  host.listings.List(kId, Listing({3}, 1));
  host.Publish(relay, 2);
  CHECK(std::chrono::steady_clock::now() - changed >= 250ms);
  CHECK(Tag(relay.events()[1], "slots")->at(1) == "1");

  // Nothing changes, yet it goes out again.
  const auto refreshed = std::chrono::steady_clock::now();
  host.Publish(relay, 3);
  CHECK(std::chrono::steady_clock::now() - refreshed >= 900ms);
  CHECK(relay.events()[2].content != relay.events()[1].content);
  CHECK(Tag(relay.events()[2], "slots")->at(1) == "1");
}

TEST_CASE("Searches take each session's newest listing and skip stale ones",
          "[net][live][listings]") {
  FakeRelay relay;
  const auto keys = nostr::Keys::Generate();
  const std::vector<uint8_t> older{1}, newer{2}, old_session{3}, ahead{4};
  relay.AddStored(ListingJson(keys, kId, Now() - 20, older));
  relay.AddStored(ListingJson(keys, kId, Now() - 10, newer));
  relay.AddStored(ListingJson(keys, {0x80, 2}, Now() - 600, old_session));
  relay.AddStored(ListingJson(keys, {0x80, 3}, Now() + 600, ahead));
  // From another instance, so a session of its own.
  relay.AddStored(
      ListingJson(nostr::Keys::Generate(), kId, Now() - 30, old_session));
  Instance searcher(relay);
  auto found = searcher.Search();
  std::sort(found.begin(), found.end());
  CHECK(found == Details{newer, old_session});
}

TEST_CASE(
    "Searches end once the relays sent what they stored, at the latest "
    "after the longest wait",
    "[net][live][listings]") {
  FakeRelay relay, silent(false);
  auto config = Fast();
  config.min_search = 100ms;
  config.max_search = 2s;
  {
    Instance searcher(relay, config);
    REQUIRE(WaitFor([&] { return searcher.relays.connected() == 1; }));
    const auto started = std::chrono::steady_clock::now();
    searcher.Search();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(elapsed >= 100ms);
    CHECK(elapsed < 1s);
  }
  config.max_search = 300ms;
  {
    // The silent relay never connects so nothing ends the search early.
    Instance searcher(silent, config);
    const auto started = std::chrono::steady_clock::now();
    CHECK(searcher.Search().empty());
    CHECK(std::chrono::steady_clock::now() - started >= 300ms);
  }
}

TEST_CASE("Searches don't wait for relays that refuse them",
          "[net][live][listings]") {
  for (const char* reason : {"rate-limited: slow down", "blocked: no"}) {
    FakeRelay relay, refusing;
    relay.Store();
    refusing.Refuse(reason);
    Instance host(relay);
    host.listings.List(kId, Listing({1}));
    host.Publish(relay, 1);

    nostr::RelayPool relays({relay.url(), refusing.url()}, FastRelays());
    REQUIRE(WaitFor([&] { return relays.connected() == 2; }));
    SessionListings listings(relays, Fast());
    std::optional<Details> found;
    const auto started = std::chrono::steady_clock::now();
    listings.Search([&](Details details) { found = std::move(details); });
    REQUIRE(WaitFor([&] {
      listings.Tick();
      return found.has_value();
    }));
    CHECK(std::chrono::steady_clock::now() - started < 1s);
    CHECK(*found == Details{{1}});
  }
}

TEST_CASE("Searches under way end with nothing when the listings go",
          "[net][live][listings]") {
  FakeRelay relay;
  relay.Store();
  Instance host(relay);
  host.listings.List(kId, Listing({1}));
  host.Publish(relay, 1);
  std::optional<Details> found;
  {
    nostr::RelayPool relays({relay.url()}, FastRelays());
    SessionListings listings(relays, Fast());
    listings.Search([&](Details details) { found = std::move(details); });
  }
  REQUIRE(found);
  CHECK(found->empty());
}

TEST_CASE("Searches share one subscription that the relays keep current",
          "[net][live][listings]") {
  FakeRelay relay;
  relay.Store();
  Instance host(relay);
  auto config = Fast();
  config.min_search = 1s;
  Instance searcher(relay, config);
  CHECK(searcher.Search().empty());

  // Listed after the subscription began, so only sent to it.
  host.listings.List(kId, Listing({1}));
  host.Publish(relay, 1);
  CHECK(WaitFor([&] { return searcher.Search() == Details{{1}}; }));
  const auto started = std::chrono::steady_clock::now();
  CHECK(searcher.Search() == Details{{1}});
  CHECK(std::chrono::steady_clock::now() - started < 700ms);
  CHECK(relay.requests().size() == 1);
  CHECK(relay.closes().empty());
}

TEST_CASE("Listings no longer refreshed drop out of searches",
          "[net][live][listings]") {
  FakeRelay relay;
  const std::vector<uint8_t> details{1};
  relay.AddStored(ListingJson(nostr::Keys::Generate(), kId, Now(), details));
  auto config = Fast();
  config.freshness = 1s;
  Instance searcher(relay, config);
  CHECK(searcher.Search() == Details{details});
  std::this_thread::sleep_for(2100ms);
  CHECK(searcher.Search().empty());
}

TEST_CASE("Listings close when they go", "[net][live][listings]") {
  FakeRelay relay;
  relay.Store();
  nostr::RelayPool relays({relay.url()}, FastRelays());
  {
    SessionListings listings(relays, Fast());
    listings.List(kId, Listing({1}));
    REQUIRE(WaitFor([&] {
      listings.Tick();
      return relay.events().size() == 1;
    }));
    // Never published, so nothing to close.
    listings.List({0x80, 9}, Listing({2}));
  }
  relays.Flush(2s);
  REQUIRE(relay.events().size() == 2);
  CHECK(relay.events()[1].content.empty());
  CHECK(Tag(relay.events()[1], "d")->at(1) == nostr::ToHex(kId));
  Instance searcher(relay);
  CHECK(searcher.Search().empty());
}

TEST_CASE("Each event of a listing is dated after the one before",
          "[net][live][listings]") {
  FakeRelay relay;
  auto config = Fast();
  config.republish_delay = 0ms;
  Instance host(relay, config);
  host.listings.List(kId, Listing({1}));
  host.Publish(relay, 1);
  host.listings.List(kId, Listing({2}));
  host.Publish(relay, 2);
  host.listings.Unlist(kId);
  host.Publish(relay, 3);
  const auto events = relay.events();
  CHECK(events[1].created_at > events[0].created_at);
  CHECK(events[2].created_at > events[1].created_at);
  CHECK(events[2].content.empty());
}

TEST_CASE("Anyone reads a listing's title and slots", "[net][live][listings]") {
  nostr::Event event;
  event.kind = kSessionListingKind;
  event.tags = {{"d", "s1"}, {"t", "584109DD"}, {"slots", "3", "1", "2", "0"}};
  event.content = "sealed";
  auto summary = ReadListingSummary(event);
  REQUIRE(summary);
  CHECK(summary->session == "s1");
  CHECK(summary->title_id == kTitle);
  CHECK(summary->slots == secure::SessionSlots{3, 1, 2, 0});

  // Closed.
  auto closed = event;
  closed.content.clear();
  closed.tags.pop_back();
  summary = ReadListingSummary(closed);
  REQUIRE(summary);
  CHECK_FALSE(summary->slots);

  // Malformed.
  auto no_slots = event;
  no_slots.tags.pop_back();
  CHECK_FALSE(ReadListingSummary(no_slots));
  auto lowercase = event;
  lowercase.tags[1][1] = "584109dd";
  CHECK_FALSE(ReadListingSummary(lowercase));
  auto too_many = event;
  too_many.tags[2][3] = "101";
  CHECK_FALSE(ReadListingSummary(too_many));
  auto no_session = event;
  no_session.tags.erase(no_session.tags.begin());
  CHECK_FALSE(ReadListingSummary(no_session));
  auto other_kind = event;
  other_kind.kind = 30078;
  CHECK_FALSE(ReadListingSummary(other_kind));
}

}  // namespace xe::net::test
