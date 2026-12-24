/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "xenia/net/nostr/event.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/nostr/testing/fake_relay.h"
#include "xenia/net/session_counts.h"
#include "xenia/net/session_listings.h"
#include "xenia/net/title_servers/relay_store.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::test {
namespace {

using namespace std::chrono_literals;
using nostr::test::FakeRelay;
using nostr::test::WaitFor;
using Counts = SessionCounts::Counts;
using Title = SessionCounts::Title;

constexpr uint32_t kFinalFight = 0x584109DD;
constexpr uint32_t kHalo = 0x4D5307E6;

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// A listing as JSON, with whatever tags a test gives it.
std::string ListingJson(const nostr::Keys& keys,
                        std::vector<std::vector<std::string>> tags,
                        int64_t created_at, std::string content = "sealed") {
  nostr::Event event;
  event.created_at = created_at;
  event.kind = kSessionListingKind;
  event.tags = std::move(tags);
  event.content = std::move(content);
  nostr::Sign(event, keys);
  const std::string message = nostr::EventMessage(event);
  // Without ["EVENT", and the closing bracket.
  return message.substr(9, message.size() - 10);
}

std::vector<std::vector<std::string>> Tags(std::string session,
                                           std::string title,
                                           std::vector<std::string> slots) {
  std::vector<std::vector<std::string>> tags = {{"d", std::move(session)},
                                                {"t", std::move(title)}};
  if (!slots.empty()) {
    slots.insert(slots.begin(), "slots");
    tags.push_back(std::move(slots));
  }
  return tags;
}

// A post of title |title| as a title server's player makes it, showing they
// play until |until| unless it's nullopt.
std::string PostJson(const nostr::Keys& keys, int64_t created_at,
                     std::optional<int64_t> until,
                     std::string title = "584109DD") {
  nostr::Event event;
  event.created_at = created_at;
  event.kind = title_servers::kPostKind;
  event.tags = {{"t", std::move(title)}, {"y", "ghost"}, {"z", "10"}};
  if (until) {
    event.tags.push_back({"l", "playing"});
    event.tags.push_back({"expiration", std::to_string(*until)});
  }
  event.content = "sealed";
  nostr::Sign(event, keys);
  return nostr::EventJson(event);
}

SessionCounts::Config Fast(const FakeRelay& relay) {
  SessionCounts::Config config;
  config.relays = {relay.url()};
  config.interval = 50ms;
  return config;
}

// What the counts reported last.
struct Watcher {
  explicit Watcher(const SessionCounts::Config& config)
      : counts(config, [this](const Counts& now) {
          std::lock_guard lock(mutex);
          latest = now;
          ++reports;
        }) {}

  Counts Latest() {
    std::lock_guard lock(mutex);
    return latest;
  }
  int Reports() {
    std::lock_guard lock(mutex);
    return reports;
  }

  std::mutex mutex;
  Counts latest;
  int reports = 0;
  // Last, so it goes before what its handler writes to.
  SessionCounts counts;
};

}  // namespace

TEST_CASE("Session counts add up each title's listings",
          "[net][live][counts]") {
  FakeRelay relay;
  const auto a = nostr::Keys::Generate(), b = nostr::Keys::Generate(),
             c = nostr::Keys::Generate();
  const int64_t now = Now();
  relay.AddStored(
      ListingJson(a, Tags("s1", "584109DD", {"3", "1", "1", "0"}), now - 5));
  relay.AddStored(
      ListingJson(b, Tags("s1", "584109DD", {"1", "0", "2", "1"}), now - 5));
  relay.AddStored(
      ListingJson(a, Tags("s2", "4D5307E6", {"0", "0", "4", "0"}), now - 5));
  // An older copy of a's first session, which the newer one replaces.
  relay.AddStored(
      ListingJson(a, Tags("s1", "584109DD", {"0", "0", "9", "0"}), now - 30));
  // Closed.
  relay.AddStored(ListingJson(c, Tags("s1", "584109DD", {}), now - 5, ""));
  // Stale and future.
  relay.AddStored(
      ListingJson(c, Tags("s2", "584109DD", {"1", "0", "1", "0"}), now - 600));
  relay.AddStored(
      ListingJson(c, Tags("s3", "584109DD", {"1", "0", "1", "0"}), now + 600));
  // Malformed.
  relay.AddStored(
      ListingJson(c, Tags("s4", "584109dd", {"1", "0", "1", "0"}), now - 5));
  relay.AddStored(
      ListingJson(c, Tags("s5", "584109DD", {"1", "0", "999", "0"}), now - 5));
  relay.AddStored(ListingJson(c, Tags("s6", "584109DD", {}), now - 5));
  relay.AddStored(ListingJson(
      c, {{"t", "584109DD"}, {"slots", "1", "0", "1", "0"}}, now - 5));

  Watcher watcher(Fast(relay));
  const Counts expected = {{kFinalFight, Title{2, 4, 4}},
                           {kHalo, Title{1, 4, 0}}};
  CHECK(WaitFor([&] { return watcher.Latest() == expected; }));
}

TEST_CASE("Session counts take each host's players once",
          "[net][live][counts]") {
  FakeRelay relay;
  const auto a = nostr::Keys::Generate(), b = nostr::Keys::Generate();
  const int64_t now = Now();
  // A party and the game it plays, then another host.
  relay.AddStored(
      ListingJson(a, Tags("party", "584109DD", {"3", "0", "1", "0"}), now - 5));
  relay.AddStored(
      ListingJson(a, Tags("game", "584109DD", {"2", "0", "1", "1"}), now - 5));
  relay.AddStored(
      ListingJson(b, Tags("s1", "584109DD", {"1", "0", "1", "0"}), now - 5));
  // The same host in another title counts there.
  relay.AddStored(
      ListingJson(a, Tags("s1", "4D5307E6", {"0", "0", "3", "0"}), now - 5));

  Watcher watcher(Fast(relay));
  const Counts expected = {{kFinalFight, Title{3, 3, 6}},
                           {kHalo, Title{1, 3, 0}}};
  CHECK(WaitFor([&] { return watcher.Latest() == expected; }));
}

TEST_CASE("Session counts follow listings as hosts change them",
          "[net][live][counts]") {
  FakeRelay relay;
  Watcher watcher(Fast(relay));
  // The relay passes on only what comes after the counts subscribe.
  REQUIRE(WaitFor([&] { return !relay.requests().empty(); }));
  nostr::RelayPool host_relays({relay.url()});
  SessionListings::Config config;
  config.title_id = kFinalFight;
  config.title_secret = {1, 2, 3};
  config.republish_delay = 0ms;
  SessionListings host(host_relays, config);
  const KeyId id = {0x80, 1};

  host.List(id, {{1, 0, 1, 0}, {7}});
  REQUIRE(WaitFor([&] {
    host.Tick();
    return watcher.Latest() == Counts{{kFinalFight, Title{1, 1, 1}}};
  }));
  host.List(id, {{0, 0, 2, 0}, {7}});
  REQUIRE(WaitFor([&] {
    host.Tick();
    return watcher.Latest() == Counts{{kFinalFight, Title{1, 2, 0}}};
  }));
  host.Unlist(id);
  CHECK(WaitFor([&] { return watcher.Latest().empty(); }));
}

TEST_CASE("Session counts drop listings that go stale", "[net][live][counts]") {
  FakeRelay relay;
  auto config = Fast(relay);
  config.freshness = 1s;
  Watcher watcher(config);
  REQUIRE(WaitFor([&] { return !relay.requests().empty(); }));
  relay.SendToSubscriptions(
      ListingJson(nostr::Keys::Generate(),
                  Tags("s1", "584109DD", {"1", "0", "1", "0"}), Now()));
  REQUIRE(WaitFor([&] { return !watcher.Latest().empty(); }));
  CHECK(WaitFor([&] { return watcher.Latest().empty(); }, 4s));
}

TEST_CASE("Session counts count the players seen on title servers",
          "[net][live][counts]") {
  FakeRelay relay;
  const auto a = nostr::Keys::Generate(), b = nostr::Keys::Generate(),
             c = nostr::Keys::Generate();
  const int64_t now = Now();
  // Two players now, one of them twice, and one of another title.
  relay.AddStored(PostJson(a, now - 30, now + 150));
  relay.AddStored(PostJson(a, now - 100, now + 80));
  relay.AddStored(PostJson(b, now - 60, now + 60));
  relay.AddStored(PostJson(c, now - 10, now + 170, "4D5307E6"));
  // Gone, and not showing that they play.
  relay.AddStored(PostJson(c, now - 200, now - 20));
  relay.AddStored(PostJson(c, now - 10, std::nullopt));
  // A session of one of them, whose player is on the title server too.
  relay.AddStored(
      ListingJson(a, Tags("s1", "584109DD", {"3", "0", "1", "0"}), now - 5));

  Watcher watcher(Fast(relay));
  // The title server is one more session, of everyone on it.
  const Counts expected = {{kFinalFight, Title{2, 2, 3}},
                           {0x4D5307E6, Title{1, 1, 0}}};
  CHECK(WaitFor([&] { return watcher.Latest() == expected; }));
}

TEST_CASE("Session counts drop players no longer seen", "[net][live][counts]") {
  FakeRelay relay;
  Watcher watcher(Fast(relay));
  REQUIRE(WaitFor([&] { return !relay.requests().empty(); }));
  // Seen for a second at least, whenever in the second it comes.
  relay.SendToSubscriptions(
      PostJson(nostr::Keys::Generate(), Now(), Now() + 2));
  REQUIRE(WaitFor([&] {
    return watcher.Latest() == Counts{{kFinalFight, Title{1, 1, 0}}};
  }));
  CHECK(WaitFor([&] { return watcher.Latest().empty(); }, 5s));
}

TEST_CASE("Session counts report only changes", "[net][live][counts]") {
  FakeRelay relay;
  Watcher watcher(Fast(relay));
  REQUIRE(WaitFor([&] { return !relay.requests().empty(); }));
  std::this_thread::sleep_for(200ms);
  CHECK(watcher.Reports() == 0);
  relay.SendToSubscriptions(
      ListingJson(nostr::Keys::Generate(),
                  Tags("s1", "584109DD", {"1", "0", "1", "0"}), Now()));
  REQUIRE(WaitFor([&] { return watcher.Reports() == 1; }));
  std::this_thread::sleep_for(300ms);
  CHECK(watcher.Reports() == 1);
}

}  // namespace xe::net::test
