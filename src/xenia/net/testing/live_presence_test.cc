/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "xenia/net/live_directory.h"
#include "xenia/net/live_presence.h"
#include "xenia/net/testing/test_lan.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::secure::test {
namespace {

using presence::Answer;
using presence::Invite;
using presence::User;

// What XNet calls a service with while online, here without QoS listeners.
XNetService::Context At(const Mac& machine, uint64_t now,
                        std::vector<Frame>& outbound,
                        TestTransport& transport) {
  static const std::map<KeyId, QosListening> qos_listens;
  return {machine, true, now, outbound, qos_listens, transport};
}

User MakeUser(uint64_t xuid, std::string gamertag) {
  User user;
  user.xuid = xuid;
  user.gamertag = std::move(gamertag);
  user.state = 1;
  return user;
}

// What a console's handlers were called with. Handlers run on XNet's worker.
struct Heard {
  std::mutex mutex;
  std::vector<std::pair<User, bool>> presence;
  // Whether the last presence was of a user on the LAN.
  bool on_lan = false;
  std::vector<Invite> invites;
  std::vector<Answer> answers;

  LivePresence::Handlers Handlers() {
    return {[this](const User& user, bool online, bool user_on_lan) {
              std::lock_guard lock(mutex);
              presence.emplace_back(user, online);
              on_lan = user_on_lan;
            },
            [this](const Invite& invite) {
              std::lock_guard lock(mutex);
              invites.push_back(invite);
            },
            [this](const Answer& answer) {
              std::lock_guard lock(mutex);
              answers.push_back(answer);
            }};
  }
  template <typename T>
  T Get(T Heard::* field) {
    std::lock_guard lock(mutex);
    return this->*field;
  }
};

// Consoles whose presence services the test runs itself, on a clock of its
// own.
struct Desk {
  struct Console {
    Mac machine{};
    Heard heard;
    std::unique_ptr<LivePresence> service =
        std::make_unique<LivePresence>(heard.Handlers());
    // Frames it sends that get lost.
    int dropping = 0;
    int sent = 0;
  };

  uint64_t now = 1000;
  // Every console's, which goes nowhere.
  TestTransport transport{std::make_shared<Wire>(), 0};
  std::vector<std::unique_ptr<Console>> consoles;
  // Hands consoles their own broadcasts too.
  bool loopback = false;

  Console& Add() {
    auto console = std::make_unique<Console>();
    console->machine = {2, 0, 0, 0, 0, uint8_t(consoles.size() + 1)};
    consoles.push_back(std::move(console));
    return *consoles.back();
  }

  void Run(uint64_t ms) {
    for (uint64_t ran = 0; ran < ms; ran += 25) {
      now += 25;
      for (auto& console : consoles) {
        std::vector<Frame> outbound;
        console->service->Tick(At(console->machine, now, outbound, transport));
        Deliver(*console, std::move(outbound));
      }
    }
  }

  void Deliver(Console& from, std::vector<Frame> frames) {
    for (const auto& frame : frames) {
      CHECK(frame.source == from.machine);
      ++from.sent;
      if (from.dropping > 0) {
        --from.dropping;
        continue;
      }
      for (auto& to : consoles) {
        if ((to.get() == &from && !loopback) ||
            !(frame.broadcast || frame.destination == to->machine)) {
          continue;
        }
        std::vector<Frame> outbound;
        CHECK(to->service->Receive(At(to->machine, now, outbound, transport),
                                   frame));
        Deliver(*to, std::move(outbound));
      }
    }
  }
};

}  // namespace

TEST_CASE("Live presence records read the same on every console",
          "[net][live][presence]") {
  const Block nonce{1, 2, 3, 4, 5, 6, 7, 8};
  User alice = MakeUser(0x0009000000000001, "Alice");
  alice.state = 0x13;
  alice.session = {0x80, 1, 2, 3, 4, 5, 6, 7};
  // An indie game, which runs as the XNA title launcher.
  alice.title_id = 0x584E07D2;
  alice.game_title_id = 0x58550001;
  alice.rich_presence = u"Racing \u00DCber Land";
  alice.session_info = {9, 8, 7};
  const User bob = MakeUser(0x0009000000000002, "Bob");
  const std::vector<User> users{alice, bob};

  const auto beacon = presence::EncodeBeacon(nonce, users);
  REQUIRE(beacon);
  const auto header = presence::Peek(*beacon);
  REQUIRE(header);
  CHECK(header->kind == presence::Kind::kBeacon);
  CHECK(header->nonce == nonce);
  CHECK(presence::DecodeBeacon(*beacon) == users);
  const auto empty = presence::EncodeBeacon(nonce, {});
  REQUIRE(empty);
  CHECK(presence::DecodeBeacon(*empty) == std::vector<User>{});

  Invite invite;
  invite.inviter = alice.xuid;
  invite.invitee = bob.xuid;
  invite.gamertag = alice.gamertag;
  invite.title_id = alice.title_id;
  invite.game_title_id = alice.game_title_id;
  invite.session = alice.session;
  invite.text = u"Join me";
  invite.session_info = {1, 2, 3, 4};
  const auto invite_wire = presence::EncodeInvite(nonce, 0, invite);
  REQUIRE(invite_wire);
  CHECK(presence::Peek(*invite_wire)->kind == presence::Kind::kInvite);
  CHECK(presence::DecodeInvite(*invite_wire) == invite);
  CHECK(presence::EncodeInvite(nonce, 1, invite) != invite_wire);
  CHECK(presence::DecodeInvite(*presence::EncodeInvite(nonce, 1, invite)) ==
        invite);

  const Answer answer{bob.xuid, alice.xuid, alice.session, true};
  const auto answer_wire = presence::EncodeAnswer(nonce, 2, answer);
  REQUIRE(answer_wire);
  CHECK(presence::Peek(*answer_wire)->kind == presence::Kind::kAnswer);
  CHECK(presence::DecodeAnswer(*answer_wire) == answer);

  // Each record decodes only as what it is, and only whole.
  CHECK_FALSE(presence::DecodeInvite(*beacon));
  CHECK_FALSE(presence::DecodeBeacon(*invite_wire));
  CHECK_FALSE(presence::DecodeAnswer(*invite_wire));
  for (const auto* wire : {&*beacon, &*invite_wire, &*answer_wire}) {
    for (size_t size = 0; size < wire->size(); ++size) {
      const auto part = std::span(*wire).first(size);
      CHECK_FALSE((presence::DecodeBeacon(part) ||
                   presence::DecodeInvite(part) ||
                   presence::DecodeAnswer(part)));
    }
  }
  // Other records of XNet aren't presence.
  CHECK_FALSE(presence::Peek(directory::EncodeQuery({}, nonce, 0)));
  CHECK_FALSE(directory::Peek(*beacon));
  CHECK_FALSE(PeekQos(*beacon));
}

TEST_CASE("Live presence records carry session info for other editions",
          "[net][live][presence]") {
  const Block nonce{1, 2, 3, 4, 5, 6, 7, 8};
  // What consoles that stop at the record's size read.
  const auto record = [](std::span<const uint8_t> wire) {
    return wire.first(4 + (wire[6] | size_t(wire[7]) << 8));
  };

  User alice = MakeUser(1, "Alice");
  alice.session_info = {9, 8, 7};
  const User bob = MakeUser(2, "Bob");
  const std::vector<User> older{alice, bob, alice};
  auto users = older;
  users[0].title_session_info = {6, 5, 4, 3};
  users[2].title_session_info = {2, 1};
  const auto beacon = presence::EncodeBeacon(nonce, users);
  REQUIRE(beacon);
  CHECK(presence::DecodeBeacon(*beacon) == users);
  CHECK(presence::DecodeBeacon(record(*beacon)) == older);
  CHECK(std::ranges::equal(record(*beacon),
                           *presence::EncodeBeacon(nonce, older)));

  Invite invite;
  invite.inviter = 1;
  invite.invitee = 2;
  invite.session_info = {1, 2, 3, 4};
  const Invite older_invite = invite;
  invite.title_session_info = {5, 6};
  const auto wire = presence::EncodeInvite(nonce, 0, invite);
  REQUIRE(wire);
  CHECK(presence::DecodeInvite(*wire) == invite);
  CHECK(presence::DecodeInvite(record(*wire)) == older_invite);
  CHECK(std::ranges::equal(record(*wire),
                           *presence::EncodeInvite(nonce, 0, older_invite)));

  // Whatever else follows a record leaves it as it is.
  auto longer = *presence::EncodeInvite(nonce, 0, older_invite);
  longer.insert(longer.end(), 7, 0xFF);
  CHECK(presence::DecodeInvite(longer) == older_invite);
}

TEST_CASE("Live presence records refuse fields over their limits",
          "[net][live][presence]") {
  const Block nonce{};
  const User user = MakeUser(1, "Alice");
  CHECK(presence::EncodeBeacon(nonce, std::vector<User>(4, user)));
  CHECK_FALSE(presence::EncodeBeacon(nonce, std::vector<User>(5, user)));

  auto edited = user;
  edited.gamertag = std::string(15, 'a');
  CHECK(presence::EncodeBeacon(nonce, std::vector{edited}));
  edited.gamertag += 'a';
  CHECK_FALSE(presence::EncodeBeacon(nonce, std::vector{edited}));
  edited = user;
  edited.rich_presence = std::u16string(63, u'a');
  CHECK(presence::EncodeBeacon(nonce, std::vector{edited}));
  edited.rich_presence += u'a';
  CHECK_FALSE(presence::EncodeBeacon(nonce, std::vector{edited}));
  edited = user;
  edited.session_info.resize(128);
  CHECK(presence::EncodeBeacon(nonce, std::vector{edited}));
  edited.session_info.resize(129);
  CHECK_FALSE(presence::EncodeBeacon(nonce, std::vector{edited}));
  edited = user;
  edited.title_session_info.resize(128);
  CHECK(presence::EncodeBeacon(nonce, std::vector{edited}));
  edited.title_session_info.resize(129);
  CHECK_FALSE(presence::EncodeBeacon(nonce, std::vector{edited}));

  Invite invite;
  invite.text = std::u16string(255, u'a');
  CHECK(presence::EncodeInvite(nonce, 0, invite));
  invite.text += u'a';
  CHECK_FALSE(presence::EncodeInvite(nonce, 0, invite));
  invite.text.clear();
  invite.title_session_info.resize(129);
  CHECK_FALSE(presence::EncodeInvite(nonce, 0, invite));

  // The most a console publishes goes out in one frame.
  User largest = user;
  largest.gamertag = std::string(15, 'a');
  largest.rich_presence = std::u16string(63, u'a');
  largest.session_info =
      presence::SealSessionInfo({}, std::vector<uint8_t>(60));
  largest.title_session_info = largest.session_info;
  const auto beacon =
      presence::EncodeBeacon(nonce, std::vector<User>(4, largest));
  REQUIRE(beacon);
  CHECK(28 + beacon->size() <= 1500);
}

TEST_CASE("Live presence seals session info for consoles of its title",
          "[net][live][presence]") {
  const RegistrationKeys keys{{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14},
                              {21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
                               33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43}};
  auto other = keys;
  other.authentication[0] ^= 1;
  std::vector<uint8_t> info(60);
  for (size_t i = 0; i < info.size(); ++i) {
    info[i] = uint8_t(i);
  }
  const auto sealed = presence::SealSessionInfo(keys, info);
  CHECK(sealed.size() <= presence::kSessionInfoLimit);
  CHECK(std::ranges::search(sealed, std::span(info).first(8)).empty());
  CHECK(presence::SealSessionInfo(keys, info) != sealed);
  CHECK(presence::OpenSessionInfo(keys, sealed) == info);
  CHECK_FALSE(presence::OpenSessionInfo(other, sealed));
  auto tampered = sealed;
  tampered[10] ^= 1;
  CHECK_FALSE(presence::OpenSessionInfo(keys, tampered));
  CHECK_FALSE(presence::OpenSessionInfo(keys, {}));

  // Every edition of a title derives the same keys, and no other title does.
  const auto shared = presence::SealSessionInfo(DeriveTitle(0x12345678), info);
  CHECK(presence::OpenSessionInfo(DeriveTitle(0x12345678), shared) == info);
  CHECK_FALSE(presence::OpenSessionInfo(DeriveTitle(0x12345679), shared));
  CHECK_FALSE(presence::OpenSessionInfo(keys, shared));
}

TEST_CASE("Live presence reaches the other consoles", "[net][live][presence]") {
  Desk desk;
  desk.loopback = true;
  auto& a = desk.Add();
  auto& b = desk.Add();
  User alice = MakeUser(0x0009000000000001, "Alice");
  REQUIRE(a.service->Publish({alice}));
  desk.Run(50);
  CHECK(b.heard.presence == std::vector{std::pair(alice, true)});
  // Not its own users, even when its broadcasts come back, late ones too.
  CHECK(a.heard.presence.empty());
  Frame late;
  late.source = a.machine;
  late.broadcast = true;
  late.payload = *presence::EncodeBeacon({}, std::vector{MakeUser(5, "Eve")});
  std::vector<Frame> outbound;
  CHECK(a.service->Receive(At(a.machine, desk.now, outbound, desk.transport),
                           late));
  CHECK(a.heard.presence.empty());

  // A change goes out at once, and only changes are reported.
  alice.state = 3;
  alice.rich_presence = u"In a lobby";
  REQUIRE(a.service->Publish({alice}));
  desk.Run(300);
  CHECK(b.heard.presence.size() == 2);
  CHECK(b.heard.presence.back() == std::pair(alice, true));
  desk.Run(5000);
  CHECK(b.heard.presence.size() == 2);

  // A user both consoles publish is neither's to report.
  REQUIRE(b.service->Publish({alice}));
  desk.Run(5000);
  CHECK(a.heard.presence.empty());
}

TEST_CASE("Live presence beacons a burst of changes at a steady pace",
          "[net][live][presence]") {
  Desk desk;
  auto& a = desk.Add();
  auto& b = desk.Add();
  User alice = MakeUser(1, "Alice");
  for (int i = 0; i < 40; ++i) {
    alice.state = 1 + 2 * (i % 2);
    REQUIRE(a.service->Publish({alice}));
    desk.Run(25);
  }
  CHECK(a.sent <= 5);
  desk.Run(300);
  CHECK(b.heard.presence.back() == std::pair(alice, true));
}

TEST_CASE("Live presence reports users that leave", "[net][live][presence]") {
  Desk desk;
  auto& a = desk.Add();
  auto& b = desk.Add();
  const User alice = MakeUser(1, "Alice"), bob = MakeUser(2, "Bob");
  REQUIRE(a.service->Publish({alice, bob}));
  desk.Run(50);
  REQUIRE(b.heard.presence.size() == 2);

  REQUIRE(a.service->Publish({alice}));
  desk.Run(300);
  CHECK(b.heard.presence.size() == 3);
  CHECK(b.heard.presence.back() == std::pair(bob, false));

  // The last one leaving is told even when a beacon is lost.
  a.dropping = 1;
  REQUIRE(a.service->Publish({}));
  desk.Run(1000);
  CHECK(b.heard.presence.size() == 4);
  CHECK(b.heard.presence.back() == std::pair(alice, false));
  // Nothing goes out for a console with no users.
  const int sent = a.sent;
  desk.Run(5000);
  CHECK(a.sent == sent);
}

TEST_CASE("Live presence tells whether users are on the LAN",
          "[net][live][presence]") {
  Desk desk;
  auto& a = desk.Add();
  auto& b = desk.Add();
  const User alice = MakeUser(1, "Alice");
  desk.transport.SetOnLan(false);
  REQUIRE(a.service->Publish({alice}));
  desk.Run(50);
  REQUIRE(b.heard.presence.size() == 1);
  CHECK_FALSE(b.heard.on_lan);

  // Turning up on the LAN is reported although the user is the same.
  desk.transport.SetOnLan(true);
  desk.Run(5000);
  CHECK(b.heard.presence.size() == 2);
  CHECK(b.heard.presence.back() == std::pair(alice, true));
  CHECK(b.heard.on_lan);
}

TEST_CASE("Live presence times out consoles that fall silent",
          "[net][live][presence]") {
  Desk desk;
  auto& a = desk.Add();
  auto& b = desk.Add();
  const User alice = MakeUser(1, "Alice");
  REQUIRE(a.service->Publish({alice}));
  desk.Run(25);
  REQUIRE(b.heard.presence.size() == 1);
  a.dropping = 1000;
  desk.Run(6500);
  CHECK(b.heard.presence.size() == 1);
  desk.Run(1000);
  CHECK(b.heard.presence.back() == std::pair(alice, false));
  // And it comes back with its next beacon.
  a.dropping = 0;
  desk.Run(2000);
  CHECK(b.heard.presence.back() == std::pair(alice, true));
}

TEST_CASE("Live presence sends invites to the invitee's console once",
          "[net][live][presence]") {
  Desk desk;
  auto& a = desk.Add();
  auto& b = desk.Add();
  auto& c = desk.Add();
  REQUIRE(a.service->Publish({MakeUser(1, "Alice")}));
  REQUIRE(b.service->Publish({MakeUser(2, "Bob")}));
  REQUIRE(c.service->Publish({MakeUser(3, "Carol")}));
  desk.Run(50);

  Invite invite;
  invite.inviter = 1;
  invite.invitee = 2;
  invite.gamertag = "Alice";
  invite.session = {0x80, 1};
  invite.title_id = 0x41560817;
  REQUIRE(a.service->SendInvite(invite));
  desk.Run(1000);
  CHECK(b.heard.invites == std::vector{invite});
  CHECK(c.heard.invites.empty());

  // Copies make up for lost ones.
  invite.text = u"Again";
  a.dropping = 2;
  REQUIRE(a.service->SendInvite(invite));
  desk.Run(1000);
  CHECK(b.heard.invites.size() == 2);
  CHECK(b.heard.invites.back() == invite);

  // Only to users a console publishes.
  CHECK_FALSE(a.service->SendInvite({1, 9}));
  REQUIRE(a.service->SendInvite(invite));
  REQUIRE(b.service->Publish({}));
  desk.Run(1000);
  CHECK(b.heard.invites.size() == 2);
}

TEST_CASE("Live presence sends answers to the inviter's console once",
          "[net][live][presence]") {
  Desk desk;
  auto& a = desk.Add();
  auto& b = desk.Add();
  auto& c = desk.Add();
  REQUIRE(a.service->Publish({MakeUser(1, "Alice")}));
  REQUIRE(b.service->Publish({MakeUser(2, "Bob")}));
  REQUIRE(c.service->Publish({MakeUser(3, "Carol")}));
  desk.Run(50);

  const Answer answer{2, 1, {0x80, 1}, true};
  b.dropping = 1;
  REQUIRE(b.service->SendAnswer(answer));
  desk.Run(1000);
  CHECK(a.heard.answers == std::vector{answer});
  CHECK(c.heard.answers.empty());
  CHECK_FALSE(b.service->SendAnswer({2, 9}));
}

TEST_CASE("Live presence lets handlers call it", "[net][live][presence]") {
  Desk desk;
  auto& a = desk.Add();
  auto& b = desk.Add();
  LivePresence::Handlers handlers;
  handlers.presence = [&](const User& user, bool online, bool on_lan) {
    b.heard.presence.emplace_back(user, online);
    b.service->Publish({MakeUser(2, "Bob")});
    b.service->SendInvite({2, user.xuid});
  };
  b.service = std::make_unique<LivePresence>(std::move(handlers));
  REQUIRE(a.service->Publish({MakeUser(1, "Alice")}));
  desk.Run(1000);
  CHECK(b.heard.presence.size() == 1);
  CHECK(a.heard.presence.size() == 1);
  CHECK(a.heard.invites.size() == 1);
}

TEST_CASE("Live presence outlasts XNet resets but not the LAN",
          "[net][live][presence]") {
  Desk desk;
  auto& a = desk.Add();
  auto& b = desk.Add();
  const User alice = MakeUser(1, "Alice");
  REQUIRE(a.service->Publish({alice}));
  REQUIRE(b.service->Publish({MakeUser(2, "Bob")}));
  desk.Run(50);
  b.service->Reset();
  desk.Run(5000);
  CHECK(b.heard.presence == std::vector{std::pair(alice, true)});
  b.service->Stop();
  CHECK(b.heard.presence.back() == std::pair(alice, false));
  CHECK_FALSE(b.service->SendInvite({2, 1}));
  desk.Run(5000);
  CHECK(b.heard.presence.size() == 2);
}

TEST_CASE("Live presence reaches consoles of other titles over XNet",
          "[net][live][presence]") {
  // Outlives the XNets that call it.
  Heard heard_a, heard_b;
  Pair pair;
  auto other = pair.broadcast;
  other.authentication[0] ^= 1;
  pair.b = pair.Make(1, other);
  auto a = std::make_shared<LivePresence>(heard_a.Handlers());
  auto b = std::make_shared<LivePresence>(heard_b.Handlers());
  pair.a->AddService(a);
  pair.b->AddService(b);
  const User alice = MakeUser(1, "Alice"), bob = MakeUser(2, "Bob");
  REQUIRE(a->Publish({alice}));
  REQUIRE(b->Publish({bob}));
  REQUIRE(WaitFor([&] { return !heard_a.Get(&Heard::presence).empty(); }));
  REQUIRE(WaitFor([&] { return !heard_b.Get(&Heard::presence).empty(); }));
  CHECK(heard_a.Get(&Heard::presence) == std::vector{std::pair(bob, true)});
  CHECK(heard_b.Get(&Heard::presence) == std::vector{std::pair(alice, true)});

  Invite invite;
  invite.inviter = 2;
  invite.invitee = 1;
  REQUIRE(b->SendInvite(invite));
  REQUIRE(WaitFor([&] { return !heard_a.Get(&Heard::invites).empty(); }));
  const Answer answer{1, 2, {}, false};
  REQUIRE(a->SendAnswer(answer));
  REQUIRE(WaitFor([&] { return !heard_b.Get(&Heard::answers).empty(); }));
  CHECK(heard_a.Get(&Heard::invites) == std::vector{invite});
  CHECK(heard_b.Get(&Heard::answers) == std::vector{answer});

  // The LAN going takes everyone with it.
  pair.transports[0]->Disconnect();
  REQUIRE(WaitFor([&] { return heard_a.Get(&Heard::presence).size() == 2; }));
  CHECK(heard_a.Get(&Heard::presence).back() == std::pair(bob, false));
}

}  // namespace xe::net::secure::test
