/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_NOSTR_WEBSOCKET_H_
#define XENIA_NET_NOSTR_WEBSOCKET_H_

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The client side of RFC 6455 without I/O, which relays are reached over.
namespace xe::net::nostr::websocket {

struct Url {
  // wss rather than ws.
  bool secure = true;
  std::string host;
  uint16_t port = 443;
  // With the query, "/" when the URL has none.
  std::string path = "/";
};

std::optional<Url> ParseUrl(std::string_view text);

// A fresh Sec-WebSocket-Key.
std::string MakeKey();
// The Sec-WebSocket-Accept a server answers |key| with.
std::string AcceptFor(std::string_view key);
std::string HandshakeRequest(const Url& url, std::string_view key);
// |head| is the response up to and including its blank line.
bool CheckHandshakeResponse(std::string_view head, std::string_view key);
// The server's time from the Date header of |head|, in Unix time.
std::optional<int64_t> ResponseDate(std::string_view head);

enum class Opcode : uint8_t {
  kContinuation = 0x0,
  kText = 0x1,
  kBinary = 0x2,
  kClose = 0x8,
  kPing = 0x9,
  kPong = 0xA,
};

// One unfragmented frame, masked with |mask| as clients must.
std::vector<uint8_t> EncodeFrame(Opcode opcode,
                                 std::span<const uint8_t> payload,
                                 const std::array<uint8_t, 4>& mask);

struct Message {
  // Never kContinuation, a fragmented message has its first frame's opcode.
  Opcode opcode = Opcode::kText;
  std::string payload;
};

// Reassembles the server's frames into messages.
class FrameReader {
 public:
  explicit FrameReader(size_t max_message) : max_message_(max_message) {}

  // Appends the complete messages in what has arrived so far. False on a
  // protocol error or a message over the limit, after which the connection
  // must be failed.
  bool Read(std::span<const uint8_t> bytes, std::vector<Message>& messages);

 private:
  size_t max_message_;
  std::vector<uint8_t> pending_;
  // The data message whose frames are still arriving.
  std::optional<Opcode> fragmented_;
  std::string fragments_;
};

}  // namespace xe::net::nostr::websocket

#endif  // XENIA_NET_NOSTR_WEBSOCKET_H_
