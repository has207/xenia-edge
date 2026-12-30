/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "xenia/net/nostr/seal.h"
#include "xenia/net/nostr/testing/fake_relay.h"
#include "xenia/net/title_servers/frpg2_server.h"
#include "xenia/net/title_servers/protobuf.h"

#include "third_party/catch/include/catch.hpp"
#include "third_party/zlib-ng/zlib-ng.h"

namespace xe::net::title_servers::test {
namespace {

using namespace std::chrono_literals;
using nostr::test::FakeRelay;
using nostr::test::WaitFor;
using protobuf::Writer;

using Bytes = std::vector<uint8_t>;

constexpr uint16_t kSignInPort = 1000;
constexpr uint16_t kClientFirst = 0x100;
constexpr std::string_view kXuid = "0x0009000000000001";
constexpr std::string_view kOtherXuid = "0x0009000000000002";

// The server's own thread sends pushes, which are kept apart, and replies that
// wait for the relays.
struct FakeClient final : TitleServer::Client {
  void Send(uint16_t port, std::span<const uint8_t> datagram) override {
    Bytes packet(datagram.begin(), datagram.end());
    std::lock_guard lock(mutex);
    // Message type 0x320 after the packet and fragment headers.
    if (packet.size() >= 31 && packet[5] == 0x04 && packet[25] == 0x03 &&
        packet[26] == 0x20) {
      // Sent again until acknowledged.
      if (std::find(pushes.begin(), pushes.end(), packet) == pushes.end()) {
        pushes.push_back(std::move(packet));
      }
      return;
    }
    sent.push_back({port, std::move(packet)});
  }
  std::vector<std::pair<uint16_t, Bytes>> Sent() {
    std::lock_guard lock(mutex);
    return sent;
  }
  // What each push carries.
  std::vector<Bytes> Pushed() {
    std::lock_guard lock(mutex);
    std::vector<Bytes> bodies;
    for (const Bytes& push : pushes) {
      bodies.emplace_back(push.begin() + 31, push.end());
    }
    return bodies;
  }
  std::mutex mutex;
  std::vector<std::pair<uint16_t, Bytes>> sent;
  std::vector<Bytes> pushes;
};

Bytes Packet(uint8_t opcode, uint16_t local, uint16_t remote,
             const Bytes& payload = {}) {
  Bytes packet{0xF5,
               0x02,
               uint8_t(local),
               uint8_t((local >> 8 & 0xF) << 4 | (remote >> 8 & 0xF)),
               uint8_t(remote),
               opcode,
               0xFF};
  packet.insert(packet.end(), payload.begin(), payload.end());
  return packet;
}

uint16_t Local(const Bytes& packet) {
  return uint16_t(packet[2] | (packet[3] >> 4) << 8);
}

Bytes Request(uint32_t type, uint8_t index, const Bytes& body) {
  const uint16_t size = uint16_t(12 + body.size());
  Bytes payload{0x00,
                0x01,
                0x00,
                0x00,
                0x00,
                0x00,
                uint8_t(size >> 8),
                uint8_t(size),
                0x00,
                0x00,
                uint8_t(size >> 8),
                uint8_t(size),
                0x00,
                0x00,
                0x00,
                0x0C,
                uint8_t(type >> 24),
                uint8_t(type >> 16),
                uint8_t(type >> 8),
                uint8_t(type),
                0x00,
                0x00,
                0x00,
                index};
  payload.insert(payload.end(), body.begin(), body.end());
  return payload;
}

// The body of the reply |packet| carries.
Bytes ReplyBody(const Bytes& packet) {
  REQUIRE(packet.size() > 7 + 12 + 4);
  CHECK(packet[5] == 0x34);
  Bytes message(packet.begin() + 7 + 12, packet.end());
  // Whether it's compressed, its unpacked size first.
  if (packet[7 + 2]) {
    size_t size = size_t(message[0]) << 24 | size_t(message[1]) << 16 |
                  size_t(message[2]) << 8 | message[3];
    Bytes unpacked(size);
    REQUIRE(zng_uncompress(unpacked.data(), &size, message.data() + 4,
                           message.size() - 4) == Z_OK);
    REQUIRE(size == unpacked.size());
    message = std::move(unpacked);
  }
  REQUIRE(message.size() >= 12 + 16);
  return Bytes(message.begin() + 12 + 16, message.end());
}

Bytes SignInBlock(std::string_view xuid = kXuid) {
  Bytes block(xuid.begin(), xuid.end());
  const std::string_view gamertag = "Player One";
  block.insert(block.end(), gamertag.begin(), gamertag.end());
  block.resize(18 + 17);
  return block;
}

Bytes Text(std::string_view text) { return Bytes(text.begin(), text.end()); }

std::vector<Bytes> All(const Bytes& message, uint32_t number) {
  const auto fields = protobuf::Parse(message);
  REQUIRE(fields);
  std::vector<Bytes> all;
  for (const protobuf::Field& field : *fields) {
    if (field.number == number) {
      all.emplace_back(field.bytes.begin(), field.bytes.end());
    }
  }
  return all;
}

uint64_t Get(const Bytes& message, uint32_t number) {
  const auto fields = protobuf::Parse(message);
  REQUIRE(fields);
  const protobuf::Field* field = protobuf::Find(*fields, number);
  REQUIRE(field);
  return field->value;
}

// The text of the one announcement in a reply to 0x3EC.
std::string Announcement(const Bytes& reply) {
  const auto lists = All(reply, 1);
  REQUIRE(lists.size() == 1);
  const auto items = All(lists[0], 1);
  REQUIRE(items.size() == 1);
  CHECK(Get(items[0], 1) == 1);
  CHECK(Get(items[0], 2) == 0);
  CHECK(Get(items[0], 3) == 1);
  CHECK(All(items[0], 4).size() == 1);
  const auto date = All(items[0], 6);
  REQUIRE(date.size() == 1);
  for (uint32_t number = 1; number <= 7; ++number) {
    Get(date[0], number);
  }
  const auto text = All(items[0], 5);
  REQUIRE(text.size() == 1);
  const std::string announcement(text[0].begin(), text[0].end());
  // The game cuts lines off instead of wrapping them.
  size_t start = 0;
  while (start <= announcement.size()) {
    const size_t end =
        std::min(announcement.find('\n', start), announcement.size());
    CHECK(end - start <= 80);
    start = end + 1;
  }
  return announcement;
}

RelayStore::Config Store(const FakeRelay& relay) {
  RelayStore::Config config;
  nostr::RelayPool::Timing timing;
  timing.first_retry = 20ms;
  timing.max_retry = 100ms;
  config.relays = std::make_shared<nostr::RelayPool>(
      std::vector<std::string>{relay.url()}, timing);
  config.title_id = 0xABCD1234;
  config.title_secret = Text("title secret");
  config.author_secret = [](std::string_view author) {
    return std::optional(nostr::Derive(Text(author), "author"));
  };
  // The one relay connects before searches that need it.
  config.min_search = 0ms;
  return config;
}

// A client's connection to one port of the server.
struct Connection {
  Connection(Frpg2Server& server, uint16_t port, Bytes prefix = {})
      : server(server), port(port), prefix(std::move(prefix)) {}

  void Send(const Bytes& packet) {
    Bytes datagram = prefix;
    datagram.insert(datagram.end(), packet.begin(), packet.end());
    server.Receive(client, port, datagram);
  }

  void Open() {
    Send(Packet(0x02, kClientFirst, 0));
    const auto sent = client->Sent();
    REQUIRE(sent.size() == 2);
    CHECK(sent[0].first == port);
    server_first = Local(sent[0].second);
    Send(Packet(0x31, 0, server_first));
    next = kClientFirst + 1;
  }

  // A request without a reply.
  void Tell(uint32_t type, const Bytes& body) {
    const size_t before = client->Sent().size();
    Send(Packet(0x04, next++, 0, Request(type, 9, body)));
    const auto sent = client->Sent();
    REQUIRE(sent.size() == before + 1);
    CHECK(sent.back().second[5] == 0x31);
  }

  // The reply's body, which can come after the acknowledgement.
  Bytes Ask(uint32_t type, const Bytes& body) {
    const size_t before = client->Sent().size();
    Send(Packet(0x04, next++, 0, Request(type, 9, body)));
    REQUIRE(WaitFor([&] { return client->Sent().size() >= before + 2; }));
    const auto sent = client->Sent();
    REQUIRE(sent.size() == before + 2);
    const Bytes reply = sent.back().second;
    Send(Packet(0x31, 0, Local(reply)));
    return ReplyBody(reply);
  }

  Frpg2Server& server;
  uint16_t port;
  Bytes prefix;
  std::shared_ptr<FakeClient> client = std::make_shared<FakeClient>();
  uint16_t server_first = 0;
  uint16_t next = 0;
};

// |xuid| signed in and on the game server.
std::unique_ptr<Connection> Play(Frpg2Server& server, std::string_view xuid) {
  Connection sign_in(server, kSignInPort);
  sign_in.Open();
  const Bytes ticket = sign_in.Ask(0x03, SignInBlock(xuid));
  REQUIRE(ticket.size() == 0x38);
  const Bytes token(ticket.begin(), ticket.begin() + 8);
  Bytes first{1, 0, 0, 0, 0, 0, 0, 0};
  first.insert(first.end(), token.begin(), token.end());
  const Bytes block = SignInBlock(xuid);
  first.insert(first.end(), block.begin(), block.end());
  auto game = std::make_unique<Connection>(server, kSignInPort + 1, first);
  game->Open();
  game->prefix = Bytes(8, 0);
  game->prefix.insert(game->prefix.end(), token.begin(), token.end());
  return game;
}

// Area 10, at most 5, of cell 5 at most 3.
const Bytes kList = Writer()
                        .Varint(1, 10)
                        .Varint(2, 5)
                        .Message(3, Writer().Varint(1, 5).Varint(2, 3))
                        .bytes();

// The status of a player with |soul_memory| in |area|, where online play goes
// on, resting at a bonfire or not.
Bytes Status(uint64_t soul_memory, bool resting = false, uint64_t area = 10,
             uint64_t sin = 0) {
  // Sin among bonfire levels and phantom counts, as groups.
  const Writer stats = Writer()
                           .Varint(1, 0)
                           .Varint(2, 0)
                           .Varint(3, sin)
                           .Group(4, Writer().Varint(1, 1).Varint(2, 1))
                           .Group(4, Writer().Varint(1, 2).Varint(2, 1))
                           .Group(6, Writer().Varint(1, 0).Varint(2, 3));
  const Bytes all =
      Writer()
          .Message(1, Writer().Varint(1, area).Varint(2, 5).Varint(3, 101640))
          .Message(2, Writer()
                          .String(1, "name")
                          .Varint(7, resting)
                          .Varint(11, 0)
                          .Varint(19, soul_memory))
          .Message(4, stats)
          .bytes();
  return Writer().Bytes(1, all).bytes();
}

// The status of a player with |soul_memory| in |covenant|, using the seal
// numbered |seal| among what they use, none when 0.
Bytes CovenantStatus(uint64_t soul_memory, uint64_t covenant, uint32_t seal) {
  const Writer used = Writer().Varint(4, seal == 4).Varint(5, seal == 5);
  const Bytes all =
      Writer()
          .Message(1, Writer().Varint(1, 10).Varint(2, 5).Varint(3, 101640))
          .Message(2, Writer()
                          .String(1, "name")
                          .Varint(3, covenant)
                          .Varint(7, 0)
                          .Varint(11, 0)
                          .Varint(19, soul_memory))
          .Message(3, used)
          .bytes();
  return Writer().Bytes(1, all).bytes();
}

// Whom a host with |soul_memory| may have visit of |type| in activity area
// |cell|, as the game asks.
Bytes Visitors(uint64_t soul_memory, uint64_t type, uint64_t cell = 101640) {
  return Writer()
      .Varint(1, 10)
      .Varint(2, cell)
      .Varint(3, 5)
      .Message(4, Writer().Varint(1, 20200).Varint(12, soul_memory))
      .Varint(5, type)
      .Varint(6, 0)
      .bytes();
}

// The players |game| finds to visit with |type| once there are any.
std::vector<Bytes> FindVisitors(Connection& game, uint64_t soul_memory,
                                uint64_t type) {
  Bytes found;
  REQUIRE(WaitFor([&] {
    found = game.Ask(0x3D5, Visitors(soul_memory, type));
    return !All(found, 3).empty();
  }));
  CHECK(Get(found, 1) == 10);
  CHECK(Get(found, 2) == 101640);
  return All(found, 3);
}

// Whom an invader with |soul_memory| may invade in |area| with an invasion of
// |type|, as the game asks.
Bytes Targets(uint64_t soul_memory, uint64_t area = 10, uint64_t type = 0) {
  return Writer()
      .Varint(1, area)
      .Varint(2, 5)
      .Varint(3, 5)
      .Message(4, Writer().Varint(1, 20200).Varint(12, soul_memory))
      .Varint(5, type)
      .bytes();
}

// The invasion of the player numbered |player_id| in area 10.
Bytes Invasion(uint64_t player_id, uint64_t type = 0) {
  return Writer()
      .Varint(1, 10)
      .Varint(2, 5)
      .Varint(3, player_id)
      .Varint(4, type)
      .bytes();
}

// The push a target's game sends an invader to let them in, or another
// numbered |push|.
Bytes Allow(uint64_t push = 0x3BB) {
  return Writer()
      .Varint(1, push)
      .Varint(2, 2)
      .Bytes(3, Bytes{1, 2, 3})
      .Varint(4, 0)
      .bytes();
}

// What a game sends to have |message| pushed to the player numbered
// |player_id|.
Bytes SendTo(uint64_t player_id, const Bytes& message) {
  return Writer().Varint(1, player_id).Bytes(2, message).bytes();
}

// The players |game| finds to invade once there are any.
std::vector<Bytes> FindTargets(Connection& game, uint64_t soul_memory) {
  Bytes found;
  REQUIRE(WaitFor([&] {
    found = game.Ask(0x3D2, Targets(soul_memory));
    return !All(found, 3).empty();
  }));
  CHECK(Get(found, 1) == 10);
  CHECK(Get(found, 2) == 5);
  return All(found, 3);
}

// The pushes |game| got once it has |count|.
std::vector<Bytes> Pushes(Connection& game, size_t count) {
  std::vector<Bytes> pushed;
  REQUIRE(WaitFor([&] {
    pushed = game.client->Pushed();
    return pushed.size() >= count;
  }));
  return pushed;
}

// What matches a player with |soul_memory| to others, wearing a name-engraved
// ring of the god |ring| numbers or none.
Bytes Matching(uint64_t soul_memory, uint64_t ring = 0) {
  return Writer()
      .Varint(1, 20200)
      .Varint(11, ring)
      .Varint(12, soul_memory)
      .bytes();
}

// The arenas of Blue Sentinels and Brotherhood of Blood, by area and cell.
constexpr uint64_t kBlueArena = 10310000;
constexpr uint64_t kBlueArenaCell = 103140;
constexpr uint64_t kBloodArena = 10230000;
constexpr uint64_t kBloodArenaCell = 102350;

// An arena match of |mode| a host with |soul_memory| registers in |area|.
Bytes HostMatch(uint64_t area, uint64_t cell, uint64_t mode,
                uint64_t soul_memory = 60000) {
  return Writer()
      .Varint(1, area)
      .Varint(2, cell)
      .Bytes(3, Matching(soul_memory))
      .Varint(4, mode)
      .bytes();
}

// The arena matches of |mode| in |area| a challenger with |soul_memory| asks
// for.
Bytes SearchMatches(uint64_t area, uint64_t cell, uint64_t mode,
                    uint64_t soul_memory = 60000) {
  return Writer()
      .Varint(1, area)
      .Varint(2, cell)
      .Bytes(3, Matching(soul_memory))
      .Varint(4, 10)
      .Varint(5, mode)
      .bytes();
}

// The arena matches |game| finds with |search| once there are any.
std::vector<Bytes> FindMatches(Connection& game, const Bytes& search) {
  std::vector<Bytes> matches;
  REQUIRE(WaitFor([&] {
    matches = All(game.Ask(0x3DC, search), 1);
    return !matches.empty();
  }));
  return matches;
}

// Asking to join the arena match of |mode| that the player numbered |host|
// hosts in |area|.
Bytes JoinMatch(uint64_t area, uint64_t cell, uint64_t host, uint64_t mode) {
  return Writer()
      .Varint(1, area)
      .Varint(2, cell)
      .Varint(3, host)
      .Varint(4, mode)
      .bytes();
}

// Checks that |push| tells a challenger that the host numbered |player_id|
// with |xuid| turned them down in a match of |mode| in |area|, for |reason|.
void CheckMatchRefusal(const Bytes& push, uint64_t mode, uint64_t player_id,
                       std::string_view xuid, uint64_t area, uint64_t cell,
                       uint64_t reason) {
  CHECK(Get(push, 1) == (mode == 0 ? 0x3E3 : 0x3E2));
  CHECK(Get(push, 2) == player_id);
  CHECK(All(push, 3) == std::vector<Bytes>{Text(xuid)});
  CHECK(Get(push, 4) == area);
  CHECK(Get(push, 5) == cell);
  CHECK(Get(push, 6) == mode);
  CHECK(Get(push, 7) == reason);
}

// |count| more offerings of |character|, whom the game shows by |shown|.
Bytes Offering(uint64_t character, uint64_t count, std::string_view shown) {
  return Writer()
      .Varint(1, character)
      .Varint(2, count)
      .String(3, shown)
      .bytes();
}

// The |count| characters ranked from |first| on.
Bytes RankingPage(uint64_t first, uint64_t count) {
  return Writer().Varint(1, first).Varint(2, count).bytes();
}

// Checks that |entry| ranks |character| of the player numbered |player_id|
// |serial_rank| and |rank| with |score| offerings, shown by |shown|.
void CheckRanked(const Bytes& entry, uint64_t player_id, uint64_t character,
                 uint64_t serial_rank, uint64_t rank, uint64_t score,
                 std::string_view shown) {
  CHECK(Get(entry, 1) == player_id);
  CHECK(Get(entry, 2) == character);
  CHECK(Get(entry, 3) == serial_rank);
  CHECK(Get(entry, 4) == rank);
  CHECK(Get(entry, 5) == score);
  CHECK(All(entry, 6) == std::vector<Bytes>{Text(shown)});
}

// The sign of |type| a player with |soul_memory| and |ring| places in cell 5
// of area 10.
Bytes NewSign(uint64_t soul_memory, uint64_t type = 1, uint64_t ring = 0) {
  return Writer()
      .Varint(1, 10)
      .Bytes(2, Matching(soul_memory, ring))
      .Bytes(3, Bytes{4, 5, 6})
      .Varint(4, 5)
      .Varint(5, type)
      .bytes();
}

// The sign numbered |id|, as heartbeats and removals name it.
Bytes SignAt(uint64_t id) {
  return Writer().Varint(1, 10).Varint(2, id).Varint(3, 5).bytes();
}

// The signs a player with |soul_memory| asks for in |cell| of area 10, naming
// those of |shown| players its game shows.
Bytes SignList(uint64_t soul_memory,
               const std::vector<std::pair<uint64_t, uint64_t>>& shown = {},
               uint64_t ring = 0, uint64_t cell = 5) {
  Writer area;
  area.Varint(1, cell);
  for (const auto& [player_id, id] : shown) {
    area.Message(2, Writer().Varint(1, player_id).Varint(2, id));
  }
  area.Varint(3, 3);
  return Writer()
      .Varint(1, 10)
      .Message(2, area)
      .Varint(3, 5)
      .Bytes(4, Matching(soul_memory, ring))
      .Varint(5, 1)
      .Varint(6, 1)
      .Varint(7, 0)
      .bytes();
}

// The signs |game| finds once there are any.
Bytes FindSigns(Connection& game, const Bytes& list) {
  Bytes found;
  REQUIRE(WaitFor([&] {
    found = game.Ask(0x397, list);
    return !All(found, 2).empty();
  }));
  return found;
}

// A summon with sign |id| of the player numbered |player_id|.
Bytes Summon(uint64_t player_id, uint64_t id) {
  return Writer()
      .Varint(1, 10)
      .Message(2, Writer().Varint(1, player_id).Varint(2, id))
      .Bytes(3, Bytes{7, 8})
      .Varint(4, 5)
      .bytes();
}

// Checks that |push| tells that the player numbered |player_id| with |xuid|
// turned a summon with sign |id| away, for |reason|.
void CheckSignRefusal(const Bytes& push, uint64_t player_id, uint64_t id,
                      uint64_t reason, std::string_view xuid) {
  CHECK(Get(push, 1) == 0x39C);
  const auto sign = All(push, 2);
  REQUIRE(sign.size() == 1);
  CHECK(Get(sign[0], 1) == player_id);
  CHECK(Get(sign[0], 2) == id);
  CHECK(Get(push, 3) == reason);
  CHECK(All(push, 4) == std::vector<Bytes>{Text(xuid)});
}

uint64_t SteadyMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

const std::string* Tag(const nostr::Event& event, std::string_view name) {
  for (const auto& tag : event.tags) {
    if (tag.size() >= 2 && tag[0] == name) {
      return &tag[1];
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE("Frpg2 server signs clients in and hands over the game server",
          "[net][title_servers]") {
  Frpg2Server server;
  Connection sign_in(server, kSignInPort);
  sign_in.Open();
  CHECK(sign_in.Ask(0x05, {}) == Bytes{0x08, 0x01, 0x18, 0xE8, 0x07});
  CHECK(sign_in.Ask(0x02, {}) == Bytes{0x08, 0x02, 0x12, 0x00});
  const Bytes ticket = sign_in.Ask(0x03, SignInBlock());
  REQUIRE(ticket.size() == 0x38);
  const Bytes token(ticket.begin(), ticket.begin() + 8);
  CHECK(token != Bytes(8, 0));
  CHECK(ticket[14] == 0x03);
  CHECK(ticket[15] == 0xE9);
  CHECK(Bytes(ticket.begin() + 16, ticket.begin() + 20) ==
        Bytes{0x00, 0x00, 0x80, 0x00});
  // The client closes the sign-in link once it has the token.
  sign_in.Send(Packet(0x36, sign_in.next, sign_in.server_first + 4));
  CHECK(sign_in.client->Sent().back().second[5] == 0x36);

  // The first packet to the game server carries the sign-in block, the rest
  // only the token.
  Bytes first{1, 0, 0, 0, 0, 0, 0, 0};
  first.insert(first.end(), token.begin(), token.end());
  const Bytes block = SignInBlock();
  first.insert(first.end(), block.begin(), block.end());
  Connection game(server, kSignInPort + 1, first);
  game.Send(Packet(0x02, kClientFirst, 0));
  const auto sent = game.client->Sent();
  REQUIRE(sent.size() == 2);
  CHECK(sent[0].first == kSignInPort + 1);
  CHECK(sent[0].second[5] == 0x32);
  game.server_first = Local(sent[0].second);
  game.prefix = Bytes(8, 0);
  game.prefix.insert(game.prefix.end(), token.begin(), token.end());
  game.Send(Packet(0x31, 0, game.server_first));
  game.next = kClientFirst + 1;

  Bytes wait{0x0A, uint8_t(kXuid.size())};
  wait.insert(wait.end(), kXuid.begin(), kXuid.end());
  const Bytes rest{0x10, 0x01, 0x18, 0x00, 0x20, 0x01, 0x28, 0x02};
  wait.insert(wait.end(), rest.begin(), rest.end());
  Bytes player{0x0A, uint8_t(kXuid.size())};
  player.insert(player.end(), kXuid.begin(), kXuid.end());
  player.insert(player.end(), {0x10, 0x01});
  CHECK(game.Ask(0x386, wait) == player);
  const Bytes news = game.Ask(0x3EC, {0x08, 0x0A});
  CHECK(All(news, 2) == std::vector<Bytes>{Bytes()});
  // One announcement, in the form the game takes.
  Announcement(news);
  CHECK(game.Ask(0x3B6, {0x08, 0x07}) == Bytes{0x08, 0x07});
  // The time, so no number comes back once its character is deleted.
  const auto seconds = [] {
    return uint64_t(std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());
  };
  const uint64_t before = seconds();
  const uint64_t id = Get(game.Ask(0x3B6, {0x08, 0x00, 0x10, 0x01}), 1);
  CHECK(id >= before);
  CHECK(id <= seconds());
}

TEST_CASE("Frpg2 server ignores game server packets with unknown tokens",
          "[net][title_servers]") {
  Frpg2Server server;
  Bytes prefix{1, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8};
  const Bytes block = SignInBlock();
  prefix.insert(prefix.end(), block.begin(), block.end());
  Connection game(server, kSignInPort + 1, prefix);
  game.Send(Packet(0x02, kClientFirst, 0));
  CHECK(game.client->Sent().empty());
}

TEST_CASE("Frpg2 server opens connections only on a SYN",
          "[net][title_servers]") {
  Frpg2Server server;
  Connection sign_in(server, kSignInPort);
  sign_in.Send(Packet(0x04, kClientFirst, 0, Request(0x05, 1, {})));
  CHECK(sign_in.client->Sent().empty());
  sign_in.Open();
}

TEST_CASE("Frpg2 server shares bloodstains through the store",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  // The stain and the ghost of the death.
  one->Tell(0x391, Writer()
                       .Varint(1, 10)
                       .Varint(2, 5)
                       .String(3, "stain")
                       .String(4, "death")
                       .bytes());
  std::vector<Bytes> stains;
  REQUIRE(WaitFor([&] {
    stains = All(two->Ask(0x392, kList), 1);
    return !stains.empty();
  }));
  REQUIRE(stains.size() == 1);
  CHECK(Get(stains[0], 1) == 10);
  CHECK(Get(stains[0], 2) == 5);
  const uint64_t id = Get(stains[0], 3);
  CHECK(id);
  CHECK(All(stains[0], 4) == std::vector<Bytes>{Text("stain")});
  const Bytes ghost = two->Ask(
      0x393, Writer().Varint(1, 10).Varint(2, 5).Varint(3, id).bytes());
  CHECK(Get(ghost, 3) == id);
  CHECK(All(ghost, 4) == std::vector<Bytes>{Text("death")});
  // Not in other cells, or for the player who left it.
  CHECK(two->Ask(0x392, Writer()
                            .Varint(1, 10)
                            .Varint(2, 5)
                            .Message(3, Writer().Varint(1, 6).Varint(2, 3))
                            .bytes())
            .empty());
  CHECK(one->Ask(0x392, kList).empty());

  // Each lasts a while, and none takes back those left before it.
  for (int i = 0; i < 3; ++i) {
    one->Tell(0x391, Writer()
                         .Varint(1, 10)
                         .Varint(2, 5)
                         .String(3, "stain")
                         .String(4, "death")
                         .bytes());
  }
  const auto posted = [&] {
    std::vector<nostr::Event> posted;
    for (const nostr::Event& event : relay.events()) {
      const std::string* topic = Tag(event, "y");
      if (event.kind == kDeletionKind || (topic && *topic == "bloodstain")) {
        posted.push_back(event);
      }
    }
    return posted;
  };
  REQUIRE(WaitFor([&] { return posted().size() == 4; }));
  std::this_thread::sleep_for(200ms);
  REQUIRE(posted().size() == 4);
  for (const nostr::Event& event : posted()) {
    CHECK(event.kind == kPostKind);
    const std::string* expiration = Tag(event, "expiration");
    REQUIRE(expiration);
    CHECK(std::stoll(*expiration) > event.created_at);
  }
}

TEST_CASE("Frpg2 server shares messages and their ratings",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  const uint64_t id = Get(one->Ask(0x3AB, Writer()
                                              .Varint(1, 10)
                                              .Varint(2, 5)
                                              .Varint(3, 7)
                                              .String(4, "message")
                                              .bytes()),
                          1);
  CHECK(id);
  // Two counts of each cell, one for each kind of message.
  const Bytes list =
      Writer()
          .Varint(1, 10)
          .Varint(2, 5)
          .Message(3, Writer().Varint(1, 5).Varint(2, 2).Varint(3, 3))
          .bytes();
  Bytes found;
  REQUIRE(WaitFor([&] {
    found = two->Ask(0x3AE, list);
    return !All(found, 2).empty();
  }));
  CHECK(Get(found, 1) == 10);
  const auto messages = All(found, 2);
  REQUIRE(messages.size() == 1);
  CHECK(Get(messages[0], 1) == 1);
  CHECK(Get(messages[0], 2) == 7);
  CHECK(Get(messages[0], 3) == id);
  CHECK(Get(messages[0], 4) == 0);
  CHECK(All(messages[0], 5) == std::vector<Bytes>{Text("message")});
  CHECK(All(messages[0], 6) == std::vector<Bytes>{Text(kXuid)});
  CHECK(Get(messages[0], 7) == 5);

  const Bytes which = Writer().Varint(1, 10).Varint(2, 5).Varint(3, id).bytes();
  CHECK(two->Ask(0x3AF, which).empty());
  Bytes rating;
  REQUIRE(WaitFor([&] {
    rating = one->Ask(0x3B0, which);
    return Get(rating, 2) == 1;
  }));
  CHECK(Get(rating, 1) == id);
  REQUIRE(WaitFor([&] {
    found = two->Ask(0x3AE, list);
    return Get(All(found, 2).at(0), 4) == 1;
  }));
  // Nothing about where players are without any.
  CHECK(Announcement(two->Ask(0x3EC, {0x08, 0x0A})).find("Players seen") ==
        std::string::npos);
}

TEST_CASE("Frpg2 server counts one rating of a message for each character",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server server(Store(relay));
  auto one = Play(server, kXuid);
  auto two = Play(server, kOtherXuid);
  const uint64_t id = Get(one->Ask(0x3AB, Writer()
                                              .Varint(1, 10)
                                              .Varint(2, 5)
                                              .Varint(3, 7)
                                              .String(4, "message")
                                              .bytes()),
                          1);
  const Bytes which = Writer().Varint(1, 10).Varint(2, 5).Varint(3, id).bytes();
  CHECK(two->Ask(0x3AF, which).empty());
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  CHECK(two->Ask(0x3AF, which).empty());
  REQUIRE(WaitFor([&] { return Get(one->Ask(0x3B0, which), 2) == 1; }));
  std::this_thread::sleep_for(200ms);
  CHECK(relay.events().size() == 2);
  CHECK(Get(one->Ask(0x3B0, which), 2) == 1);
  // Another character of theirs.
  CHECK(Get(two->Ask(0x3B6, {0x08, 0x00}), 1));
  CHECK(two->Ask(0x3AF, which).empty());
  REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  CHECK(two->Ask(0x3AF, which).empty());
  REQUIRE(WaitFor([&] { return Get(one->Ask(0x3B0, which), 2) == 2; }));
  std::this_thread::sleep_for(200ms);
  CHECK(relay.events().size() == 3);
}

TEST_CASE("Frpg2 server tells players when others rate their messages",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  const uint64_t id = Get(one->Ask(0x3AB, Writer()
                                              .Varint(1, 10)
                                              .Varint(2, 5)
                                              .Varint(3, 7)
                                              .String(4, "message")
                                              .bytes()),
                          1);
  const Bytes list =
      Writer()
          .Varint(1, 10)
          .Varint(2, 5)
          .Message(3, Writer().Varint(1, 5).Varint(2, 2).Varint(3, 3))
          .bytes();
  REQUIRE(WaitFor([&] { return !All(two->Ask(0x3AE, list), 2).empty(); }));
  CHECK(
      two->Ask(0x3AF, Writer().Varint(1, 10).Varint(2, 5).Varint(3, id).bytes())
          .empty());
  std::vector<Bytes> pushed;
  REQUIRE(WaitFor([&] {
    pushed = one->client->Pushed();
    return !pushed.empty();
  }));
  std::this_thread::sleep_for(200ms);
  CHECK(one->client->Pushed().size() == 1);
  CHECK(Get(pushed[0], 1) == 0x3AA);
  CHECK(Get(pushed[0], 2));
  CHECK(Get(pushed[0], 3) == id);
  CHECK(All(pushed[0], 4).size() == 1);
  CHECK(two->client->Pushed().empty());
}

TEST_CASE(
    "Frpg2 server tells players the ratings of messages from earlier runs",
    "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  const Bytes list =
      Writer()
          .Varint(1, 10)
          .Varint(2, 5)
          .Message(3, Writer().Varint(1, 5).Varint(2, 2).Varint(3, 3))
          .bytes();
  Bytes which;
  {
    Frpg2Server first(Store(relay));
    auto one = Play(first, kXuid);
    const uint64_t id = Get(one->Ask(0x3AB, Writer()
                                                .Varint(1, 10)
                                                .Varint(2, 5)
                                                .Varint(3, 7)
                                                .String(4, "message")
                                                .bytes()),
                            1);
    which = Writer().Varint(1, 10).Varint(2, 5).Varint(3, id).bytes();
    Frpg2Server second(Store(relay));
    auto two = Play(second, kOtherXuid);
    REQUIRE(WaitFor([&] { return !All(two->Ask(0x3AE, list), 2).empty(); }));
    CHECK(two->Ask(0x3AF, which).empty());
    REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  }
  Frpg2Server again(Store(relay));
  auto one = Play(again, kXuid);
  CHECK(WaitFor([&] { return Get(one->Ask(0x3B0, which), 2) == 1; }));
}

TEST_CASE("Frpg2 server takes back the messages players remove",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  const uint64_t id = Get(one->Ask(0x3AB, Writer()
                                              .Varint(1, 10)
                                              .Varint(2, 5)
                                              .Varint(3, 7)
                                              .String(4, "message")
                                              .bytes()),
                          1);
  const Bytes list =
      Writer()
          .Varint(1, 10)
          .Varint(2, 5)
          .Message(3, Writer().Varint(1, 5).Varint(2, 2).Varint(3, 3))
          .bytes();
  REQUIRE(WaitFor([&] { return !All(two->Ask(0x3AE, list), 2).empty(); }));
  const Bytes which = Writer().Varint(1, 10).Varint(2, 5).Varint(3, id).bytes();
  // Only by its author.
  CHECK(two->Ask(0x3AC, which).empty());
  CHECK(!All(two->Ask(0x3AE, list), 2).empty());
  CHECK(one->Ask(0x3AC, which).empty());
  CHECK(WaitFor([&] { return All(two->Ask(0x3AE, list), 2).empty(); }));
  // Once.
  const auto deletions = [&] {
    return std::ranges::count_if(relay.events(), [](const nostr::Event& event) {
      return event.kind == kDeletionKind;
    });
  };
  const auto deleted = deletions();
  CHECK(one->Ask(0x3AC, which).empty());
  std::this_thread::sleep_for(200ms);
  CHECK(deletions() == deleted);
}

// A message a third player posted, showing |shown|.
nostr::Event OtherMessage(std::string_view words, std::string_view shown) {
  const Bytes request =
      Writer().Varint(1, 10).Varint(2, 5).Varint(3, 7).String(4, words).bytes();
  const nostr::Keys keys = nostr::Keys::Generate();
  Bytes context = Text("3536");
  context.insert(context.end(), keys.public_key().begin(),
                 keys.public_key().end());
  nostr::Event event;
  event.created_at = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
  event.kind = kPostKind;
  event.tags = {{"t", "ABCD1234"},
                {"y", "message"},
                {"z", "10"},
                {"shown", nostr::ToHex(Text(shown))}};
  event.content =
      nostr::Seal(nostr::Derive(Text("title secret"), "xenia relay store"),
                  Writer()
                      .Bytes(1, request)
                      .Varint(2, 9)
                      .String(3, "0x0009000000000003")
                      .bytes(),
                  context);
  nostr::Sign(event, keys);
  return event;
}

TEST_CASE("Frpg2 server shows the words of messages", "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  // What it shows has to be what it says.
  relay.AddStored(nostr::EventJson(OtherMessage("other", "different")));
  relay.AddStored(nostr::EventJson(OtherMessage("other", "other")));
  Frpg2Server server(Store(relay));
  auto one = Play(server, kXuid);
  one->Ask(0x3AB, Writer()
                      .Varint(1, 10)
                      .Varint(2, 5)
                      .Varint(3, 7)
                      .String(4, "message")
                      .bytes());
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  const auto tags = relay.events()[0].tags;
  CHECK(std::find(tags.begin(), tags.end(),
                  std::vector<std::string>{
                      "shown", nostr::ToHex(Text("message"))}) != tags.end());

  auto two = Play(server, kOtherXuid);
  const Bytes list =
      Writer()
          .Varint(1, 10)
          .Varint(2, 5)
          .Message(3, Writer().Varint(1, 5).Varint(2, 2).Varint(3, 3))
          .bytes();
  std::vector<Bytes> messages;
  REQUIRE(WaitFor([&] {
    messages = All(two->Ask(0x3AE, list), 2);
    return messages.size() == 2;
  }));
  std::this_thread::sleep_for(200ms);
  messages = All(two->Ask(0x3AE, list), 2);
  std::vector<Bytes> words;
  for (const Bytes& message : messages) {
    words.push_back(All(message, 5).at(0));
  }
  std::sort(words.begin(), words.end());
  CHECK(words == std::vector<Bytes>{Text("message"), Text("other")});
}

TEST_CASE("Frpg2 server takes back ratings with their message",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  const uint64_t id = Get(one->Ask(0x3AB, Writer()
                                              .Varint(1, 10)
                                              .Varint(2, 5)
                                              .Varint(3, 7)
                                              .String(4, "message")
                                              .bytes()),
                          1);
  const Bytes list =
      Writer()
          .Varint(1, 10)
          .Varint(2, 5)
          .Message(3, Writer().Varint(1, 5).Varint(2, 2).Varint(3, 3))
          .bytes();
  const Bytes which = Writer().Varint(1, 10).Varint(2, 5).Varint(3, id).bytes();
  REQUIRE(WaitFor([&] { return !All(two->Ask(0x3AE, list), 2).empty(); }));
  CHECK(two->Ask(0x3AF, which).empty());
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  const nostr::Event record = relay.events()[1];
  CHECK(record.kind == kRecordKind);
  CHECK(one->Ask(0x3AC, which).empty());
  REQUIRE(WaitFor([&] { return relay.events().size() == 4; }));
  const nostr::Event deletion = relay.events()[3];
  CHECK(deletion.kind == kDeletionKind);
  CHECK(deletion.pubkey == record.pubkey);
  CHECK(WaitFor([&] { return All(two->Ask(0x3AE, list), 2).empty(); }));
}

TEST_CASE("Frpg2 server shares ghosts", "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(one->Ask(0x3B1,
                 Writer().Varint(1, 10).Varint(2, 5).String(3, "ghost").bytes())
            .empty());
  Bytes found;
  REQUIRE(WaitFor([&] {
    found = two->Ask(0x3B2, kList);
    return !All(found, 2).empty();
  }));
  CHECK(Get(found, 1) == 10);
  const auto ghosts = All(found, 2);
  REQUIRE(ghosts.size() == 1);
  CHECK(Get(ghosts[0], 1) == 5);
  CHECK(Get(ghosts[0], 2));
  CHECK(All(ghosts[0], 3) == std::vector<Bytes>{Text("ghost")});
}

TEST_CASE("Frpg2 server answers lists with what relays hold",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  {
    Frpg2Server first(Store(relay));
    auto one = Play(first, kXuid);
    one->Ask(0x3AB, Writer()
                        .Varint(1, 10)
                        .Varint(2, 5)
                        .Varint(3, 7)
                        .String(4, "message")
                        .bytes());
    REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  }
  Frpg2Server second(Store(relay));
  auto two = Play(second, kOtherXuid);
  // Without asking again.
  CHECK(All(two->Ask(
                0x3AE,
                Writer()
                    .Varint(1, 10)
                    .Varint(2, 5)
                    .Message(3, Writer().Varint(1, 5).Varint(2, 2).Varint(3, 3))
                    .bytes()),
            2)
            .size() == 1);
}

TEST_CASE("Frpg2 server posts the last ghost of players standing still",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server server(Store(relay));
  auto one = Play(server, kXuid);
  // Not before they post one.
  one->Ask(0x3B2, kList);
  std::this_thread::sleep_for(100ms);
  CHECK(relay.events().empty());
  CHECK(one->Ask(0x3B1,
                 Writer().Varint(1, 10).Varint(2, 5).String(3, "ghost").bytes())
            .empty());
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  // Nor when they posted one since the game last asked for ghosts.
  one->Ask(0x3B2, kList);
  std::this_thread::sleep_for(100ms);
  CHECK(relay.events().size() == 1);
  one->Ask(0x3B2, kList);
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  // Of the same title, topic and area.
  const auto events = relay.events();
  REQUIRE(events[1].tags.size() >= 3);
  CHECK(std::equal(events[0].tags.begin(), events[0].tags.begin() + 3,
                   events[1].tags.begin()));
  // Nor in another area.
  one->Ask(0x3B2, Writer()
                      .Varint(1, 11)
                      .Varint(2, 5)
                      .Message(3, Writer().Varint(1, 5).Varint(2, 3))
                      .bytes());
  std::this_thread::sleep_for(100ms);
  CHECK(relay.events().size() == 2);
}

TEST_CASE("Frpg2 server tells players where others played lately",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  auto one = Play(first, kXuid);
  auto three = Play(first, "0x0009000000000003");
  const auto ghost = [](uint64_t area) {
    return Writer().Varint(1, area).Varint(2, 5).String(3, "ghost").bytes();
  };
  // Majula, where one player's ghosts count once, and the Forest of Fallen
  // Giants.
  one->Ask(0x3B1, ghost(10040000));
  one->Ask(0x3B1, ghost(10040000));
  three->Ask(0x3B1, ghost(10040000));
  three->Ask(0x3B1, ghost(10100000));
  REQUIRE(WaitFor([&] { return relay.events().size() == 4; }));

  Frpg2Server second(Store(relay));
  auto two = Play(second, kOtherXuid);
  REQUIRE(WaitFor([&] {
    return Announcement(two->Ask(0x3EC, {0x08, 0x0A}))
               .find("Majula (2), Forest of Fallen Giants (1)") !=
           std::string::npos;
  }));
  // Not the player's own.
  CHECK(Announcement(one->Ask(0x3EC, {0x08, 0x0A}))
            .find("Forest of Fallen Giants (1), Majula (1)") !=
        std::string::npos);
}

TEST_CASE("Frpg2 server tells players of the world in its announcement",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  const std::string before = Announcement(two->Ask(0x3EC, {0x08, 0x0A}));
  CHECK(before.find("\nPlayer deaths: 0\nAwestones offered: 0\n\n") !=
        std::string::npos);
  CHECK(before.find("Last ") == std::string::npos);

  // One after the other, as the newer of two versions of a tally made at once
  // replaces the other.
  CHECK(one->Ask(0x3F1, Writer().Varint(1, 10).Varint(2, 5).bytes()).empty());
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  CHECK(two->Ask(0x3F2, Writer().Varint(1, 1233).bytes()).empty());
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  CHECK(one->Ask(0x3F3, Offering(7, 3, "first")).empty());
  one->Tell(0x391, Writer()
                       .Varint(1, 10)
                       .Varint(2, 5)
                       .String(3, "stain")
                       .String(4, "death")
                       .bytes());
  CHECK(Get(one->Ask(0x3AB, Writer()
                                .Varint(1, 10)
                                .Varint(2, 5)
                                .Varint(3, 7)
                                .String(4, "message")
                                .bytes()),
            1));
  CHECK(WaitFor([&] {
    return Announcement(two->Ask(0x3EC, {0x08, 0x0A}))
               .find(
                   "\nPlayer deaths: 1,234\nAwestones offered: 3\n"
                   "Last message: just now\nLast bloodstain: just now\n") !=
           std::string::npos;
  }));
}

TEST_CASE("Frpg2 server lists the players an invader may invade",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  // Soul memory tier 5, from 50000 to 69999.
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  // Not the invader.
  const auto targets = FindTargets(*one, 60000);
  REQUIRE(targets.size() == 1);
  CHECK(Get(targets[0], 1) == 2);
  CHECK(All(targets[0], 2) == std::vector<Bytes>{Text(kOtherXuid)});
  // Invaders up to 4 tiers below them, none above.
  CHECK(All(one->Ask(0x3D2, Targets(10000)), 3).size() == 1);
  CHECK(All(one->Ask(0x3D2, Targets(9999)), 3).empty());
  CHECK(All(one->Ask(0x3D2, Targets(70000)), 3).empty());
  // Nor in another area.
  const Bytes elsewhere = one->Ask(0x3D2, Targets(60000, 11));
  CHECK(Get(elsewhere, 1) == 11);
  CHECK(All(elsewhere, 3).empty());
  // Nor once they rest at a bonfire.
  CHECK(two->Ask(0x3B8, Status(60000, true)).empty());
  CHECK(
      WaitFor([&] { return All(one->Ask(0x3D2, Targets(60000)), 3).empty(); }));
}

TEST_CASE("Frpg2 server passes invasions on and refusals back",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  FindTargets(*one, 60000);
  CHECK(one->Ask(0x3D3, Invasion(2)).empty());
  auto pushed = Pushes(*two, 1);
  CHECK(Get(pushed[0], 1) == 0x3B9);
  CHECK(Get(pushed[0], 2) == 1);
  CHECK(All(pushed[0], 3) == std::vector<Bytes>{Text(kXuid)});
  CHECK(Get(pushed[0], 4) == 0);
  CHECK(Get(pushed[0], 5) == 10);
  CHECK(Get(pushed[0], 6) == 5);
  // The target's game turns the invader away.
  CHECK(two->Ask(0x3D4, Writer()
                            .Varint(1, 1)
                            .Varint(2, 1)
                            .Varint(3, 10)
                            .Varint(4, 5)
                            .Varint(5, 4)
                            .bytes())
            .empty());
  pushed = Pushes(*one, 1);
  REQUIRE(pushed.size() == 1);
  CHECK(Get(pushed[0], 1) == 0x3BA);
  CHECK(Get(pushed[0], 2) == 2);
  CHECK(Get(pushed[0], 3) == 1);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Text(kOtherXuid)});
  CHECK(Get(pushed[0], 5) == 0);
  CHECK(two->client->Pushed().size() == 1);
}

TEST_CASE("Frpg2 server takes refusals only from whom the player invades",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  RelayStore third(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  FindTargets(*one, 60000);
  // From a player it never tried to invade.
  const nostr::PublicKey invader =
      nostr::Keys::FromSecret(
          nostr::Derive(nostr::Derive(Text(kXuid), "author"),
                        "xenia relay store ABCD1234"))
          ->public_key();
  REQUIRE(third.Send("0x0009000000000003", invader, "refusal",
                     Writer().Varint(1, 3).Varint(3, 0).bytes()));
  CHECK(one->Ask(0x3D3, Invasion(2)).empty());
  Pushes(*two, 1);
  CHECK(two->Ask(0x3D4, Writer().Varint(1, 1).Varint(2, 1).bytes()).empty());
  const auto pushed = Pushes(*one, 1);
  std::this_thread::sleep_for(200ms);
  REQUIRE(one->client->Pushed().size() == 1);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Text(kOtherXuid)});
}

TEST_CASE("Frpg2 server pushes to the game that last reached it",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  // The game started again before its old connection closed.
  auto old = Play(first, kXuid);
  CHECK(old->Ask(0x3B8, Status(60000)).empty());
  auto now = Play(first, kXuid);
  CHECK(now->Ask(0x3B8, Status(60000)).empty());
  auto two = Play(second, kOtherXuid);
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  FindTargets(*two, 60000);
  CHECK(two->Ask(0x3D3, Invasion(1)).empty());
  Pushes(*now, 1);
  CHECK(old->client->Pushed().empty());
  CHECK(old->Ask(0x3B8, Status(60000)).empty());
  CHECK(two->Ask(0x3D3, Invasion(1)).empty());
  Pushes(*old, 1);
  CHECK(now->client->Pushed().size() == 1);
}

TEST_CASE("Frpg2 server takes down who left from those to invade",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server server(Store(relay));
  auto one = Play(server, kXuid);
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  const auto presence = [&]() -> std::optional<nostr::Event> {
    for (const nostr::Event& event : relay.events()) {
      const std::string* topic = Tag(event, "y");
      if (event.kind == kPostKind && topic && *topic == "player") {
        return event;
      }
    }
    return std::nullopt;
  };
  REQUIRE(WaitFor([&] { return presence().has_value(); }));
  one->Send(Packet(0x07, 0, 0));
  CHECK(WaitFor([&] {
    return std::ranges::any_of(relay.events(), [&](const nostr::Event& event) {
      const std::string* post = Tag(event, "e");
      return event.kind == kDeletionKind && post &&
             *post == nostr::ToHex(presence()->id);
    });
  }));
}

TEST_CASE("Frpg2 server forgets players it listed once they'd be gone",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  std::atomic<uint64_t> ahead_ms = 0;
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay), [&] { return SteadyMs() + ahead_ms; });
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  FindTargets(*two, 60000);
  // Longer than a player's post lasts, the game keeping in touch meanwhile.
  for (int i = 0; i < 4; ++i) {
    ahead_ms += 40000;
    CHECK(two->Ask(0x3B8, Status(60000)).empty());
  }
  std::this_thread::sleep_for(200ms);
  CHECK(two->Ask(0x3D3, Invasion(1)).empty());
  const auto pushed = Pushes(*two, 1);
  CHECK(Get(pushed[0], 1) == 0x3BA);
  CHECK(Get(pushed[0], 2) == 1);
  CHECK(one->client->Pushed().empty());
}

TEST_CASE("Frpg2 server lets invaders in when the target's game does",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  FindTargets(*one, 60000);
  CHECK(one->Ask(0x3D3, Invasion(2)).empty());
  Pushes(*two, 1);
  // Only to the invader it let in, and only the push that lets them in.
  CHECK(two->Ask(0x320, SendTo(99, Allow())).empty());
  CHECK(two->Ask(0x320, SendTo(1, Allow(0x3BC))).empty());
  CHECK(two->Ask(0x320, SendTo(1, Allow())).empty());
  auto pushed = Pushes(*one, 1);
  REQUIRE(pushed.size() == 1);
  CHECK(pushed[0] == Allow());
  // Once for each invasion asked for.
  CHECK(two->Ask(0x320, SendTo(1, Allow())).empty());
  std::this_thread::sleep_for(300ms);
  CHECK(one->client->Pushed().size() == 1);
}

TEST_CASE("Frpg2 server turns invaders away when its player can't be invaded",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  FindTargets(*one, 60000);
  // Whatever the invader's server listed, the target's checks the invader's
  // soul memory.
  CHECK(one->Ask(0x3B8, Status(300000)).empty());
  CHECK(one->Ask(0x3D3, Invasion(2)).empty());
  auto pushed = Pushes(*one, 1);
  CHECK(Get(pushed[0], 1) == 0x3BA);
  CHECK(Get(pushed[0], 2) == 2);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Text(kOtherXuid)});
  // And where its player is now.
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  CHECK(two->Ask(0x3B8, Status(60000, true)).empty());
  CHECK(one->Ask(0x3D3, Invasion(2)).empty());
  pushed = Pushes(*one, 2);
  CHECK(Get(pushed[1], 1) == 0x3BA);
  CHECK(Get(pushed[1], 2) == 2);
  CHECK(two->client->Pushed().empty());
  // Nor can anyone invade a player it didn't list.
  CHECK(one->Ask(0x3D3, Invasion(99)).empty());
  pushed = Pushes(*one, 3);
  CHECK(Get(pushed[2], 1) == 0x3BA);
  CHECK(Get(pushed[2], 2) == 99);
}

TEST_CASE("Frpg2 server lists sinners to blue eye orb invaders",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  // Not with less than 10 sin.
  CHECK(two->Ask(0x3B8, Status(60000, false, 10, 9)).empty());
  FindTargets(*one, 60000);
  CHECK(All(one->Ask(0x3D2, Targets(60000, 10, 2)), 3).empty());
  CHECK(two->Ask(0x3B8, Status(60000, false, 10, 10)).empty());
  REQUIRE(WaitFor(
      [&] { return All(one->Ask(0x3D2, Targets(60000, 10, 2)), 3).size(); }));
  // Invaders from 3 tiers below them to 3 above.
  CHECK(All(one->Ask(0x3D2, Targets(20000, 10, 2)), 3).size() == 1);
  CHECK(All(one->Ask(0x3D2, Targets(19999, 10, 2)), 3).empty());
  CHECK(All(one->Ask(0x3D2, Targets(129999, 10, 2)), 3).size() == 1);
  CHECK(All(one->Ask(0x3D2, Targets(130000, 10, 2)), 3).empty());
  // None of invasions it doesn't know.
  CHECK(All(one->Ask(0x3D2, Targets(60000, 10, 4)), 3).empty());
}

TEST_CASE("Frpg2 server lists players in the area to chasm invaders",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  FindTargets(*one, 60000);
  // As red eye orbs do.
  CHECK(All(one->Ask(0x3D2, Targets(10000, 10, 1)), 3).size() == 1);
  CHECK(All(one->Ask(0x3D2, Targets(9999, 10, 1)), 3).empty());
  CHECK(All(one->Ask(0x3D2, Targets(70000, 10, 1)), 3).empty());
  CHECK(All(one->Ask(0x3D2, Targets(60000, 11, 1)), 3).empty());
  CHECK(one->Ask(0x3D3, Invasion(2, 1)).empty());
  const auto pushed = Pushes(*two, 1);
  CHECK(Get(pushed[0], 1) == 0x3BD);
  CHECK(Get(pushed[0], 4) == 1);
  CHECK(two->Ask(0x320, SendTo(1, Allow(0x3BF))).empty());
  CHECK(Pushes(*one, 1)[0] == Allow(0x3BF));
}

TEST_CASE(
    "Frpg2 server lists players near the Looking Glass Knight to invaders",
    "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  FindTargets(*one, 60000);
  // As red eye orbs do.
  CHECK(All(one->Ask(0x3D2, Targets(10000, 10, 3)), 3).size() == 1);
  CHECK(All(one->Ask(0x3D2, Targets(70000, 10, 3)), 3).empty());
  CHECK(one->Ask(0x3D3, Invasion(2, 3)).empty());
  CHECK(Get(Pushes(*two, 1)[0], 1) == 0x3C5);
}

TEST_CASE("Frpg2 server shares mirror knight signs from every area",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  const uint64_t id = Get(
      one->Ask(
          0x39E,
          Writer().Bytes(1, Matching(60000)).Bytes(2, Bytes{4, 5, 6}).bytes()),
      1);
  REQUIRE(id);
  const auto list = [](uint64_t soul_memory) {
    return Writer().Varint(1, 5).Bytes(2, Matching(soul_memory)).bytes();
  };
  std::vector<Bytes> signs;
  REQUIRE(WaitFor([&] {
    signs = All(two->Ask(0x3A1, list(60000)), 2);
    return !signs.empty();
  }));
  REQUIRE(signs.size() == 1);
  const auto sign = All(signs[0], 1);
  REQUIRE(sign.size() == 1);
  CHECK(Get(sign[0], 1) == 1);
  CHECK(Get(sign[0], 2) == id);
  CHECK(All(signs[0], 3) == std::vector<Bytes>{Matching(60000)});
  CHECK(All(signs[0], 4) == std::vector<Bytes>{Bytes{4, 5, 6}});
  CHECK(All(signs[0], 5) == std::vector<Bytes>{Text(kXuid)});
  CHECK(Get(signs[0], 7) == 99);
  // Not the player's own.
  CHECK(one->Ask(0x3A1, list(60000)).empty());
  // Of players up to 6 tiers below, none above.
  CHECK(All(two->Ask(0x3A1, list(209999)), 2).size() == 1);
  CHECK(All(two->Ask(0x3A1, list(210000)), 2).empty());
  CHECK(All(two->Ask(0x3A1, list(50000)), 2).size() == 1);
  CHECK(All(two->Ask(0x3A1, list(49999)), 2).empty());
  CHECK(one->Ask(0x39F, Writer().Varint(1, id).bytes()).empty());

  // Summons go to the sign's owner, and refusals back.
  const auto summon = Writer()
                          .Message(1, Writer().Varint(1, 1).Varint(2, id))
                          .Bytes(2, Bytes{7, 8})
                          .bytes();
  CHECK(two->Ask(0x3A2, summon).empty());
  auto pushed = Pushes(*one, 1);
  CHECK(Get(pushed[0], 1) == 0x3A5);
  CHECK(Get(pushed[0], 2) == 2);
  CHECK(Get(pushed[0], 3) == id);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Bytes{7, 8}});
  CHECK(All(pushed[0], 5) == std::vector<Bytes>{Text(kOtherXuid)});
  CHECK(
      one->Ask(0x39A, Writer().Varint(1, 0).Varint(2, id).Varint(3, 0).bytes())
          .empty());
  pushed = Pushes(*two, 1);
  CHECK(Get(pushed[0], 1) == 0x3A6);
  const auto refused = All(pushed[0], 2);
  REQUIRE(refused.size() == 1);
  CHECK(Get(refused[0], 1) == 1);
  CHECK(Get(refused[0], 2) == id);
  CHECK(Get(pushed[0], 3) == 0);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Text(kXuid)});
  // Not once it's taken down.
  CHECK(one->Ask(0x3A0, Writer().Varint(1, id).bytes()).empty());
  CHECK(two->Ask(0x3A2, summon).empty());
  pushed = Pushes(*two, 2);
  CHECK(Get(pushed[1], 1) == 0x3A6);
  CHECK(Get(pushed[1], 3) == 2);
}

TEST_CASE("Frpg2 server passes blue eye orb invasions on with their pushes",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(two->Ask(0x3B8, Status(60000, false, 10, 10)).empty());
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  REQUIRE(WaitFor(
      [&] { return All(one->Ask(0x3D2, Targets(60000, 10, 2)), 3).size(); }));
  CHECK(one->Ask(0x3D3, Invasion(2, 2)).empty());
  auto pushed = Pushes(*two, 1);
  CHECK(Get(pushed[0], 1) == 0x3C1);
  CHECK(Get(pushed[0], 2) == 1);
  CHECK(Get(pushed[0], 4) == 2);
  // What lets them in for its type only.
  CHECK(two->Ask(0x320, SendTo(1, Allow())).empty());
  CHECK(two->Ask(0x320, SendTo(1, Allow(0x3C3))).empty());
  pushed = Pushes(*one, 1);
  REQUIRE(pushed.size() == 1);
  CHECK(pushed[0] == Allow(0x3C3));
  // And what turns them away.
  CHECK(one->Ask(0x3D3, Invasion(2, 2)).empty());
  Pushes(*two, 2);
  CHECK(two->Ask(0x3D4, Writer().Varint(1, 1).Varint(2, 1).bytes()).empty());
  pushed = Pushes(*one, 2);
  CHECK(Get(pushed[1], 1) == 0x3C2);
  CHECK(Get(pushed[1], 2) == 2);
  // Not once they've less sin than that.
  CHECK(two->Ask(0x3B8, Status(60000, false, 10, 9)).empty());
  CHECK(one->Ask(0x3D3, Invasion(2, 2)).empty());
  pushed = Pushes(*one, 3);
  CHECK(Get(pushed[2], 1) == 0x3C2);
  CHECK(Get(pushed[2], 2) == 2);
  CHECK(two->client->Pushed().size() == 2);
}

TEST_CASE("Frpg2 server lists covenant members to hosts they may visit",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  // Blue sentinels with their seal.
  CHECK(two->Ask(0x3B8, CovenantStatus(160000, 2, 4)).empty());
  const auto visitors = FindVisitors(*one, 60000, 0);
  REQUIRE(visitors.size() == 1);
  CHECK(Get(visitors[0], 1) == 2);
  CHECK(All(visitors[0], 2) == std::vector<Bytes>{Text(kOtherXuid)});
  CHECK(All(one->Ask(0x3D5, Visitors(60000, 1)), 3).empty());
  // From 6 tiers below the host to 7 above.
  CHECK(All(one->Ask(0x3D5, Visitors(399999, 0)), 3).size() == 1);
  CHECK(All(one->Ask(0x3D5, Visitors(400000, 0)), 3).empty());
  CHECK(All(one->Ask(0x3D5, Visitors(30000, 0)), 3).size() == 1);
  CHECK(All(one->Ask(0x3D5, Visitors(29999, 0)), 3).empty());
  // Not the host.
  CHECK(All(two->Ask(0x3D5, Visitors(60000, 0)), 3).empty());
  // Nor without the seal.
  CHECK(two->Ask(0x3B8, CovenantStatus(160000, 2, 0)).empty());
  CHECK(WaitFor(
      [&] { return All(one->Ask(0x3D5, Visitors(60000, 0)), 3).empty(); }));
  // Bell keepers with theirs.
  CHECK(two->Ask(0x3B8, CovenantStatus(60000, 6, 5)).empty());
  FindVisitors(*one, 60000, 1);
  CHECK(WaitFor(
      [&] { return All(one->Ask(0x3D5, Visitors(60000, 0)), 3).empty(); }));
  // Anyone who can be invaded where a Rat King host is, from 3 tiers below
  // the host to 1 above.
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  FindVisitors(*one, 60000, 2);
  CHECK(All(one->Ask(0x3D5, Visitors(60000, 2, 101641)), 3).empty());
  CHECK(All(one->Ask(0x3D5, Visitors(40000, 2)), 3).size() == 1);
  CHECK(All(one->Ask(0x3D5, Visitors(39999, 2)), 3).empty());
  CHECK(All(one->Ask(0x3D5, Visitors(129999, 2)), 3).size() == 1);
  CHECK(All(one->Ask(0x3D5, Visitors(130000, 2)), 3).empty());
}

TEST_CASE("Frpg2 server passes visits on and refusals back",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(two->Ask(0x3B8, CovenantStatus(60000, 6, 5)).empty());
  FindVisitors(*one, 60000, 1);
  const auto visit = [](uint64_t player_id) {
    return Writer()
        .Varint(1, 10)
        .Varint(2, 101640)
        .Varint(3, 1)
        .Varint(4, player_id)
        .Bytes(5, Bytes{1, 2, 3})
        .bytes();
  };
  CHECK(one->Ask(0x3D6, visit(2)).empty());
  auto pushed = Pushes(*two, 1);
  CHECK(Get(pushed[0], 1) == 0x3CC);
  CHECK(Get(pushed[0], 2) == 1);
  CHECK(All(pushed[0], 3) == std::vector<Bytes>{Text(kXuid)});
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Bytes{1, 2, 3}});
  CHECK(Get(pushed[0], 5) == 1);
  CHECK(Get(pushed[0], 6) == 10);
  CHECK(Get(pushed[0], 7) == 101640);
  // The visitor's game turns the host down.
  CHECK(two->Ask(0x3D7, Writer()
                            .Varint(1, 1)
                            .Varint(2, 2)
                            .Varint(3, 10)
                            .Varint(4, 101640)
                            .Varint(5, 1)
                            .bytes())
            .empty());
  pushed = Pushes(*one, 1);
  CHECK(Get(pushed[0], 1) == 0x3CD);
  CHECK(Get(pushed[0], 2) == 2);
  CHECK(Get(pushed[0], 3) == 2);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Text(kOtherXuid)});
  CHECK(Get(pushed[0], 5) == 1);
  // Not once they've left the pool.
  CHECK(two->Ask(0x3B8, CovenantStatus(60000, 6, 0)).empty());
  CHECK(one->Ask(0x3D6, visit(2)).empty());
  pushed = Pushes(*one, 2);
  CHECK(Get(pushed[1], 1) == 0x3CD);
  CHECK(Get(pushed[1], 2) == 2);
  CHECK(two->client->Pushed().size() == 1);
  // Nor anyone it didn't list.
  CHECK(one->Ask(0x3D6, visit(99)).empty());
  pushed = Pushes(*one, 3);
  CHECK(Get(pushed[2], 1) == 0x3CD);
  CHECK(Get(pushed[2], 2) == 99);
}

TEST_CASE("Frpg2 server matches challengers with arena hosts",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  CHECK(one->Ask(0x3D9, HostMatch(kBlueArena, kBlueArenaCell, 0)).empty());
  // Anyone, whatever their soul memory.
  const auto matches =
      FindMatches(*two, SearchMatches(kBlueArena, kBlueArenaCell, 0, 9000000));
  REQUIRE(matches.size() == 1);
  CHECK(Get(matches[0], 1) == 1);
  CHECK(Get(matches[0], 2) == kBlueArena);
  CHECK(Get(matches[0], 3) == kBlueArenaCell);
  CHECK(All(matches[0], 4) == std::vector<Bytes>{Matching(60000)});
  CHECK(All(matches[0], 5) == std::vector<Bytes>{Text(kXuid)});
  // Not of the other mode, elsewhere or the player's own.
  CHECK(All(two->Ask(0x3DC, SearchMatches(kBlueArena, kBlueArenaCell, 1)), 1)
            .empty());
  CHECK(All(two->Ask(0x3DC, SearchMatches(kBloodArena, kBloodArenaCell, 0)), 1)
            .empty());
  CHECK(All(one->Ask(0x3DC, SearchMatches(kBlueArena, kBlueArenaCell, 0)), 1)
            .empty());
  CHECK(one->Ask(0x3DB, Writer()
                            .Varint(1, kBlueArena)
                            .Varint(2, kBlueArenaCell)
                            .Varint(3, 0)
                            .bytes())
            .empty());

  // The host's game hears of the challenger, and lets them in.
  CHECK(two->Ask(0x3DD, JoinMatch(kBlueArena, kBlueArenaCell, 1, 0)).empty());
  auto pushed = Pushes(*one, 1);
  CHECK(Get(pushed[0], 1) == 0x3E1);
  CHECK(Get(pushed[0], 2) == 2);
  CHECK(All(pushed[0], 3) == std::vector<Bytes>{Text(kOtherXuid)});
  CHECK(Get(pushed[0], 4) == kBlueArena);
  CHECK(Get(pushed[0], 5) == kBlueArenaCell);
  CHECK(Get(pushed[0], 6) == 0);
  const Bytes allow = Writer()
                          .Varint(1, 0x3E5)
                          .Varint(2, 1)
                          .Varint(3, kBlueArena)
                          .Varint(4, kBlueArenaCell)
                          .Bytes(5, Bytes{1, 2, 3})
                          .bytes();
  CHECK(one->Ask(0x320, Writer().Varint(1, 2).Bytes(2, allow).bytes()).empty());
  pushed = Pushes(*two, 1);
  CHECK(pushed[0] == allow);
  // Only once.
  CHECK(one->Ask(0x320, Writer().Varint(1, 2).Bytes(2, allow).bytes()).empty());
  std::this_thread::sleep_for(200ms);
  CHECK(two->client->Pushed().size() == 1);

  // Gone once the host gives up.
  CHECK(one->Ask(0x3DA, Writer()
                            .Varint(1, kBlueArena)
                            .Varint(2, kBlueArenaCell)
                            .Varint(3, 0)
                            .bytes())
            .empty());
  CHECK(WaitFor([&] {
    return All(two->Ask(0x3DC, SearchMatches(kBlueArena, kBlueArenaCell, 0)), 1)
        .empty();
  }));
}

TEST_CASE("Frpg2 server tells arena challengers they were turned down",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  // Brotherhood of Blood's pushes, numbered apart from Blue Sentinels'.
  CHECK(one->Ask(0x3D9, HostMatch(kBloodArena, kBloodArenaCell, 1)).empty());
  FindMatches(*two, SearchMatches(kBloodArena, kBloodArenaCell, 1));
  CHECK(two->Ask(0x3DD, JoinMatch(kBloodArena, kBloodArenaCell, 1, 1)).empty());
  auto pushed = Pushes(*one, 1);
  CHECK(Get(pushed[0], 1) == 0x3E0);
  CHECK(Get(pushed[0], 2) == 2);
  // The host's game turns the challenger down.
  CHECK(one->Ask(0x3DE, Writer()
                            .Varint(1, kBloodArena)
                            .Varint(2, kBloodArenaCell)
                            .Varint(3, 2)
                            .Varint(4, 1)
                            .Varint(5, 1)
                            .bytes())
            .empty());
  pushed = Pushes(*two, 1);
  CheckMatchRefusal(pushed[0], 1, 1, kXuid, kBloodArena, kBloodArenaCell, 1);
  // Nor once the host gave up.
  CHECK(one->Ask(0x3DA, Writer()
                            .Varint(1, kBloodArena)
                            .Varint(2, kBloodArenaCell)
                            .Varint(3, 1)
                            .bytes())
            .empty());
  CHECK(two->Ask(0x3DD, JoinMatch(kBloodArena, kBloodArenaCell, 1, 1)).empty());
  pushed = Pushes(*two, 2);
  CheckMatchRefusal(pushed[1], 1, 1, kXuid, kBloodArena, kBloodArenaCell, 0);
  CHECK(one->client->Pushed().size() == 1);
  // Nor anyone it didn't list.
  CHECK(
      two->Ask(0x3DD, JoinMatch(kBloodArena, kBloodArenaCell, 99, 1)).empty());
  pushed = Pushes(*two, 3);
  CheckMatchRefusal(pushed[2], 1, 99, "", kBloodArena, kBloodArenaCell, 0);
  // A host whose game left takes its match along.
  CHECK(one->Ask(0x3D9, HostMatch(kBloodArena, kBloodArenaCell, 1)).empty());
  FindMatches(*two, SearchMatches(kBloodArena, kBloodArenaCell, 1));
  one->Send(Packet(0x07, 0, 0));
  CHECK(WaitFor([&] {
    return All(two->Ask(0x3DC, SearchMatches(kBloodArena, kBloodArenaCell, 1)),
               1)
        .empty();
  }));
}

TEST_CASE("Frpg2 server shares summon signs", "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  const uint64_t id = Get(one->Ask(0x394, NewSign(60000)), 1);
  REQUIRE(id);
  const Bytes found = FindSigns(*two, SignList(60000));
  CHECK(All(found, 1).empty());
  const auto signs = All(found, 2);
  REQUIRE(signs.size() == 1);
  const auto sign = All(signs[0], 1);
  REQUIRE(sign.size() == 1);
  CHECK(Get(sign[0], 1) == 1);
  CHECK(Get(sign[0], 2) == id);
  CHECK(Get(signs[0], 2) == 10);
  CHECK(All(signs[0], 3) == std::vector<Bytes>{Matching(60000)});
  CHECK(All(signs[0], 4) == std::vector<Bytes>{Bytes{4, 5, 6}});
  CHECK(All(signs[0], 5) == std::vector<Bytes>{Text(kXuid)});
  CHECK(Get(signs[0], 6) == 5);
  CHECK(Get(signs[0], 7) == 1);
  // Only by number to a game that shows it already.
  const Bytes again = two->Ask(0x397, SignList(60000, {{1, id}}));
  CHECK(All(again, 2).empty());
  const auto shown = All(again, 1);
  REQUIRE(shown.size() == 1);
  CHECK(Get(shown[0], 1) == 1);
  CHECK(Get(shown[0], 2) == id);
  // Not the player's own, which the game isn't told is gone either.
  CHECK(one->Ask(0x397, SignList(60000)).empty());
  CHECK(one->Ask(0x397, SignList(60000, {{1, id}})).empty());
  std::this_thread::sleep_for(100ms);
  CHECK(one->client->Pushed().empty());
  // Nor in another cell.
  CHECK(two->Ask(0x397, SignList(60000, {}, 0, 6)).empty());
  // White signs of players from 1 tier below to 3 above.
  CHECK(All(two->Ask(0x397, SignList(20000)), 2).size() == 1);
  CHECK(All(two->Ask(0x397, SignList(19999)), 2).empty());
  CHECK(All(two->Ask(0x397, SignList(89999)), 2).size() == 1);
  CHECK(All(two->Ask(0x397, SignList(90000)), 2).empty());
}

TEST_CASE("Frpg2 server lists signs whose ring names the host's god",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  const uint64_t none = Get(one->Ask(0x394, NewSign(60000)), 1);
  const uint64_t third = Get(one->Ask(0x394, NewSign(60000, 1, 3)), 1);
  CHECK(Get(one->Ask(0x394, NewSign(60000, 1, 5)), 1));
  REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  const auto listed = [&](uint64_t soul_memory, uint64_t ring) {
    std::vector<uint64_t> ids;
    for (const Bytes& sign :
         All(two->Ask(0x397, SignList(soul_memory, {}, ring)), 2)) {
      ids.push_back(Get(All(sign, 1)[0], 2));
    }
    return ids;
  };
  // Without a ring only those without one.
  CHECK(listed(60000, 0) == std::vector<uint64_t>{none});
  CHECK(listed(60000, 3) == std::vector<uint64_t>{third});
  CHECK(listed(60000, 4).empty());
  // The ring widens white signs to 4 tiers below and 6 above.
  CHECK(listed(90000, 0).empty());
  CHECK(listed(90000, 3) == std::vector<uint64_t>{third});
}

TEST_CASE("Frpg2 server keeps signs up as long as the game does",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  std::atomic<uint64_t> ahead_ms = 0;
  Frpg2Server server(Store(relay), [&] { return SteadyMs() + ahead_ms; });
  auto one = Play(server, kXuid);
  const uint64_t id = Get(one->Ask(0x394, NewSign(60000)), 1);
  // How long each post of the sign lasts.
  const auto lifetimes = [&] {
    std::vector<int64_t> lifetimes;
    for (const nostr::Event& event : relay.events()) {
      if (event.kind == kPostKind) {
        const std::string* expiration = Tag(event, "expiration");
        REQUIRE(expiration);
        lifetimes.push_back(std::stoll(*expiration) - event.created_at);
      }
    }
    return lifetimes;
  };
  REQUIRE(WaitFor([&] { return lifetimes().size() == 1; }));
  CHECK(lifetimes()[0] == 120);
  // 2 minutes until heartbeats show how often the game sends them.
  CHECK(one->Ask(0x395, SignAt(id)).empty());
  REQUIRE(WaitFor([&] { return lifetimes().size() == 2; }));
  CHECK(lifetimes()[1] == 120);
  // Then half again as long as from one heartbeat to the next, posted again
  // only once the last post wouldn't last that long.
  ahead_ms += 40000;
  CHECK(one->Ask(0x395, SignAt(id)).empty());
  std::this_thread::sleep_for(100ms);
  CHECK(lifetimes().size() == 2);
  ahead_ms += 40000;
  CHECK(one->Ask(0x395, SignAt(id)).empty());
  REQUIRE(WaitFor([&] { return lifetimes().size() == 3; }));
  CHECK(lifetimes()[2] == 60);
  // Not less than 30 seconds.
  for (int i = 0; i < 4; ++i) {
    ahead_ms += 10000;
    CHECK(one->Ask(0x395, SignAt(id)).empty());
  }
  std::this_thread::sleep_for(100ms);
  CHECK(lifetimes().size() == 3);
  ahead_ms += 10000;
  CHECK(one->Ask(0x395, SignAt(id)).empty());
  REQUIRE(WaitFor([&] { return lifetimes().size() == 4; }));
  CHECK(lifetimes()[3] == 30);
  // Each post taking the last one's place.
  std::vector<nostr::EventId> posts;
  std::set<std::string> deleted;
  REQUIRE(WaitFor([&] {
    posts.clear();
    deleted.clear();
    for (const nostr::Event& event : relay.events()) {
      if (event.kind == kPostKind) {
        posts.push_back(event.id);
      } else if (const std::string* post = Tag(event, "e")) {
        deleted.insert(*post);
      }
    }
    return deleted.size() == 3;
  }));
  REQUIRE(posts.size() == 4);
  for (size_t i = 0; i < 3; ++i) {
    CHECK(deleted.contains(nostr::ToHex(posts[i])));
  }
}

TEST_CASE("Frpg2 server takes signs down when the game or the player does",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  const uint64_t id = Get(one->Ask(0x394, NewSign(60000)), 1);
  FindSigns(*two, SignList(60000));
  CHECK(one->Ask(0x396, SignAt(id)).empty());
  // Games that show it are told it's gone.
  REQUIRE(WaitFor(
      [&] { return two->Ask(0x397, SignList(60000, {{1, id}})).empty(); }));
  auto pushed = Pushes(*two, 1);
  REQUIRE(pushed.size() == 1);
  CHECK(Get(pushed[0], 1) == 0x39D);
  CHECK(Get(pushed[0], 2) == 1);
  CHECK(Get(pushed[0], 3) == id);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Text(kXuid)});
  // And when the player's game leaves.
  const uint64_t next = Get(one->Ask(0x394, NewSign(60000)), 1);
  FindSigns(*two, SignList(60000));
  one->Send(Packet(0x07, 0, 0));
  REQUIRE(WaitFor(
      [&] { return two->Ask(0x397, SignList(60000, {{1, next}})).empty(); }));
  pushed = Pushes(*two, 2);
  REQUIRE(pushed.size() == 2);
  CHECK(Get(pushed[1], 3) == next);
}

TEST_CASE("Frpg2 server passes summons on and refusals back",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  auto three = Play(second, "0x0009000000000003");
  const uint64_t id = Get(one->Ask(0x394, NewSign(60000)), 1);
  FindSigns(*two, SignList(60000));
  CHECK(two->Ask(0x398, Summon(1, id)).empty());
  auto pushed = Pushes(*one, 1);
  CHECK(Get(pushed[0], 1) == 0x39B);
  CHECK(Get(pushed[0], 2) == 2);
  CHECK(Get(pushed[0], 3) == id);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Bytes{7, 8}});
  CHECK(All(pushed[0], 5) == std::vector<Bytes>{Text(kOtherXuid)});
  // Not by another until the game answers.
  CHECK(three->Ask(0x398, Summon(1, id)).empty());
  CheckSignRefusal(Pushes(*three, 1)[0], 1, id, 1, kXuid);
  CHECK(one->client->Pushed().size() == 1);
  // The game turns the summon down.
  CHECK(one->Ask(0x39A, Writer()
                            .Varint(1, 10)
                            .Varint(2, id)
                            .Varint(3, 0)
                            .Varint(4, 2)
                            .Varint(5, 5)
                            .bytes())
            .empty());
  pushed = Pushes(*two, 1);
  REQUIRE(pushed.size() == 1);
  CheckSignRefusal(pushed[0], 1, id, 0, kXuid);
  // Nor with a sign it didn't list.
  CHECK(two->Ask(0x398, Summon(1, 12345)).empty());
  pushed = Pushes(*two, 2);
  REQUIRE(pushed.size() == 2);
  CheckSignRefusal(pushed[1], 1, 12345, 2, "");
  // Nor one taken down since.
  CHECK(one->Ask(0x396, SignAt(id)).empty());
  CHECK(two->Ask(0x398, Summon(1, id)).empty());
  pushed = Pushes(*two, 3);
  REQUIRE(pushed.size() == 3);
  CheckSignRefusal(pushed[2], 1, id, 2, kXuid);
}

TEST_CASE("Frpg2 server tells summoners when the sign's owner leaves",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  auto three = Play(second, "0x0009000000000003");
  const uint64_t taken = Get(one->Ask(0x394, NewSign(60000)), 1);
  const uint64_t id = Get(one->Ask(0x394, NewSign(60000)), 1);
  const uint64_t mirror = Get(
      one->Ask(
          0x39E,
          Writer().Bytes(1, Matching(60000)).Bytes(2, Bytes{4, 5, 6}).bytes()),
      1);
  REQUIRE(WaitFor(
      [&] { return All(two->Ask(0x397, SignList(60000)), 2).size() == 2; }));
  const Bytes mirror_list =
      Writer().Varint(1, 5).Bytes(2, Matching(60000)).bytes();
  REQUIRE(
      WaitFor([&] { return !All(three->Ask(0x3A1, mirror_list), 2).empty(); }));
  // Not when the game takes the sign down itself, as it does once it takes
  // the summon.
  CHECK(two->Ask(0x398, Summon(1, taken)).empty());
  Pushes(*one, 1);
  CHECK(one->Ask(0x396, SignAt(taken)).empty());
  CHECK(two->Ask(0x398, Summon(1, id)).empty());
  Pushes(*one, 2);
  const Bytes mirror_summon =
      Writer()
          .Message(1, Writer().Varint(1, 1).Varint(2, mirror))
          .Bytes(2, Bytes{7, 8})
          .bytes();
  CHECK(three->Ask(0x3A2, mirror_summon).empty());
  Pushes(*one, 3);
  // The owner's game leaves before answering.
  one->Send(Packet(0x07, 0, 0));
  auto pushed = Pushes(*two, 1);
  CHECK(Get(pushed[0], 1) == 0x39D);
  CHECK(Get(pushed[0], 2) == 1);
  CHECK(Get(pushed[0], 3) == id);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Text(kXuid)});
  pushed = Pushes(*three, 1);
  CHECK(Get(pushed[0], 1) == 0x3A7);
  CHECK(Get(pushed[0], 2) == 1);
  CHECK(Get(pushed[0], 3) == mirror);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Text(kXuid)});
  std::this_thread::sleep_for(200ms);
  CHECK(two->client->Pushed().size() == 1);
  CHECK(three->client->Pushed().size() == 1);
}

TEST_CASE("Frpg2 server shows the characters of players whose signs it found",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  // What the game tells of the player's character, and how it's asked for.
  const auto character = [](std::string_view look) {
    return Writer().Varint(1, 7).String(2, look).bytes();
  };
  const auto ask = [](uint64_t player_id) {
    return Writer().Varint(1, player_id).bytes();
  };
  const auto answer = [](uint64_t player_id, uint64_t id,
                         std::string_view look) {
    return Writer().Varint(1, player_id).Varint(2, id).String(3, look).bytes();
  };
  CHECK(one->Ask(0x3A8, character("look")).empty());
  const uint64_t id = Get(one->Ask(0x394, NewSign(60000)), 1);
  FindSigns(*two, SignList(60000));
  CHECK(two->Ask(0x3B3, ask(1)) == answer(1, 7, "look"));
  // The player's own.
  CHECK(one->Ask(0x3B3, ask(1)) == answer(1, 7, "look"));
  // As it changes, once the sign is posted again.
  CHECK(one->Ask(0x3A8, character("new look")).empty());
  CHECK(one->Ask(0x395, SignAt(id)).empty());
  CHECK(WaitFor([&] {
    two->Ask(0x397, SignList(60000, {{1, id}}));
    return two->Ask(0x3B3, ask(1)) == answer(1, 7, "new look");
  }));
  // Nothing of players it knows nothing of.
  CHECK(two->Ask(0x3B3, ask(99)) == answer(99, 0, ""));
}

TEST_CASE("Frpg2 server tells where players near the player's soul memory are",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  auto three = Play(second, "0x0009000000000003");
  auto four = Play(second, "0x0009000000000004");
  // Two players of tier 5 in area 10 and one of tier 9 in area 11, while the
  // player asking is in area 12.
  CHECK(two->Ask(0x3B8, Status(60000)).empty());
  CHECK(four->Ask(0x3B8, Status(60000)).empty());
  CHECK(three->Ask(0x3B8, Status(140000, false, 11)).empty());
  CHECK(one->Ask(0x3B8, Status(60000, false, 12)).empty());
  const auto areas = [&](uint64_t soul_memory) {
    return one->Ask(0x3FA, Writer().Bytes(1, Matching(soul_memory)).bytes());
  };
  // Each area and how many play there, as groups.
  const Bytes both{0x0B, 0x08, 0x0A, 0x10, 0x02, 0x0C,
                   0x0B, 0x08, 0x0B, 0x10, 0x01, 0x0C};
  REQUIRE(WaitFor([&] { return areas(100000) == both; }));
  // Those from 5 tiers below to 5 above.
  CHECK(areas(45000) == both);
  CHECK(areas(20000) == Bytes{0x0B, 0x08, 0x0A, 0x10, 0x02, 0x0C});
  CHECK(areas(300000).empty());
}

TEST_CASE("Frpg2 server without a store finds nothing",
          "[net][title_servers]") {
  Frpg2Server server;
  auto one = Play(server, kXuid);
  one->Tell(0x391, Writer()
                       .Varint(1, 10)
                       .Varint(2, 5)
                       .String(3, "stain")
                       .String(4, "death")
                       .bytes());
  CHECK(one->Ask(0x392, kList).empty());
  CHECK(one->Ask(0x3B2, kList) == Bytes{0x08, 0x0A});
  CHECK(one->Ask(0x3AE, kList) == Bytes{0x08, 0x0A});
  CHECK(one->Ask(0x3B8, {0x08, 0x01}).empty());
  CHECK(one->Ask(0x3F1, {0x08, 0x0A, 0x10, 0x05}).empty());
  CHECK(one->Ask(0x3F2, {0x08, 0x02}).empty());
  CHECK(one->Ask(0x3F0, {}) == Bytes{0x08, 0x00});
  CHECK(one->Ask(0x3F6, {}).empty());
  // Offerings go nowhere, and no one is ranked.
  CHECK(one->Ask(0x3F3, Offering(7, 1, "first")).empty());
  CHECK(one->Ask(0x3F4, RankingPage(1, 100)).empty());
  CHECK(one->Ask(0x3F8, {}) == Bytes{0x08, 0x00});
  const auto mine = All(one->Ask(0x3F5, Writer().Varint(1, 7).bytes()), 1);
  REQUIRE(mine.size() == 1);
  CheckRanked(mine[0], 1, 7, 0, 0, 0, "");
  // Arena matches the game hosts go nowhere, and it finds none.
  CHECK(one->Ask(0x3D9, HostMatch(kBlueArena, kBlueArenaCell, 0)).empty());
  CHECK(one->Ask(0x3DC, SearchMatches(kBlueArena, kBlueArenaCell, 0)).empty());
  CHECK(one->Ask(0x3DD, JoinMatch(kBlueArena, kBlueArenaCell, 2, 0)).empty());
  CheckMatchRefusal(Pushes(*one, 1)[0], 0, 2, "", kBlueArena, kBlueArenaCell,
                    0);
  // Guests and sessions joined and left, and connections in a session lost.
  for (const uint32_t type : {0x3E8, 0x3E9, 0x3EA, 0x3EB, 0x3F9}) {
    CHECK(one->Ask(type, {0x08, 0x01}).empty());
  }
  CHECK(one->Ask(0x3B8, Status(60000)).empty());
  CHECK(one->Ask(0x3D2, Targets(60000)) == Bytes{0x08, 0x0A, 0x10, 0x05});
  CHECK(one->Ask(0x3FA, Writer().Bytes(1, Matching(60000)).bytes()).empty());
  // Signs the game places go nowhere.
  const uint64_t id = Get(one->Ask(0x394, NewSign(60000)), 1);
  CHECK(id);
  CHECK(one->Ask(0x395, SignAt(id)).empty());
  CHECK(one->Ask(0x397, SignList(60000)).empty());
  CHECK(one->Ask(0x396, SignAt(id)).empty());
}

TEST_CASE("Frpg2 server counts the deaths of every player",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  const Bytes death = Writer().Varint(1, 10).Varint(2, 5).bytes();
  CHECK(one->Ask(0x3F1, death).empty());
  REQUIRE(WaitFor([&] { return relay.events().size() == 1; }));
  CHECK(one->Ask(0x3F1, death).empty());
  REQUIRE(WaitFor([&] { return relay.events().size() == 2; }));
  // What the game counted offline.
  CHECK(two->Ask(0x3F2, Writer().Varint(1, 3).bytes()).empty());
  REQUIRE(WaitFor([&] { return relay.events().size() == 3; }));
  CHECK(Get(one->Ask(0x3F0, {}), 1) == 5);
  CHECK(Get(two->Ask(0x3F0, {}), 1) == 5);
}

TEST_CASE("Frpg2 server ranks characters by what they offered",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  // How many events of |kind| the relay took.
  const auto taken = [&](uint32_t kind) {
    size_t taken = 0;
    for (const nostr::Event& event : relay.events()) {
      taken += event.kind == kind;
    }
    return taken;
  };
  // Each offering posted, and counted in the tally of all of them.
  const auto offered = [&](size_t offerings) {
    return WaitFor([&] {
      return taken(kPostKind) == offerings && taken(kRecordKind) == offerings;
    });
  };
  CHECK(one->Ask(0x3F3, Offering(7, 1, "first")).empty());
  REQUIRE(offered(1));
  // On top of what it offered before, which it takes back.
  CHECK(one->Ask(0x3F3, Offering(7, 2, "first")).empty());
  REQUIRE(offered(2));
  REQUIRE(WaitFor([&] { return taken(kDeletionKind) == 1; }));
  CHECK(two->Ask(0x3F3, Offering(9, 1, "second")).empty());
  REQUIRE(offered(3));
  CHECK(two->Ask(0x3F3, Offering(10, 1, "third")).empty());
  REQUIRE(offered(4));
  // Every Awestone offered, as the newest version of the tally holds.
  uint64_t total = 0;
  for (const nostr::Event& event : relay.events()) {
    if (event.kind == kRecordKind) {
      total = 0;
      for (size_t at = 16; at + 16 <= event.content.size(); at += 32) {
        total += std::stoull(event.content.substr(at, 16), nullptr, 16);
      }
    }
  }
  CHECK(total == 5);

  CHECK(Get(one->Ask(0x3F8, {}), 1) == 3);
  CHECK(Get(two->Ask(0x3F8, {}), 1) == 3);
  const auto ranked = All(two->Ask(0x3F4, RankingPage(1, 100)), 1);
  REQUIRE(ranked.size() == 3);
  CheckRanked(ranked[0], 1, 7, 1, 1, 3, "first");
  // Ties share a rank, and the next one follows it.
  std::set<uint64_t> tied;
  for (const Bytes& entry : {ranked[1], ranked[2]}) {
    CHECK(Get(entry, 1) == 2);
    CHECK(Get(entry, 4) == 2);
    CHECK(Get(entry, 5) == 1);
    tied.insert(Get(entry, 3));
  }
  CHECK(tied == std::set<uint64_t>{2, 3});
  const auto page = All(one->Ask(0x3F4, RankingPage(2, 1)), 1);
  REQUIRE(page.size() == 1);
  CHECK(Get(page[0], 3) == 2);
  CHECK(All(one->Ask(0x3F4, RankingPage(4, 100)), 1).empty());

  // The player's own characters, ranked or not.
  auto mine = All(one->Ask(0x3F5, Writer().Varint(1, 7).bytes()), 1);
  REQUIRE(mine.size() == 1);
  CheckRanked(mine[0], 1, 7, 1, 1, 3, "first");
  mine = All(one->Ask(0x3F5, Writer().Varint(1, 8).bytes()), 1);
  REQUIRE(mine.size() == 1);
  CheckRanked(mine[0], 1, 8, 0, 0, 0, "");
}

TEST_CASE("Frpg2 server rings bells for the players in the ringer's area",
          "[net][title_servers]") {
  FakeRelay relay;
  relay.Store();
  Frpg2Server first(Store(relay));
  Frpg2Server second(Store(relay));
  Frpg2Server third(Store(relay));
  auto one = Play(first, kXuid);
  auto two = Play(second, kOtherXuid);
  auto three = Play(third, "0x0009000000000003");
  CHECK(one->Ask(0x3B8, Status(60000, false, 10160000)).empty());
  CHECK(two->Ask(0x3B8, Status(60000, false, 10160000)).empty());
  CHECK(three->Ask(0x3B8, Status(60000, false, 10190000)).empty());
  // Once each server listens for notices to its player's area.
  REQUIRE(WaitFor([&] {
    size_t listening = 0;
    for (const std::string& text : relay.request_texts()) {
      listening +=
          text.find("\"#t\":[\"ABCD1234\"],\"#z\"") != std::string::npos;
    }
    return listening == 3;
  }));
  CHECK(one->Ask(0x3EE, Writer().Varint(1, 10160000).Bytes(2, Bytes{}).bytes())
            .empty());
  const auto pushed = Pushes(*two, 1);
  CHECK(Get(pushed[0], 1) == 0x3EF);
  CHECK(Get(pushed[0], 2) == 1);
  CHECK(Get(pushed[0], 3) == 10160000);
  CHECK(All(pushed[0], 4) == std::vector<Bytes>{Bytes{}});
  std::this_thread::sleep_for(200ms);
  CHECK(one->client->Pushed().empty());
  CHECK(three->client->Pushed().empty());
}

}  // namespace xe::net::title_servers::test
