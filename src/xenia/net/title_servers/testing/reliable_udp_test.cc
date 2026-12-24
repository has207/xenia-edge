/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <cstdint>
#include <span>
#include <vector>

#include "third_party/zlib-ng/zlib-ng.h"
#include "xenia/net/title_servers/reliable_udp.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::title_servers::test {
namespace {

using Bytes = std::vector<uint8_t>;

constexpr uint16_t kServerFirst = 0x937;
constexpr uint16_t kClientFirst = 0x4DB;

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

void Append16(Bytes& out, uint16_t value) {
  out.push_back(uint8_t(value >> 8));
  out.push_back(uint8_t(value));
}

void Append32(Bytes& out, uint32_t value) {
  Append16(out, uint16_t(value >> 16));
  Append16(out, uint16_t(value));
}

Bytes Request(uint32_t type, uint32_t index, const Bytes& body) {
  Bytes message;
  Append32(message, 12);
  Append32(message, type);
  Append32(message, index);
  message.insert(message.end(), body.begin(), body.end());
  return message;
}

Bytes Fragment(uint16_t counter, bool compressed, uint16_t total, uint8_t index,
               const Bytes& data) {
  Bytes fragment;
  Append16(fragment, counter);
  fragment.push_back(compressed);
  fragment.insert(fragment.end(), 3, 0);
  Append16(fragment, total);
  fragment.push_back(0);
  fragment.push_back(index);
  Append16(fragment, uint16_t(data.size()));
  fragment.insert(fragment.end(), data.begin(), data.end());
  return fragment;
}

// Bytes that don't compress.
Bytes Noise(size_t size) {
  Bytes bytes(size);
  uint32_t state = 1;
  for (auto& byte : bytes) {
    state = state * 1103515245 + 12345;
    byte = uint8_t(state >> 16);
  }
  return bytes;
}

struct Client {
  Bytes Sent(size_t from_end = 0) const {
    return sent[sent.size() - 1 - from_end];
  }

  // Connects and takes the connection up.
  void Connect() {
    connection.Receive(Packet(0x02, kClientFirst, 0), 0);
    connection.Receive(Packet(0x31, 0, kServerFirst), 0);
  }

  std::vector<Bytes> sent;
  std::vector<ReliableRequest> requests;
  ReliableUdpConnection connection{{[this](std::span<const uint8_t> packet) {
                                      sent.emplace_back(packet.begin(),
                                                        packet.end());
                                    },
                                    [this](ReliableRequest request) {
                                      requests.push_back(std::move(request));
                                    }},
                                   kServerFirst};
};

const Bytes kRequestBody{0x0A, 0x03, 'a', 'b', 'c', 0x10, 0x01};

void SendRequest(Client& client, uint16_t sequence, uint64_t now_ms = 0) {
  const Bytes message = Request(0x386, 5, kRequestBody);
  client.connection.Receive(
      Packet(0x04, sequence, 0,
             Fragment(4, false, uint16_t(message.size()), 0, message)),
      now_ms);
}

}  // namespace

TEST_CASE("Reliable UDP answers a SYN", "[net][title_servers]") {
  Client client;
  const Bytes syn = Packet(0x02, kClientFirst, 0,
                           {0x12, 0x10, 0x20, 0x20, 0x00, 0x00, 0xA0, 0x00});
  client.connection.Receive(syn, 0);
  REQUIRE(client.sent.size() == 2);
  CHECK(client.sent[0] == Bytes{0xF5, 0x02, 0x37, 0x94, 0xDB, 0x32, 0xFF, 0x12,
                                0x10, 0x20, 0x20, 0x00, 0x01, 0x00, 0x00});
  CHECK(client.sent[1] == Bytes{0xF5, 0x02, 0x00, 0x04, 0xDB, 0x31, 0xFF});

  // One sent again gets the same answer.
  client.connection.Receive(syn, 100);
  REQUIRE(client.sent.size() == 4);
  CHECK(client.sent[2] == client.sent[0]);
  CHECK_FALSE(client.connection.closed());
}

TEST_CASE("Reliable UDP replies to requests", "[net][title_servers]") {
  Client client;
  client.Connect();
  SendRequest(client, kClientFirst + 1);
  REQUIRE(client.requests.size() == 1);
  const ReliableRequest& request = client.requests[0];
  CHECK(request.type == 0x386);
  CHECK(request.index == std::array<uint8_t, 4>{0, 0, 0, 5});
  CHECK(request.body == kRequestBody);
  CHECK(request.sequence == kClientFirst + 1);
  CHECK(client.Sent() == Packet(0x31, 0, kClientFirst + 1));

  client.connection.Reply(request, Bytes{0x08, 0x01}, 0);
  Bytes message{0x00, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x01};
  CHECK(client.Sent() ==
        Packet(0x34, kServerFirst + 1, kClientFirst + 1,
               Fragment(1, false, uint16_t(message.size()), 0, message)));
}

TEST_CASE("Reliable UDP takes each packet once and in order",
          "[net][title_servers]") {
  Client client;
  client.Connect();
  SendRequest(client, kClientFirst + 1);
  SendRequest(client, kClientFirst + 1);
  SendRequest(client, kClientFirst + 3);
  CHECK(client.requests.size() == 1);
  CHECK(client.Sent() == Packet(0x31, 0, kClientFirst + 1));
  SendRequest(client, kClientFirst + 2);
  CHECK(client.requests.size() == 2);
}

TEST_CASE("Reliable UDP sends again until acknowledged",
          "[net][title_servers]") {
  Client client;
  client.Connect();
  SendRequest(client, kClientFirst + 1);
  client.connection.Reply(client.requests[0], Bytes{0x08, 0x01}, 0);
  const size_t sent = client.sent.size();
  const Bytes reply = client.Sent();

  client.connection.Tick(999);
  CHECK(client.sent.size() == sent);
  client.connection.Tick(1000);
  REQUIRE(client.sent.size() == sent + 1);
  CHECK(client.Sent() == reply);
  client.connection.Tick(1199);
  CHECK(client.sent.size() == sent + 1);
  client.connection.Tick(1200);
  CHECK(client.sent.size() == sent + 2);

  client.connection.Receive(Packet(0x31, 0, kServerFirst + 1), 1300);
  client.connection.Tick(5000);
  CHECK(client.sent.size() == sent + 2);
  CHECK_FALSE(client.connection.closed());
}

TEST_CASE("Reliable UDP gives up on a client that stops acknowledging",
          "[net][title_servers]") {
  Client client;
  client.Connect();
  SendRequest(client, kClientFirst + 1);
  client.connection.Reply(client.requests[0], Bytes{0x08, 0x01}, 0);
  for (uint64_t now = 0; now < 30000; now += 200) {
    // Still heard from, as a client that only sends heartbeats is.
    client.connection.Receive(Packet(0x05, 0, kServerFirst), now);
    client.connection.Tick(now);
  }
  CHECK_FALSE(client.connection.closed());
  client.connection.Tick(30000);
  CHECK(client.connection.closed());
}

TEST_CASE("Reliable UDP unpacks compressed requests in fragments",
          "[net][title_servers]") {
  Client client;
  client.Connect();
  const Bytes body = Noise(2000);
  const Bytes message = Request(0x3B8, 12, body);
  Bytes packed(zng_compressBound(message.size()));
  size_t size = packed.size();
  REQUIRE(zng_compress(packed.data(), &size, message.data(), message.size()) ==
          Z_OK);
  packed.resize(size);
  REQUIRE(packed.size() > 1800);

  Bytes first;
  Append32(first, uint32_t(message.size()));
  first.insert(first.end(), packed.begin(), packed.begin() + 900);
  const Bytes second(packed.begin() + 900, packed.begin() + 1800);
  const Bytes third(packed.begin() + 1800, packed.end());
  const auto total = uint16_t(packed.size());
  client.connection.Receive(
      Packet(0x04, kClientFirst + 1, 0, Fragment(7, true, total, 0, first)), 0);
  client.connection.Receive(
      Packet(0x04, kClientFirst + 2, 0, Fragment(7, true, total, 1, second)),
      0);
  CHECK(client.requests.empty());
  client.connection.Receive(
      Packet(0x04, kClientFirst + 3, 0, Fragment(7, true, total, 2, third)), 0);
  REQUIRE(client.requests.size() == 1);
  CHECK(client.requests[0].type == 0x3B8);
  CHECK(client.requests[0].body == body);
  CHECK(client.requests[0].sequence == kClientFirst + 3);
}

TEST_CASE("Reliable UDP sends large replies compressed in fragments",
          "[net][title_servers]") {
  Client client;
  client.Connect();
  SendRequest(client, kClientFirst + 1);
  const size_t before = client.sent.size();
  const Bytes body = Noise(3000);
  client.connection.Reply(client.requests[0], body, 0);
  REQUIRE(client.sent.size() == before + 4);

  Bytes packed;
  uint32_t unpacked_size = 0;
  for (size_t i = 0; i < 4; ++i) {
    const Bytes& packet = client.sent[before + i];
    const uint16_t local = uint16_t(packet[2] | (packet[3] >> 4) << 8);
    const uint16_t remote = uint16_t(packet[4] | (packet[3] & 0xF) << 8);
    CHECK(local == kServerFirst + 1 + i);
    CHECK(packet[5] == (i ? 0x04 : 0x34));
    CHECK(remote == (i ? 0 : kClientFirst + 1));
    const uint8_t* fragment = packet.data() + 7;
    CHECK(fragment[2] == 1);
    CHECK(fragment[9] == i);
    size_t offset = 7 + 12;
    if (!i) {
      unpacked_size = uint32_t(packet[offset]) << 24 |
                      uint32_t(packet[offset + 1]) << 16 |
                      uint32_t(packet[offset + 2]) << 8 | packet[offset + 3];
      offset += 4;
    }
    packed.insert(packed.end(), packet.begin() + offset, packet.end());
  }
  // Deflate with the 8 KB window clients compress with.
  REQUIRE(packed.size() >= 2);
  CHECK(packed[0] == 0x58);
  Bytes message(unpacked_size);
  size_t size = message.size();
  REQUIRE(zng_uncompress(message.data(), &size, packed.data(), packed.size()) ==
          Z_OK);
  REQUIRE(size == 12 + 16 + body.size());
  CHECK(Bytes(message.begin() + 28, message.end()) == body);
}

TEST_CASE("Reliable UDP pushes messages", "[net][title_servers]") {
  Client client;
  client.Connect();
  client.connection.Push(Bytes{0x08, 0x02}, 0);
  const Bytes message{0x00, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x03,
                      0x20, 0xFF, 0xFF, 0xFF, 0xFF, 0x08, 0x02};
  CHECK(client.Sent() ==
        Packet(0x04, kServerFirst + 1, 0,
               Fragment(1, false, uint16_t(message.size()), 0, message)));
}

TEST_CASE("Reliable UDP answers heartbeats", "[net][title_servers]") {
  Client client;
  client.Connect();
  SendRequest(client, kClientFirst + 1);
  client.connection.Receive(Packet(0x05, 0, kServerFirst), 0);
  CHECK(client.Sent() == Packet(0x05, 0, kClientFirst + 1));
}

TEST_CASE("Reliable UDP closes when the client does", "[net][title_servers]") {
  Client client;
  client.Connect();
  client.connection.Receive(Packet(0x36, kClientFirst + 1, kServerFirst), 0);
  CHECK(client.Sent(1) == Packet(0x31, 0, kClientFirst + 1));
  CHECK(client.Sent() == Packet(0x36, kServerFirst + 1, kClientFirst + 1));
  CHECK(client.connection.closed());
}

TEST_CASE("Reliable UDP closes once the client goes silent",
          "[net][title_servers]") {
  Client client;
  client.Connect();
  client.connection.Tick(59999);
  CHECK_FALSE(client.connection.closed());
  client.connection.Tick(60000);
  CHECK(client.connection.closed());
}

}  // namespace xe::net::title_servers::test
