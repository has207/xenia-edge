/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/net/nostr/websocket.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::nostr::websocket::test {
namespace {

std::vector<uint8_t> Bytes(std::initializer_list<int> values) {
  std::vector<uint8_t> bytes;
  for (int value : values) {
    bytes.push_back(uint8_t(value));
  }
  return bytes;
}

std::span<const uint8_t> AsBytes(std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

// A server frame, never masked.
std::vector<uint8_t> ServerFrame(uint8_t first, std::string_view payload) {
  std::vector<uint8_t> frame{first};
  if (payload.size() < 126) {
    frame.push_back(uint8_t(payload.size()));
  } else if (payload.size() <= 0xFFFF) {
    frame.push_back(126);
    frame.push_back(uint8_t(payload.size() >> 8));
    frame.push_back(uint8_t(payload.size()));
  } else {
    frame.push_back(127);
    for (int shift = 56; shift >= 0; shift -= 8) {
      frame.push_back(uint8_t(uint64_t(payload.size()) >> shift));
    }
  }
  frame.insert(frame.end(), payload.begin(), payload.end());
  return frame;
}

std::vector<uint8_t> Join(std::initializer_list<std::vector<uint8_t>> parts) {
  std::vector<uint8_t> joined;
  for (const auto& part : parts) {
    joined.insert(joined.end(), part.begin(), part.end());
  }
  return joined;
}

TEST_CASE("Parses relay URLs", "[websocket]") {
  const auto relay = ParseUrl("wss://nos.lol");
  REQUIRE(relay);
  CHECK(relay->secure);
  CHECK(relay->host == "nos.lol");
  CHECK(relay->port == 443);
  CHECK(relay->path == "/");

  const auto local = ParseUrl("WS://Relay.Example:7777/nostr?x=1#frag");
  REQUIRE(local);
  CHECK_FALSE(local->secure);
  CHECK(local->host == "relay.example");
  CHECK(local->port == 7777);
  CHECK(local->path == "/nostr?x=1");

  const auto query = ParseUrl("ws://127.0.0.1?x=1");
  REQUIRE(query);
  CHECK(query->port == 80);
  CHECK(query->path == "/?x=1");

  for (const char* bad :
       {"https://nos.lol", "wss://", "wss://:443", "wss://nos.lol:",
        "wss://nos.lol:0", "wss://nos.lol:65536", "wss://nos.lol:4a",
        "wss://user@nos.lol", "wss://[::1]:7777", "wss://nos lol",
        "wss://nos.lol/a b", "wss://nos.lol/\r\nX: y", "nos.lol"}) {
    INFO(bad);
    CHECK_FALSE(ParseUrl(bad));
  }
}

TEST_CASE("Opening handshake", "[websocket]") {
  // RFC 6455 section 1.3.
  CHECK(AcceptFor("dGhlIHNhbXBsZSBub25jZQ==") ==
        "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
  const std::string key = MakeKey();
  CHECK(key.size() == 24);
  CHECK(key != MakeKey());

  CHECK(HandshakeRequest(*ParseUrl("wss://nos.lol"), "k") ==
        "GET / HTTP/1.1\r\nHost: nos.lol\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: k\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n");
  CHECK(HandshakeRequest(*ParseUrl("ws://localhost:7777/r"), "k")
            .starts_with("GET /r HTTP/1.1\r\nHost: localhost:7777\r\n"));

  const std::string accept = AcceptFor(key);
  const auto response = [&](std::string_view status, std::string_view headers) {
    return std::string(status) + "\r\n" + std::string(headers) + "\r\n";
  };
  CHECK(CheckHandshakeResponse(
      response("HTTP/1.1 101 Switching Protocols",
               "upgrade: WebSocket\r\nConnection: keep-alive, Upgrade\r\n"
               "Sec-WebSocket-Accept: " +
                   accept + "\r\nServer: x\r\n"),
      key));
  CHECK_FALSE(CheckHandshakeResponse(
      response("HTTP/1.1 101 Switching Protocols",
               "Upgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Accept: " +
                   AcceptFor("other") + "\r\n"),
      key));
  CHECK_FALSE(CheckHandshakeResponse(
      response("HTTP/1.1 503 Service Unavailable",
               "Upgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Accept: " +
                   accept + "\r\n"),
      key));
  CHECK_FALSE(CheckHandshakeResponse(
      response(
          "HTTP/1.1 101 Switching Protocols",
          "Connection: Upgrade\r\nSec-WebSocket-Accept: " + accept + "\r\n"),
      key));
  CHECK_FALSE(CheckHandshakeResponse(
      response("HTTP/1.1 101 Switching Protocols",
               "Upgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Accept: " +
                   accept + "\r\nSec-WebSocket-Extensions: deflate\r\n"),
      key));
}

TEST_CASE("Reads the time from the handshake", "[websocket]") {
  const auto date = [](std::string_view header) {
    return ResponseDate("HTTP/1.1 101 Switching Protocols\r\nServer: x\r\n" +
                        std::string(header) + "\r\n\r\n");
  };
  // RFC 9110's example.
  CHECK(date("Date: Sun, 06 Nov 1994 08:49:37 GMT") == 784111777);
  CHECK(date("date:Thu, 29 Feb 2024 23:59:59 GMT\r\nVia: y") == 1709251199);
  for (const char* bad :
       {"Via: y", "Last-Date: Sun, 06 Nov 1994 08:49:37 GMT",
        "Date:", "Date: soon", "Date: Sun, 31 Feb 2024 08:49:37 GMT",
        "Date: Sun, 06 Nov 1994 25:49:37 GMT",
        "Date: Sun, 06 Nov 1994 08:49:37 PST"}) {
    INFO(bad);
    CHECK_FALSE(date(bad));
  }
}

TEST_CASE("Encodes masked client frames", "[websocket]") {
  // RFC 6455 section 5.7.
  CHECK(
      EncodeFrame(Opcode::kText, AsBytes("Hello"), {0x37, 0xFA, 0x21, 0x3D}) ==
      Bytes(
          {0x81, 0x85, 0x37, 0xFA, 0x21, 0x3D, 0x7F, 0x9F, 0x4D, 0x51, 0x58}));

  const std::string medium(126, 'a');
  const auto medium_frame =
      EncodeFrame(Opcode::kText, AsBytes(medium), {0, 0, 0, 0});
  CHECK(std::vector<uint8_t>(medium_frame.begin(), medium_frame.begin() + 4) ==
        Bytes({0x81, 0xFE, 0x00, 0x7E}));
  CHECK(medium_frame.size() == 4 + 4 + 126);

  const std::string large(0x10000, 'a');
  const auto large_frame =
      EncodeFrame(Opcode::kBinary, AsBytes(large), {1, 2, 3, 4});
  CHECK(std::vector<uint8_t>(large_frame.begin(), large_frame.begin() + 10) ==
        Bytes({0x82, 0xFF, 0, 0, 0, 0, 0, 1, 0, 0}));
  CHECK(large_frame.size() == 10 + 4 + 0x10000);
  CHECK(large_frame[14] == ('a' ^ 1));
  CHECK(large_frame[17] == ('a' ^ 4));
}

TEST_CASE("Reads server frames", "[websocket]") {
  const std::string medium(256, 'm');
  const std::string large(0x10000, 'l');
  // RFC 6455 section 5.7's frames, with a ping inside a fragmented message.
  const auto stream =
      Join({Bytes({0x81, 0x05, 'H', 'e', 'l', 'l', 'o'}),
            Bytes({0x01, 0x03, 'H', 'e', 'l'}),
            Bytes({0x89, 0x05, 'H', 'e', 'l', 'l', 'o'}),
            Bytes({0x80, 0x02, 'l', 'o'}), ServerFrame(0x82, medium),
            ServerFrame(0x82, large), Bytes({0x8A, 0x00}),
            Bytes({0x88, 0x02, 0x03, 0xE8})});
  const auto check = [&](const std::vector<Message>& messages) {
    REQUIRE(messages.size() == 7);
    CHECK(messages[0].opcode == Opcode::kText);
    CHECK(messages[0].payload == "Hello");
    CHECK(messages[1].opcode == Opcode::kPing);
    CHECK(messages[1].payload == "Hello");
    CHECK(messages[2].opcode == Opcode::kText);
    CHECK(messages[2].payload == "Hello");
    CHECK(messages[3].opcode == Opcode::kBinary);
    CHECK(messages[3].payload == medium);
    CHECK(messages[4].payload == large);
    CHECK(messages[5].opcode == Opcode::kPong);
    CHECK(messages[6].opcode == Opcode::kClose);
    CHECK(messages[6].payload == "\x03\xE8");
  };

  FrameReader whole(1 << 20);
  std::vector<Message> messages;
  REQUIRE(whole.Read(stream, messages));
  check(messages);

  FrameReader trickle(1 << 20);
  messages.clear();
  bool read = true;
  for (uint8_t byte : stream) {
    read = read && trickle.Read({&byte, 1}, messages);
  }
  REQUIRE(read);
  check(messages);
}

TEST_CASE("Fails protocol errors", "[websocket]") {
  const std::vector<std::vector<uint8_t>> errors = {
      // Masked.
      Bytes({0x81, 0x85, 1, 2, 3, 4, 'a', 'b', 'c', 'd', 'e'}),
      // A reserved bit.
      Bytes({0xC1, 0x01, 'a'}),
      // An unknown opcode.
      Bytes({0x83, 0x00}),
      // A fragmented ping.
      Bytes({0x09, 0x00}),
      // A control frame over 125 bytes.
      Bytes({0x89, 0x7E, 0x00, 0x7E}),
      // A continuation with nothing to continue.
      Bytes({0x80, 0x01, 'a'}),
      // A new message inside a fragmented one.
      Bytes({0x01, 0x01, 'a', 0x81, 0x01, 'b'}),
      // A length with its top bit set.
      Bytes({0x82, 0x7F, 0x80, 0, 0, 0, 0, 0, 0, 0}),
  };
  for (size_t i = 0; i < errors.size(); ++i) {
    INFO(i);
    FrameReader reader(1 << 20);
    std::vector<Message> messages;
    CHECK_FALSE(reader.Read(errors[i], messages));
  }
}

TEST_CASE("Fails messages over the limit", "[websocket]") {
  std::vector<Message> messages;
  FrameReader single(10);
  CHECK(single.Read(ServerFrame(0x81, "0123456789"), messages));
  // The declared length fails before the payload arrives.
  CHECK_FALSE(single.Read(Bytes({0x81, 0x0B}), messages));

  FrameReader fragmented(10);
  CHECK(fragmented.Read(ServerFrame(0x01, "012345"), messages));
  CHECK_FALSE(fragmented.Read(ServerFrame(0x80, "6789a"), messages));
}

}  // namespace
}  // namespace xe::net::nostr::websocket::test
