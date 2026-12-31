/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "xenia/net/internet_transport.h"
#include "xenia/net/live_room.h"
#include "xenia/net/nostr/relay_pool.h"
#include "xenia/net/nostr/seal.h"
#include "xenia/net/nostr/testing/fake_relay.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::test {
namespace {

using namespace std::chrono_literals;
using nostr::test::FakeRelay;
using nostr::test::WaitFor;
using secure::Mac;
using PeerId = LiveRoom::PeerId;

std::span<const uint8_t> AsBytes(std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

// Host candidates only so members reach each other on this machine.
LiveRoom::Config Fast() {
  LiveRoom::Config config;
  config.hello_interval = 1s;
  config.connect_timeout = 10s;
  return config;
}

nostr::RelayPool::Timing FastRelays() {
  nostr::RelayPool::Timing timing;
  timing.first_retry = 20ms;
  timing.max_retry = 100ms;
  return timing;
}

// A room member with its own relay connections.
struct Member {
  Member(const FakeRelay& relay, std::string_view secret)
      : relays({relay.url()}, FastRelays()) {
    room = std::make_unique<LiveRoom>(
        relays, AsBytes(secret), Fast(),
        LiveRoom::Handlers{[this](PeerId peer, std::span<const uint8_t> data) {
                             std::lock_guard lock(mutex);
                             received.emplace_back(
                                 peer, std::string(data.begin(), data.end()));
                           },
                           {},
                           [this](PeerId peer) {
                             std::lock_guard lock(mutex);
                             gone.push_back(peer);
                           },
                           [this](uint16_t from, uint16_t to) {
                             std::lock_guard lock(mutex);
                             moves.emplace_back(from, to);
                           }});
  }

  size_t connected() const { return room->connected().size(); }
  bool Heard(PeerId peer, std::string_view text) {
    std::lock_guard lock(mutex);
    for (const auto& [from, data] : received) {
      if (from == peer && data == text) {
        return true;
      }
    }
    return false;
  }
  bool Lost(PeerId peer) {
    std::lock_guard lock(mutex);
    return std::find(gone.begin(), gone.end(), peer) != gone.end();
  }
  std::vector<std::pair<uint16_t, uint16_t>> Moves() {
    std::lock_guard lock(mutex);
    return moves;
  }

  std::mutex mutex;
  std::vector<std::pair<PeerId, std::string>> received;
  std::vector<PeerId> gone;
  std::vector<std::pair<uint16_t, uint16_t>> moves;
  nostr::RelayPool relays;
  std::unique_ptr<LiveRoom> room;
};

TEST_CASE("Two room members connect and exchange data", "[live_room]") {
  FakeRelay relay;
  Member a(relay, "room"), b(relay, "room");
  REQUIRE(
      WaitFor([&] { return a.connected() == 1 && b.connected() == 1; }, 15s));
  CHECK(a.room->connected()[0] == b.room->id());
  REQUIRE(a.room->Send(b.room->id(), AsBytes("to b")));
  b.room->SendAll(AsBytes("to all"));
  CHECK(WaitFor([&] { return b.Heard(a.room->id(), "to b"); }));
  CHECK(WaitFor([&] { return a.Heard(b.room->id(), "to all"); }));
}

TEST_CASE("Room members hear what others send once they connect",
          "[live_room]") {
  FakeRelay relay;
  // One side connects before the other gets its answer.
  relay.Delay(200ms);
  Member a(relay, "room"), b(relay, "room");
  std::vector<Member*> waiting{&a, &b};
  REQUIRE(WaitFor(
      [&] {
        std::erase_if(waiting, [](Member* member) {
          const auto peers = member->room->connected();
          if (peers.empty()) {
            return false;
          }
          member->room->SendAll(AsBytes("once"));
          return member->room->Send(peers[0], AsBytes("confirmed"), true);
        });
        return waiting.empty();
      },
      15s));
  std::this_thread::sleep_for(1s);
  for (const auto [member, peer] : {std::pair(&a, &b), std::pair(&b, &a)}) {
    std::lock_guard lock(member->mutex);
    const PeerId id = peer->room->id();
    CHECK(member->received == std::vector<std::pair<PeerId, std::string>>{
                                  {id, "once"}, {id, "confirmed"}});
  }
}

TEST_CASE("Three room members connect to each other", "[live_room]") {
  FakeRelay relay;
  Member a(relay, "room"), b(relay, "room"), c(relay, "room");
  REQUIRE(WaitFor(
      [&] {
        return a.connected() == 2 && b.connected() == 2 && c.connected() == 2;
      },
      20s));
  c.room->SendAll(AsBytes("from c"));
  CHECK(WaitFor([&] {
    return a.Heard(c.room->id(), "from c") && b.Heard(c.room->id(), "from c");
  }));
}

TEST_CASE("Members in two rooms together connect in both", "[live_room]") {
  FakeRelay relay;
  Member a(relay, "one"), b(relay, "one");
  std::atomic<bool> heard{false};
  LiveRoom a_two(a.relays, AsBytes("two"), Fast(), {});
  LiveRoom b_two(b.relays, AsBytes("two"), Fast(),
                 {[&](PeerId, std::span<const uint8_t> data) {
                    heard = std::string(data.begin(), data.end()) == "in two";
                  },
                  {},
                  {},
                  {}});
  REQUIRE(WaitFor(
      [&] {
        return a.connected() == 1 && b.connected() == 1 &&
               a_two.connected().size() == 1 && b_two.connected().size() == 1;
      },
      20s));
  CHECK(a.room->port() != a_two.port());
  REQUIRE(a_two.Send(b_two.id(), AsBytes("in two")));
  CHECK(WaitFor([&] { return heard.load(); }));
}

TEST_CASE("A room whose port is taken moves to another", "[live_room]") {
  FakeRelay relay;
  Member a(relay, "room");
  const uint16_t port = a.room->port();
  // Another program has it before anyone joins, over IPv4 too where a
  // dual-stack socket doesn't hold that.
  asio::io_context io;
  asio::ip::udp::socket taken(io), taken_v4(io);
  taken.open(asio::ip::udp::v6());
  taken.set_option(asio::ip::v6_only(false));
  taken.bind({asio::ip::udp::v6(), port});
  asio::error_code ignored;
  taken_v4.open(asio::ip::udp::v4());
  taken_v4.bind({asio::ip::udp::v4(), port}, ignored);
  Member b(relay, "room");
  REQUIRE(
      WaitFor([&] { return a.connected() == 1 && b.connected() == 1; }, 20s));
  CHECK(a.room->port() != port);
  // It moves on again while the next port is unusable too, such as one the
  // system reserved.
  const auto moves = a.Moves();
  REQUIRE_FALSE(moves.empty());
  CHECK(moves.front().first == port);
  for (size_t i = 1; i < moves.size(); ++i) {
    CHECK(moves[i].first == moves[i - 1].second);
  }
  CHECK(moves.back().second == a.room->port());
}

TEST_CASE("Rooms offer what a router forwards to them and their NAT",
          "[live_room]") {
  const std::string described =
      "a=ice-ufrag:abcd\r\na=ice-pwd:0123456789012345678901\r\n"
      "a=candidate:1 1 UDP 2122317823 192.168.1.2 50000 typ host\r\n"
      "a=end-of-candidates\r\na=ice-options:ice2\r\n";
  CHECK(AddForwardedCandidate(described, "203.0.113.7", 50100) ==
        "a=ice-ufrag:abcd\r\na=ice-pwd:0123456789012345678901\r\n"
        "a=candidate:1 1 UDP 2122317823 192.168.1.2 50000 typ host\r\n"
        "a=candidate:forwarded 1 UDP 1686110207 203.0.113.7 50100 typ srflx\r\n"
        "a=end-of-candidates\r\na=ice-options:ice2\r\n");
  CHECK(
      AddForwardedCandidate("a=ice-ufrag:abcd", "203.0.113.7", 50100) ==
      "a=ice-ufrag:abcd\r\n"
      "a=candidate:forwarded 1 UDP 1686110207 203.0.113.7 50100 typ srflx\r\n");

  // Peers take descriptions that carry one, unreachable here as it is.
  FakeRelay relay;
  Member a(relay, "room"), b(relay, "room");
  a.room->SetForwarded("203.0.113.7", 50100);
  b.room->SetForwarded("203.0.113.8", 50200);
  // And their NATs.
  a.room->SetNat(NatType::kSymmetric);
  REQUIRE(
      WaitFor([&] { return a.connected() == 1 && b.connected() == 1; }, 20s));
  const auto key = nostr::Derive(AsBytes("room"), "xenia room key");
  std::string said;
  for (const auto& event : relay.events()) {
    if (const auto signal = nostr::Open(key, event.content, AsBytes("23360"))) {
      said.append(signal->begin(), signal->end());
    }
  }
  CHECK(said.find("203.0.113.7 50100 typ srflx") != std::string::npos);
  CHECK(said.find("203.0.113.8 50200 typ srflx") != std::string::npos);
  CHECK(said.find(R"("nat":"symmetric")") != std::string::npos);
}

TEST_CASE("Rooms with different secrets stay apart", "[live_room]") {
  FakeRelay relay;
  Member a(relay, "one"), b(relay, "two");
  REQUIRE(WaitFor([&] { return relay.events().size() >= 2; }));
  std::this_thread::sleep_for(2s);
  CHECK(a.connected() == 0);
  CHECK(b.connected() == 0);
  CHECK_FALSE(a.room->Send(b.room->id(), AsBytes("x")));
}

TEST_CASE("A member that leaves is dropped", "[live_room]") {
  FakeRelay relay;
  Member a(relay, "room"), b(relay, "room");
  REQUIRE(
      WaitFor([&] { return a.connected() == 1 && b.connected() == 1; }, 15s));
  const PeerId b_id = b.room->id();
  b.room.reset();
  REQUIRE(WaitFor([&] { return a.Lost(b_id); }));
  CHECK(a.connected() == 0);
  CHECK_FALSE(a.room->Send(b_id, AsBytes("x")));
}

// A LAN for one transport, or shared by two when linked.
class FakeLan final : public secure::PacketTransport {
 public:
  explicit FakeLan(const Mac& mac) : mac_(mac) {}

  Mac identity() const override { return mac_; }
  uint32_t mtu() const override { return 1514; }

  int Send(std::span<const uint8_t> frame) override {
    {
      std::lock_guard lock(mutex_);
      sent_.emplace_back(frame.begin(), frame.end());
    }
    if (link_) {
      link_->Deliver(frame);
    }
    return int(frame.size());
  }

  bool Receive(std::vector<uint8_t>& frame, uint32_t timeout_ms) override {
    std::unique_lock lock(mutex_);
    cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                 [&] { return woken_ || !inbox_.empty(); });
    if (std::exchange(woken_, false) || inbox_.empty()) {
      return false;
    }
    frame = std::move(inbox_.front());
    inbox_.pop_front();
    return true;
  }

  void Wake() override {
    {
      std::lock_guard lock(mutex_);
      woken_ = true;
    }
    cv_.notify_all();
  }

  void Deliver(std::span<const uint8_t> frame) {
    {
      std::lock_guard lock(mutex_);
      inbox_.emplace_back(frame.begin(), frame.end());
    }
    cv_.notify_all();
  }

  size_t sent_count() {
    std::lock_guard lock(mutex_);
    return sent_.size();
  }

  FakeLan* link_ = nullptr;

 private:
  const Mac mac_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::vector<uint8_t>> inbox_;
  std::vector<std::vector<uint8_t>> sent_;
  bool woken_ = false;
};

constexpr Mac kBroadcast = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
constexpr Mac kMacA = {0x00, 0x22, 0x48, 0x00, 0x00, 0x0A};
constexpr Mac kMacB = {0x00, 0x22, 0x48, 0x00, 0x00, 0x0B};

std::vector<uint8_t> Frame(const Mac& to, const Mac& from,
                           std::string_view payload) {
  std::vector<uint8_t> frame(to.begin(), to.end());
  frame.insert(frame.end(), from.begin(), from.end());
  frame.push_back(0x88);
  frame.push_back(0x86);
  frame.insert(frame.end(), payload.begin(), payload.end());
  return frame;
}

std::string Payload(const std::vector<uint8_t>& frame) {
  return {frame.begin() + 14, frame.end()};
}

struct Machine {
  // In the test room |test_room| when it isn't empty. Lists sessions with
  // |title_secret| when it isn't empty.
  Machine(const FakeRelay& relay, const Mac& mac,
          std::string_view test_room = "room",
          std::string_view title_secret = "")
      : Machine(std::vector{relay.url()}, mac, test_room, title_secret) {}
  Machine(std::vector<std::string> relays, const Mac& mac,
          std::string_view test_room, std::string_view title_secret,
          LiveRoom::Config room = Fast(), std::vector<StunServer> stun = {},
          std::string version = "") {
    auto owned = std::make_unique<FakeLan>(mac);
    lan = owned.get();
    InternetConfig config;
    config.relays = std::move(relays);
    config.room = room;
    config.stun_servers = std::move(stun);
    config.test_room.assign(test_room.begin(), test_room.end());
    config.listings.title_id = 0x584109DD;
    config.listings.title_version = std::move(version);
    config.listings.title_secret.assign(title_secret.begin(),
                                        title_secret.end());
    config.warned = [this](std::string text) {
      std::lock_guard lock(mutex);
      warnings.push_back(std::move(text));
    };
    transport = OpenInternetTransport(std::move(owned), std::move(config));
  }

  size_t warning_count() {
    std::lock_guard lock(mutex);
    return warnings.size();
  }

  // Broadcasts |payload| until |other| hears it.
  bool Reaches(Machine& other, std::string_view payload,
               std::chrono::milliseconds timeout = 15s) {
    return WaitFor(
        [&] {
          transport->Send(Frame(kBroadcast, identity(), payload));
          return other.Next(payload).has_value();
        },
        timeout);
  }

  Mac identity() const { return lan->identity(); }

  // The next frame whose payload starts with |prefix|.
  std::optional<std::string> Next(std::string_view prefix,
                                  uint32_t timeout_ms = 100) {
    std::vector<uint8_t> frame;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      if (transport->Receive(frame, 20) && Payload(frame).starts_with(prefix)) {
        return Payload(frame);
      }
    }
    return std::nullopt;
  }

  std::mutex mutex;
  std::vector<std::string> warnings;
  FakeLan* lan;
  std::unique_ptr<secure::PacketTransport> transport;
};

TEST_CASE("The player is told when the clock is off", "[live_room]") {
  FakeRelay first, second;
  const std::vector<std::string> relays{first.url(), second.url()};
  first.TellTime(-20s);
  second.TellTime(-20s);
  {
    Machine close(relays, kMacA, "room", "");
    REQUIRE(WaitFor([&] {
      return first.requests().size() == 1 && second.requests().size() == 1;
    }));
    std::this_thread::sleep_for(1s);
    CHECK(close.warning_count() == 0);
  }
  first.TellTime(100s);
  second.TellTime(100s);
  Machine slow(relays, kMacB, "room", "");
  REQUIRE(WaitFor([&] { return slow.warning_count() == 1; }));
  std::this_thread::sleep_for(1s);
  std::lock_guard lock(slow.mutex);
  REQUIRE(slow.warnings.size() == 1);
  CHECK(slow.warnings[0].find("slow") != std::string::npos);
}

// A room member at an address that goes nowhere.
struct Stranger {
  Stranger(const FakeRelay& relay, std::span<const uint8_t> secret)
      : relays({relay.url()}, FastRelays()),
        tag(nostr::ToHex(nostr::Derive(secret, "xenia room tag"))),
        key(nostr::Derive(secret, "xenia room key")) {}

  void Hello(std::string_view from) {
    Send(R"({"t":"hello","from":")" + std::string(from) + R"("})");
  }

  void Offer(std::string_view from) {
    Send(R"({"t":"offer","from":")" + std::string(from) +
         R"(","sdp":"a=ice-ufrag:abcd\r\n)"
         R"(a=ice-pwd:0123456789012345678901\r\n)"
         R"(a=candidate:1 1 UDP 2122317823 192.0.2.1 50000 typ host\r\n)"
         R"(a=end-of-candidates\r\n"})");
  }

  void Send(const std::string& signal) {
    nostr::Event event;
    event.created_at = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count();
    event.kind = 23360;
    event.tags = {{"x", tag}};
    event.content = nostr::Seal(key, AsBytes(signal), AsBytes("23360"));
    nostr::Sign(event, keys);
    relays.Publish(event);
  }

  nostr::RelayPool relays;
  const nostr::Keys keys = nostr::Keys::Generate();
  const std::string tag;
  const nostr::Bytes32 key;
};

TEST_CASE("The player is told once of peers that can't connect",
          "[live_room]") {
  FakeRelay relay;
  LiveRoom::Config room = Fast();
  room.connect_timeout = 500ms;
  room.hello_interval = 1h;
  Machine machine({relay.url()}, kMacA, "room", "", room);
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  Stranger stranger(relay, AsBytes("room"));
  stranger.Offer("00000000000000a1");
  stranger.Offer("00000000000000a2");
  // The hello and an answer to each offer.
  REQUIRE(WaitFor([&] { return relay.events().size() == 5; }));
  REQUIRE(WaitFor([&] { return machine.warning_count() == 1; }));
  std::this_thread::sleep_for(2s);
  CHECK(machine.warning_count() == 1);
}

TEST_CASE("The player is told of blocked UDP unless the PC is offline",
          "[live_room]") {
  FakeRelay relay;
  const std::vector<StunServer> nowhere{{"127.0.0.1", 1}};
  Machine offline({"ws://127.0.0.1:1"}, kMacB, "room", "", Fast(), nowhere);
  Machine online({relay.url()}, kMacA, "room", "", Fast(), nowhere);
  REQUIRE(WaitFor([&] { return online.warning_count() == 1; }));
  std::this_thread::sleep_for(1s);
  CHECK(online.warning_count() == 1);
  CHECK(offline.warning_count() == 0);
}

TEST_CASE("Room members join the LAN", "[live_room]") {
  FakeRelay relay;
  Machine a(relay, kMacA), b(relay, kMacB);
  CHECK(a.transport->identity() == kMacA);
  // Broadcasts go to the LAN and the room.
  REQUIRE(WaitFor(
      [&] {
        a.transport->Send(Frame(kBroadcast, kMacA, "hello"));
        return b.Next("hello").has_value();
      },
      15s));
  CHECK(a.lan->sent_count() > 0);
  CHECK(b.transport->OnLan(kMacA));

  // B heard A through the room so its answer goes there and not to its LAN.
  const size_t b_lan_sent = b.lan->sent_count();
  b.transport->Send(Frame(kMacA, kMacB, "answer"));
  CHECK(a.Next("answer", 5000) == "answer");
  CHECK(b.lan->sent_count() == b_lan_sent);

  // Frames for machines the room hasn't seen stay on the LAN.
  const Mac stranger = {0x00, 0x22, 0x48, 0x00, 0x00, 0x0C};
  a.transport->Send(Frame(stranger, kMacA, "lan"));
  CHECK_FALSE(b.Next("lan", 300));

  // The LAN's own frames still arrive.
  CHECK_FALSE(a.transport->OnLan(stranger));
  a.lan->Deliver(Frame(kMacA, stranger, "local"));
  CHECK(a.Next("local", 1000) == "local");
  CHECK(a.transport->OnLan(stranger));

  // Wake ends a Receive early.
  std::thread waker([&] {
    std::this_thread::sleep_for(50ms);
    a.transport->Wake();
  });
  std::vector<uint8_t> frame;
  const auto start = std::chrono::steady_clock::now();
  CHECK_FALSE(a.transport->Receive(frame, 5000));
  CHECK(std::chrono::steady_clock::now() - start < 2s);
  waker.join();
}

TEST_CASE("Machines on both the LAN and the room are heard once",
          "[live_room]") {
  FakeRelay relay;
  Machine a(relay, kMacA), b(relay, kMacB);
  REQUIRE(WaitFor(
      [&] {
        a.transport->Send(Frame(kBroadcast, kMacA, "probe"));
        return b.Next("probe").has_value();
      },
      15s));
  a.lan->link_ = b.lan;
  b.lan->link_ = a.lan;
  // Only the LAN carries this one, which tells B that A is on it.
  const Mac stranger = {0x00, 0x22, 0x48, 0x00, 0x00, 0x0C};
  a.transport->Send(Frame(stranger, kMacA, "lan"));
  REQUIRE(b.Next("lan", 2000));
  while (b.Next("probe", 300)) {
  }
  a.transport->Send(Frame(kBroadcast, kMacA, "once"));
  CHECK(b.Next("once", 2000) == "once");
  CHECK_FALSE(b.Next("once", 1000));
}

KeyId SessionId(uint8_t n) { return {0x80, n, 0, 0, 0, 0, 0, 0}; }
constexpr Key kSessionKey = {1, 2,  3,  4,  5,  6,  7,  8,
                             9, 10, 11, 12, 13, 14, 15, 16};

// What the room of a Live session shares.
std::vector<uint8_t> SessionSecret(const KeyId& id) {
  std::vector<uint8_t> secret(id.begin(), id.end());
  secret.insert(secret.end(), kSessionKey.begin(), kSessionKey.end());
  return secret;
}

TEST_CASE("Machines in the same Live session reach each other", "[live_room]") {
  FakeRelay relay;
  Machine a(relay, kMacA, ""), b(relay, kMacB, "");
  a.transport->JoinSession(SessionId(1), kSessionKey);
  b.transport->JoinSession(SessionId(1), kSessionKey);
  REQUIRE(a.Reaches(b, "hello"));
  REQUIRE(b.Reaches(a, "back"));
  CHECK_FALSE(a.transport->OnLan(kMacB));
  CHECK_FALSE(b.transport->OnLan(kMacA));

  // Once B leaves, A's frames no longer reach it.
  b.transport->LeaveSession(SessionId(1));
  while (b.Next("hello", 300)) {
  }
  a.transport->Send(Frame(kBroadcast, kMacA, "gone"));
  CHECK_FALSE(b.Next("gone", 1000));

  // And it can come back.
  b.transport->JoinSession(SessionId(1), kSessionKey);
  CHECK(a.Reaches(b, "again"));

  // A counts as on the LAN once it's heard there.
  CHECK_FALSE(b.transport->OnLan(kMacA));
  b.lan->Deliver(Frame(kMacB, kMacA, "lan"));
  REQUIRE(b.Next("lan", 1000));
  CHECK(b.transport->OnLan(kMacA));
}

TEST_CASE("The player is told when a session closes on someone connecting",
          "[live_room]") {
  FakeRelay relay;
  LiveRoom::Config room = Fast();
  room.hello_interval = 1h;
  Machine machine({relay.url()}, kMacA, "", "", room);
  const KeyId id = SessionId(1);
  machine.transport->JoinSession(id, kSessionKey);
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  Stranger stranger(relay, SessionSecret(id));
  stranger.Offer("00000000000000a1");
  // The hello, the offer and the answer.
  REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  // The room tells why someone it heard doesn't connect.
  machine.transport->Unanswered(id);
  std::this_thread::sleep_for(1s);
  CHECK(machine.warning_count() == 0);
  machine.transport->LeaveSession(id);
  CHECK(WaitFor([&] { return machine.warning_count() == 1; }));
}

TEST_CASE("Sessions close quietly on members that never answered",
          "[live_room]") {
  FakeRelay relay;
  LiveRoom::Config room = Fast();
  room.hello_interval = 1h;
  // The larger ID offers.
  room.id = 0xB1;
  Machine machine({relay.url()}, kMacA, "", "", room);
  machine.transport->JoinSession(SessionId(1), kSessionKey);
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  Stranger stranger(relay, SessionSecret(SessionId(1)));
  stranger.Hello("00000000000000a1");
  // Both hellos and the offer.
  REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  machine.transport->LeaveSession(SessionId(1));
  std::this_thread::sleep_for(1s);
  CHECK(machine.warning_count() == 0);
}

TEST_CASE("Sessions close quietly on members that another one reaches",
          "[live_room]") {
  FakeRelay relay;
  LiveRoom::Config room = Fast();
  room.hello_interval = 1h;
  Machine a({relay.url()}, kMacA, "", "", room);
  room.id = 0xB1;
  Machine b({relay.url()}, kMacB, "", "", room);
  a.transport->JoinSession(SessionId(1), kSessionKey);
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  b.transport->JoinSession(SessionId(1), kSessionKey);
  REQUIRE(a.Reaches(b, "hello"));

  Stranger again(relay, SessionSecret(SessionId(2)));
  const auto signals = [&] {
    return std::ranges::count_if(relay.events(), [&](const auto& event) {
      return event.tags[0][1] == again.tag;
    });
  };
  a.transport->JoinSession(SessionId(2), kSessionKey);
  REQUIRE(WaitFor([&] { return signals() == 1; }));
  again.Offer("00000000000000b1");
  REQUIRE(WaitFor([&] { return signals() == 3; }));
  a.transport->LeaveSession(SessionId(2));
  std::this_thread::sleep_for(1s);
  CHECK(a.warning_count() == 0);
}

TEST_CASE("The player is told when nobody in a session answers",
          "[live_room]") {
  FakeRelay relay;
  Machine a(relay, kMacA, ""), b(relay, kMacB, "");
  Machine offline({"ws://127.0.0.1:1"}, {0x00, 0x22, 0x48, 0x00, 0x00, 0x0C},
                  "", "", Fast());
  offline.transport->JoinSession(SessionId(1), kSessionKey);
  offline.transport->Unanswered(SessionId(1));
  a.transport->Unanswered(SessionId(1));
  a.transport->JoinSession(SessionId(1), kSessionKey);
  b.transport->JoinSession(SessionId(1), kSessionKey);
  REQUIRE(a.Reaches(b, "hello"));
  // Another member is there, so only that machine left.
  a.transport->Unanswered(SessionId(1));
  std::this_thread::sleep_for(1s);
  CHECK(a.warning_count() == 0);
  CHECK(offline.warning_count() == 0);

  b.transport->JoinSession(SessionId(2), kSessionKey);
  b.transport->Unanswered(SessionId(2));
  CHECK(WaitFor([&] { return b.warning_count() == 1; }));
  // Leaving sessions whose members connected, or that had none, is no news.
  a.transport->LeaveSession(SessionId(1));
  b.transport->LeaveSession(SessionId(2));
  std::this_thread::sleep_for(1s);
  CHECK(a.warning_count() == 0);
  CHECK(b.warning_count() == 1);
}

TEST_CASE("Different Live sessions stay apart", "[live_room]") {
  FakeRelay relay;
  Machine a(relay, kMacA, ""), b(relay, kMacB, "");
  a.transport->JoinSession(SessionId(1), kSessionKey);
  b.transport->JoinSession(SessionId(2), kSessionKey);
  CHECK_FALSE(a.Reaches(b, "hello", 3s));
}

TEST_CASE("A machine in two shared rooms hears each broadcast once",
          "[live_room]") {
  FakeRelay relay;
  Machine a(relay, kMacA), b(relay, kMacB);
  REQUIRE(a.Reaches(b, "probe"));
  a.transport->JoinSession(SessionId(1), kSessionKey);
  b.transport->JoinSession(SessionId(1), kSessionKey);
  // Gives the session's room time to connect alongside the test room.
  std::this_thread::sleep_for(3s);
  while (b.Next("probe", 300)) {
  }
  a.transport->Send(Frame(kBroadcast, kMacA, "once"));
  CHECK(b.Next("once", 2000) == "once");
  CHECK_FALSE(b.Next("once", 1000));
}

TEST_CASE("Machines find the sessions others list", "[live_room]") {
  using Details = std::vector<std::vector<uint8_t>>;
  FakeRelay relay;
  relay.Store();
  Machine a(relay, kMacA, "", "secret"), b(relay, kMacB, "", "secret");
  a.transport->ListSession(SessionId(1), {{1, 0, 1, 0}, {4, 2}});
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  std::mutex mutex;
  std::optional<Details> found;
  b.transport->SearchSessions([&](Details details) {
    std::lock_guard lock(mutex);
    found = std::move(details);
  });
  REQUIRE(WaitFor([&] {
    std::lock_guard lock(mutex);
    return found.has_value();
  }));
  CHECK(*found == Details{{4, 2}});

  // Without the title's secret nothing is listed or searched.
  Machine c(relay, {0x00, 0x22, 0x48, 0x00, 0x00, 0x0C}, "");
  c.transport->ListSession(SessionId(2), {{1, 0, 1, 0}, {5}});
  bool searched = false;
  c.transport->SearchSessions(
      [&](Details details) { searched = details.empty(); });
  CHECK(searched);
  std::this_thread::sleep_for(500ms);
  CHECK(relay.events().size() == 1);
}

TEST_CASE("The player is told of another version once a session is left early",
          "[live_room]") {
  FakeRelay relay;
  relay.Store();
  const std::vector<std::string> relays{relay.url()};
  Machine host(relays, kMacA, "", "secret", Fast(), {}, "1.0.0.5");
  for (uint8_t n : {1, 2}) {
    host.transport->ListSession(SessionId(n), {{1, 0, 1, 0}, {n}});
  }
  host.transport->JoinSession(SessionId(1), kSessionKey);
  const auto find = [](Machine& machine) {
    std::atomic<size_t> found{0};
    REQUIRE(WaitFor([&] {
      std::atomic<bool> done{false};
      machine.transport->SearchSessions([&](auto details) {
        found = details.size();
        done = true;
      });
      return WaitFor([&] { return done.load(); }) && found == 2;
    }));
  };

  Machine same(relays, kMacB, "", "secret", Fast(), {}, "1.0.0.5");
  find(same);
  same.transport->JoinSession(SessionId(1), kSessionKey);
  REQUIRE(same.Reaches(host, "same"));
  same.transport->LeaveSession(SessionId(1));

  Machine older(relays, {0x00, 0x22, 0x48, 0x00, 0x00, 0x0C}, "", "secret",
                Fast(), {}, "1.0.0.4");
  find(older);
  // Versions are no reason not to connect at all.
  older.transport->JoinSession(SessionId(2), kSessionKey);
  older.transport->LeaveSession(SessionId(2));
  older.transport->JoinSession(SessionId(1), kSessionKey);
  REQUIRE(older.Reaches(host, "older"));
  std::this_thread::sleep_for(1s);
  CHECK(older.warning_count() == 0);
  older.transport->LeaveSession(SessionId(1));
  REQUIRE(WaitFor([&] { return older.warning_count() == 1; }));
  {
    std::lock_guard lock(older.mutex);
    CHECK(older.warnings[0].find("1.0.0.5") != std::string::npos);
    CHECK(older.warnings[0].find("1.0.0.4") != std::string::npos);
  }
  CHECK(same.warning_count() == 0);
}

TEST_CASE("A machine that goes closes its listings at once", "[live_room]") {
  FakeRelay relay;
  Machine a(relay, kMacA, "", "secret");
  a.transport->ListSession(SessionId(1), {{1, 0, 1, 0}, {4, 2}});
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  a.transport.reset();
  REQUIRE(relay.events().size() == 2);
  CHECK(relay.events()[1].content.empty());
}

TEST_CASE("A machine that leaves without going closes its listings",
          "[live_room]") {
  FakeRelay relay;
  Machine a(relay, kMacA, "", "secret");
  a.transport->ListSession(SessionId(1), {{1, 0, 1, 0}, {4, 2}});
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  LeaveInternet(2s);
  REQUIRE(relay.events().size() == 2);
  CHECK(relay.events()[1].content.empty());

  // It lists and joins nothing more.
  a.transport->ListSession(SessionId(2), {{1, 0, 1, 0}, {5}});
  a.transport->JoinSession(SessionId(3), kSessionKey);
  std::this_thread::sleep_for(500ms);
  CHECK(relay.events().size() == 2);
  CHECK(relay.requests().empty());
}

}  // namespace
}  // namespace xe::net::test
