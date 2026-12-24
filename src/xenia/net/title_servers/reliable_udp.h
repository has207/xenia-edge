/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_TITLE_SERVERS_RELIABLE_UDP_H_
#define XENIA_NET_TITLE_SERVERS_RELIABLE_UDP_H_

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace xe::net::title_servers {

// A request a client sent over a reliable UDP connection.
struct ReliableRequest {
  uint32_t type = 0;
  // Echoed by the reply as the client wrote it.
  std::array<uint8_t, 4> index{};
  std::vector<uint8_t> body;
  // The packet that completed it, which the reply acknowledges.
  uint16_t sequence = 0;
};

// The server's end of one client's connection over FromSoftware's reliable
// UDP: sequenced packets, sent again until acknowledged, that carry messages
// in fragments. Not thread safe.
class ReliableUdpConnection {
 public:
  struct Handlers {
    std::function<void(std::span<const uint8_t> packet)> send;
    std::function<void(ReliableRequest request)> request;
  };

  ReliableUdpConnection(Handlers handlers, uint16_t first_sequence);

  void Receive(std::span<const uint8_t> packet, uint64_t now_ms);
  // Sends again what wasn't acknowledged in time.
  void Tick(uint64_t now_ms);
  void Reply(const ReliableRequest& request, std::span<const uint8_t> body,
             uint64_t now_ms);
  // A message the client didn't ask for.
  void Push(std::span<const uint8_t> body, uint64_t now_ms);
  // The client closed or reset the connection, or went silent.
  bool closed() const { return state_ == State::kClosed; }

 private:
  enum class State { kListening, kSynReceived, kEstablished, kClosed };
  struct Outbound {
    uint16_t sequence = 0;
    std::vector<uint8_t> packet;
    bool sent = false;
    bool resent = false;
    uint64_t first_sent_ms = 0;
    uint64_t sent_ms = 0;
  };

  void SendPacket(uint8_t opcode, uint16_t local, uint16_t remote,
                  std::span<const uint8_t> payload = {});
  void Acknowledged(uint16_t remote);
  void Sequenced(uint8_t opcode, uint16_t local,
                 std::span<const uint8_t> payload);
  void Fragment(uint16_t sequence, std::span<const uint8_t> payload);
  void SendMessage(std::span<const uint8_t> message,
                   std::optional<uint16_t> acknowledges, uint64_t now_ms);
  void Flush(uint64_t now_ms);

  Handlers handlers_;
  State state_ = State::kListening;
  uint16_t next_sequence_;
  // What the SYN was answered with.
  uint16_t syn_ack_ = 0;
  // The client's last packet taken in order.
  uint16_t remote_ = 0;
  uint16_t next_fragment_ = 1;
  uint64_t heard_ms_ = 0;
  // Sequenced packets until the client acknowledges them.
  std::deque<Outbound> outbound_;
  // The fragments of the message arriving.
  std::vector<uint8_t> assembling_;
  bool compressed_ = false;
  uint32_t unpacked_size_ = 0;
};

}  // namespace xe::net::title_servers

#endif  // XENIA_NET_TITLE_SERVERS_RELIABLE_UDP_H_
