/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "xenia/net/nostr/event.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/nostr/testing/fake_relay.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::nostr::test {
namespace {

using namespace std::chrono_literals;

// What a subscription's handlers were called with.
struct Heard {
  std::mutex mutex;
  std::vector<Event> events;
  // Who sent something.
  std::multiset<std::string, std::less<>> senders;
  std::vector<std::string> ends;
  std::vector<std::string> closes;

  RelayPool::Handlers Handlers() {
    return {.event =
                [this](const Event& event) {
                  std::lock_guard lock(mutex);
                  events.push_back(event);
                },
            .sent =
                [this](std::string_view relay, const Event&) {
                  std::lock_guard lock(mutex);
                  senders.emplace(relay);
                },
            .end_of_stored =
                [this](std::string_view relay) {
                  std::lock_guard lock(mutex);
                  ends.emplace_back(relay);
                },
            .closed =
                [this](std::string_view relay) {
                  std::lock_guard lock(mutex);
                  closes.emplace_back(relay);
                }};
  }
  size_t event_count() {
    std::lock_guard lock(mutex);
    return events.size();
  }
  size_t end_count() {
    std::lock_guard lock(mutex);
    return ends.size();
  }
  size_t close_count() {
    std::lock_guard lock(mutex);
    return closes.size();
  }
};

constexpr uint32_t kKind = 20001;

RelayPool::Timing Fast() {
  RelayPool::Timing timing;
  timing.connect_timeout = 2s;
  timing.first_retry = 20ms;
  timing.max_retry = 100ms;
  return timing;
}

Filter RoomFilter(std::string room) {
  Filter filter;
  filter.kinds = {kKind};
  filter.tags = {{'x', {std::move(room)}}};
  return filter;
}

Event Signed(const Keys& keys, uint32_t kind, std::string room,
             std::string content) {
  Event event;
  event.created_at = 1764600000;
  event.kind = kind;
  event.tags = {{"x", std::move(room)}};
  event.content = std::move(content);
  Sign(event, keys);
  return event;
}

TEST_CASE("Events reach subscribers once through every relay", "[nostr]") {
  FakeRelay first, second;
  RelayPool host({first.url(), second.url()}, Fast());
  RelayPool joiner({first.url(), second.url()}, Fast());
  Heard heard;
  joiner.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] {
    return first.requests().size() == 1 && second.requests().size() == 1;
  }));
  REQUIRE(WaitFor([&] { return heard.end_count() == 2; }));
  CHECK(first.masked());

  const auto keys = Keys::Generate();
  const Event offer = Signed(keys, kKind, "room", "offer");
  host.Publish(offer);
  REQUIRE(WaitFor([&] {
    return first.events().size() == 1 && second.events().size() == 1;
  }));
  REQUIRE(WaitFor([&] { return heard.event_count() == 1; }));
  std::this_thread::sleep_for(100ms);
  CHECK(heard.event_count() == 1);
  std::lock_guard lock(heard.mutex);
  CHECK(heard.events[0] == offer);
  CHECK(heard.senders.count(first.url()) == 1);
  CHECK(heard.senders.count(second.url()) == 1);
}

TEST_CASE("Events that don't match or verify are dropped", "[nostr]") {
  FakeRelay relay;
  RelayPool pool({relay.url()}, Fast());
  Heard heard;
  pool.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] { return heard.end_count() == 1; }));

  const auto keys = Keys::Generate();
  const auto json = [](const Event& event) {
    const std::string message = EventMessage(event);
    return message.substr(9, message.size() - 10);
  };
  Event forged = Signed(keys, kKind, "room", "forged");
  forged.content = "changed";
  Event other_room = Signed(keys, kKind, "elsewhere", "other");
  Event other_kind = Signed(keys, kKind + 1, "room", "other");
  Event good = Signed(keys, kKind, "room", "good");
  for (const auto& event : {forged, other_room, other_kind, good}) {
    relay.SendToSubscriptions(json(event));
  }
  // The same event again.
  relay.SendToSubscriptions(json(good));
  REQUIRE(WaitFor([&] { return heard.event_count() == 1; }));
  std::this_thread::sleep_for(100ms);
  CHECK(heard.event_count() == 1);
  std::lock_guard lock(heard.mutex);
  CHECK(heard.events[0] == good);
  // Only what matches, but whether it verifies or not.
  CHECK(heard.senders.size() == 3);
}

TEST_CASE("Events by authors a filter doesn't name are dropped", "[nostr]") {
  FakeRelay relay;
  RelayPool pool({relay.url()}, Fast());
  const auto mine = Keys::Generate();
  Filter filter = RoomFilter("room");
  filter.authors = {mine.public_key()};
  Heard heard;
  pool.Subscribe({filter}, heard.Handlers());
  REQUIRE(WaitFor([&] { return heard.end_count() == 1; }));
  const Event other = Signed(Keys::Generate(), kKind, "room", "other");
  const Event good = Signed(mine, kKind, "room", "good");
  relay.SendToSubscriptions(EventJson(other));
  relay.SendToSubscriptions(EventJson(good));
  REQUIRE(WaitFor([&] { return heard.event_count() == 1; }));
  std::this_thread::sleep_for(100ms);
  CHECK(heard.event_count() == 1);
  std::lock_guard lock(heard.mutex);
  CHECK(heard.events[0] == good);
}

TEST_CASE("Publishing waits for the connection", "[nostr]") {
  FakeRelay relay(false);
  RelayPool pool({relay.url()}, Fast());
  REQUIRE(WaitFor([&] { return relay.accepted() == 1; }));
  const auto keys = Keys::Generate();
  const Event event = Signed(keys, kKind, "room", "early");
  pool.Publish(event);
  std::this_thread::sleep_for(50ms);
  CHECK(relay.events().empty());
  CHECK(pool.connected() == 0);
  relay.Answer();
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  CHECK(relay.events()[0] == event);
  CHECK(pool.connected() == 1);
}

TEST_CASE("Subscriptions come back after a reconnect", "[nostr]") {
  FakeRelay relay;
  RelayPool host({relay.url()}, Fast());
  RelayPool joiner({relay.url()}, Fast());
  Heard heard;
  joiner.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] { return relay.requests().size() == 1; }));
  REQUIRE(WaitFor([&] { return host.connected() == 1; }));

  relay.DropConnections();
  REQUIRE(WaitFor([&] { return relay.requests().size() == 2; }));
  CHECK(relay.requests()[1] == relay.requests()[0]);
  REQUIRE(WaitFor([&] { return relay.accepted() == 4; }));
  REQUIRE(WaitFor([&] { return host.connected() == 1; }));

  host.Publish(Signed(Keys::Generate(), kKind, "room", "after"));
  REQUIRE(WaitFor([&] { return heard.event_count() == 1; }));
}

TEST_CASE("Subscriptions a relay closes come back", "[nostr]") {
  FakeRelay relay;
  RelayPool pool({relay.url()}, Fast());
  Heard heard;
  pool.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] { return heard.end_count() == 1; }));

  relay.Refuse("rate-limited: slow down");
  REQUIRE(WaitFor([&] { return relay.requests().size() >= 4; }));
  CHECK(heard.close_count() >= 3);
  // It didn't send all it has those times.
  CHECK(heard.end_count() == 1);
  relay.Allow();
  const auto keys = Keys::Generate();
  int published = 0;
  REQUIRE(WaitFor([&] {
    pool.Publish(Signed(keys, kKind, "room", std::to_string(published++)));
    std::this_thread::sleep_for(20ms);
    return heard.event_count() > 0;
  }));
  CHECK(relay.accepted() == 1);
  const size_t requests = relay.requests().size();
  std::this_thread::sleep_for(200ms);
  CHECK(relay.requests().size() == requests);
}

TEST_CASE("Subscriptions a relay blocks wait for the next connection",
          "[nostr]") {
  FakeRelay relay;
  relay.Refuse("auth-required: log in first");
  RelayPool pool({relay.url()}, Fast());
  Heard heard;
  pool.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] { return relay.requests().size() == 1; }));
  std::this_thread::sleep_for(200ms);
  CHECK(relay.requests().size() == 1);
  CHECK(heard.close_count() == 1);
  CHECK(heard.end_count() == 0);

  relay.Allow();
  relay.DropConnections();
  REQUIRE(WaitFor([&] { return relay.requests().size() == 2; }));
  REQUIRE(WaitFor([&] { return heard.end_count() == 1; }));
}

TEST_CASE("A closed subscription doesn't come back once it's gone", "[nostr]") {
  FakeRelay relay;
  RelayPool::Timing timing = Fast();
  timing.first_retry = 100ms;
  RelayPool pool({relay.url()}, timing);
  Heard heard;
  const auto id = pool.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] { return heard.end_count() == 1; }));
  relay.Refuse("error: restarting");
  std::this_thread::sleep_for(30ms);
  pool.Unsubscribe(id);
  std::this_thread::sleep_for(250ms);
  CHECK(relay.requests().size() == 1);
}

TEST_CASE("A kind a relay blocks isn't sent to it again", "[nostr]") {
  FakeRelay relay;
  relay.Reject(kKind, "blocked: kind not allowed");
  RelayPool pool({relay.url()}, Fast());
  REQUIRE(WaitFor([&] { return pool.connected() == 1; }));
  const auto keys = Keys::Generate();
  pool.Publish(Signed(keys, kKind, "room", "first"));
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  // Lets the rejection arrive.
  std::this_thread::sleep_for(100ms);
  pool.Publish(Signed(keys, kKind, "room", "second"));
  const Event other = Signed(keys, kKind + 1, "room", "other");
  pool.Publish(other);
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  std::this_thread::sleep_for(50ms);
  REQUIRE(relay.events().size() == 2);
  CHECK(relay.events()[1] == other);
}

TEST_CASE("Unsubscribing stops delivery", "[nostr]") {
  FakeRelay relay;
  RelayPool host({relay.url()}, Fast());
  RelayPool joiner({relay.url()}, Fast());
  REQUIRE(WaitFor([&] { return host.connected() == 1; }));
  Heard heard;
  const auto id = joiner.Subscribe({RoomFilter("room")}, heard.Handlers());
  REQUIRE(WaitFor([&] { return heard.end_count() == 1; }));
  joiner.Unsubscribe(id);
  REQUIRE(WaitFor([&] { return relay.closes().size() == 1; }));
  CHECK(relay.closes()[0] == relay.requests()[0]);
  host.Publish(Signed(Keys::Generate(), kKind, "room", "late"));
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  std::this_thread::sleep_for(100ms);
  CHECK(heard.event_count() == 0);
}

TEST_CASE("A handler can unsubscribe itself", "[nostr]") {
  FakeRelay relay;
  RelayPool host({relay.url()}, Fast());
  RelayPool joiner({relay.url()}, Fast());
  REQUIRE(WaitFor([&] { return host.connected() == 1; }));
  auto heard = std::make_shared<Heard>();
  RelayPool::SubscriptionId id = 0;
  std::mutex id_mutex;
  std::unique_lock id_lock(id_mutex);
  id = joiner.Subscribe({RoomFilter("room")},
                        {[&, heard](const Event& event) {
                           {
                             std::lock_guard lock(heard->mutex);
                             heard->events.push_back(event);
                           }
                           std::lock_guard lock(id_mutex);
                           joiner.Unsubscribe(id);
                         },
                         {}});
  id_lock.unlock();
  REQUIRE(WaitFor([&] { return relay.requests().size() == 1; }));
  const auto keys = Keys::Generate();
  host.Publish(Signed(keys, kKind, "room", "one"));
  host.Publish(Signed(keys, kKind, "room", "two"));
  REQUIRE(WaitFor([&] { return relay.closes().size() == 1; }));
  std::this_thread::sleep_for(100ms);
  CHECK(heard->event_count() == 1);
}

TEST_CASE("A relay that goes silent is reconnected", "[nostr]") {
  FakeRelay relay;
  RelayPool::Timing timing = Fast();
  timing.ping_interval = 20ms;
  timing.idle_timeout = 150ms;
  RelayPool pool({relay.url()}, timing);
  REQUIRE(WaitFor([&] { return pool.connected() == 1; }));
  // Pongs keep it open.
  std::this_thread::sleep_for(300ms);
  CHECK(relay.accepted() == 1);
  relay.Mute();
  REQUIRE(WaitFor([&] { return relay.accepted() >= 2; }));
}

TEST_CASE("Relays are out of reach once connecting fails", "[nostr]") {
  CHECK(RelayPool({}, Fast()).reachable() == 0);

  FakeRelay relay(false);
  std::string closed;
  {
    closed = FakeRelay().url();
  }
  RelayPool pool({relay.url(), closed}, Fast());
  // The other is still connecting.
  REQUIRE(WaitFor([&] { return pool.reachable() == 1; }));
  relay.Answer();
  REQUIRE(WaitFor([&] { return pool.connected() == 1; }));
  CHECK(pool.reachable() == 1);
  // It's tried again before it counts as out of reach.
  relay.DropConnections();
  REQUIRE(WaitFor([&] { return relay.accepted() == 2; }));
  CHECK(pool.reachable() == 1);
}

TEST_CASE("Relays are tried again once one is back in reach", "[nostr]") {
  uint16_t port;
  {
    port = FakeRelay().port();
  }
  FakeRelay slow(false);
  RelayPool::Timing timing;
  timing.connect_timeout = 150ms;
  timing.first_retry = 100ms;
  RelayPool pool({"ws://127.0.0.1:" + std::to_string(port), slow.url()},
                 timing);
  // It's tried at 0, 0.1, 0.3, 0.7 and 1.5 s, the slow one at 0, 0.25, 0.6,
  // 1.15 and 2.1 s.
  std::this_thread::sleep_for(1350ms);
  CHECK(pool.reachable() == 0);
  FakeRelay relay(true, port);
  slow.Answer();
  REQUIRE(WaitFor([&] { return pool.connected(); }));
  CHECK(WaitFor([&] { return pool.connected() == 2; }, 300ms));
  CHECK(pool.reachable() == 2);
}

TEST_CASE("The clock is compared with the relays'", "[nostr]") {
  FakeRelay first, second, silent;
  first.TellTime(100s);
  second.TellTime(95s);
  const auto connected = [](const RelayPool& pool, size_t count) {
    return WaitFor([&] { return pool.connected() == count; });
  };
  // One relay alone may be wrong itself.
  RelayPool one({first.url(), silent.url()}, Fast());
  REQUIRE(connected(one, 2));
  CHECK_FALSE(one.clock_offset());

  RelayPool two({first.url(), second.url(), silent.url()}, Fast());
  REQUIRE(connected(two, 3));
  REQUIRE(two.clock_offset());
  CHECK(std::chrono::abs(*two.clock_offset() + 95s) <= 2s);

  // Another that agrees with this clock.
  FakeRelay right;
  right.TellTime(0s);
  RelayPool three({first.url(), second.url(), right.url()}, Fast());
  REQUIRE(connected(three, 3));
  REQUIRE(three.clock_offset());
  CHECK(std::chrono::abs(*three.clock_offset()) <= 2s);
}

TEST_CASE("Relay URLs that don't parse are left out", "[nostr]") {
  FakeRelay relay;
  RelayPool pool({"https://nos.lol", relay.url()}, Fast());
  REQUIRE(WaitFor([&] { return pool.connected() == 1; }));
}

TEST_CASE("Flushing waits for the relays to answer", "[nostr]") {
  FakeRelay relay, muted;
  RelayPool pool({relay.url(), muted.url()}, Fast());
  REQUIRE(WaitFor([&] { return pool.connected() == 2; }));
  const auto keys = Keys::Generate();
  pool.Publish(Signed(keys, kKind, "room", "last"));
  auto started = std::chrono::steady_clock::now();
  pool.Flush(5s);
  CHECK(relay.events().size() == 1);
  CHECK(muted.events().size() == 1);
  CHECK(std::chrono::steady_clock::now() - started < 2s);

  // A relay that doesn't answer holds it until the timeout.
  muted.Mute();
  std::this_thread::sleep_for(50ms);
  pool.Publish(Signed(keys, kKind, "room", "unanswered"));
  started = std::chrono::steady_clock::now();
  pool.Flush(300ms);
  CHECK(std::chrono::steady_clock::now() - started >= 300ms);
  CHECK(relay.events().size() == 2);

  // One still connecting doesn't.
  FakeRelay connecting(false);
  RelayPool pending({connecting.url()}, Fast());
  REQUIRE(WaitFor([&] { return connecting.accepted() == 1; }));
  pending.Publish(Signed(keys, kKind, "room", "queued"));
  started = std::chrono::steady_clock::now();
  pending.Flush(2s);
  CHECK(std::chrono::steady_clock::now() - started < 500ms);
}

TEST_CASE("Relay lists split on commas", "[nostr]") {
  CHECK(SplitRelayList(" wss://a, wss://b,,wss://c  ") ==
        std::vector<std::string>{"wss://a", "wss://b", "wss://c"});
  CHECK(SplitRelayList("wss://a wss://b") ==
        std::vector<std::string>{"wss://a wss://b"});
  CHECK(SplitRelayList(" , ").empty());
}

}  // namespace
}  // namespace xe::net::nostr::test
