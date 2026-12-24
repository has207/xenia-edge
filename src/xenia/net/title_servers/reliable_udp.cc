/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/title_servers/reliable_udp.h"

#include <algorithm>
#include <optional>
#include <span>
#include <utility>

#include "third_party/zlib-ng/zlib-ng.h"
#include "xenia/base/logging.h"

namespace xe::net::title_servers {
namespace {

constexpr uint8_t kSyn = 0x02;
constexpr uint8_t kDat = 0x04;
constexpr uint8_t kHbt = 0x05;
constexpr uint8_t kFin = 0x06;
constexpr uint8_t kRst = 0x07;
constexpr uint8_t kAck = 0x31;
constexpr uint8_t kSynAck = 0x32;
constexpr uint8_t kDatAck = 0x34;
constexpr uint8_t kFinAck = 0x36;

constexpr size_t kHeaderSize = 7;
constexpr size_t kFragmentHeaderSize = 12;
constexpr size_t kMessageHeaderSize = 12;
constexpr uint16_t kSequences = 4096;
constexpr std::array<uint8_t, 8> kSynAckPayload{0x12, 0x10, 0x20, 0x20,
                                                0x00, 0x01, 0x00, 0x00};
constexpr size_t kMaxFragment = 900;
constexpr size_t kCompressFrom = 512;
constexpr int32_t kWindowBits = 13;
constexpr size_t kInFlight = 32;
constexpr uint32_t kPushType = 0x320;
// Messages that unpack to more are dropped.
constexpr uint32_t kMaxMessage = 1 << 20;

constexpr uint64_t kResendMs = 1000;
constexpr uint64_t kResendAgainMs = 200;
constexpr uint64_t kGiveUpMs = 30000;
constexpr uint64_t kSilenceMs = 60000;

uint16_t Next(uint16_t sequence) { return (sequence + 1) % kSequences; }

// Whether acknowledging |acknowledged| covers |sequence|, which is at most
// half the counter's range behind.
bool Covers(uint16_t acknowledged, uint16_t sequence) {
  return ((acknowledged - sequence) & (kSequences - 1)) < kSequences / 2;
}

uint16_t Get16(std::span<const uint8_t> bytes, size_t offset) {
  return uint16_t(bytes[offset] << 8 | bytes[offset + 1]);
}

uint32_t Get32(std::span<const uint8_t> bytes, size_t offset) {
  return uint32_t(bytes[offset]) << 24 | uint32_t(bytes[offset + 1]) << 16 |
         uint32_t(bytes[offset + 2]) << 8 | bytes[offset + 3];
}

void Put16(std::vector<uint8_t>& out, uint16_t value) {
  out.push_back(uint8_t(value >> 8));
  out.push_back(uint8_t(value));
}

void Put32(std::vector<uint8_t>& out, uint32_t value) {
  Put16(out, uint16_t(value >> 16));
  Put16(out, uint16_t(value));
}

std::vector<uint8_t> Encode(uint8_t opcode, uint16_t local, uint16_t remote,
                            std::span<const uint8_t> payload) {
  std::vector<uint8_t> packet{
      0xF5,
      0x02,
      uint8_t(local),
      uint8_t((local >> 8 & 0xF) << 4 | (remote >> 8 & 0xF)),
      uint8_t(remote),
      opcode,
      0xFF};
  packet.insert(packet.end(), payload.begin(), payload.end());
  return packet;
}

// Deflate with the 8 KB window clients compress with themselves.
std::optional<std::vector<uint8_t>> Compress(std::span<const uint8_t> data) {
  zng_stream stream = {};
  if (zng_deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, kWindowBits,
                       8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return std::nullopt;
  }
  std::vector<uint8_t> packed(zng_deflateBound(&stream, data.size()));
  stream.next_in = data.data();
  stream.avail_in = uint32_t(data.size());
  stream.next_out = packed.data();
  stream.avail_out = uint32_t(packed.size());
  const int32_t result = zng_deflate(&stream, Z_FINISH);
  packed.resize(stream.total_out);
  zng_deflateEnd(&stream);
  if (result != Z_STREAM_END) {
    return std::nullopt;
  }
  return packed;
}

}  // namespace

ReliableUdpConnection::ReliableUdpConnection(Handlers handlers,
                                             uint16_t first_sequence)
    : handlers_(std::move(handlers)),
      next_sequence_(first_sequence % kSequences) {}

void ReliableUdpConnection::Receive(std::span<const uint8_t> packet,
                                    uint64_t now_ms) {
  if (state_ == State::kClosed || packet.size() < kHeaderSize ||
      packet[0] != 0xF5 || packet[1] != 0x02) {
    return;
  }
  heard_ms_ = now_ms;
  const uint16_t local = uint16_t(packet[2] | (packet[3] >> 4) << 8);
  const uint16_t remote = uint16_t(packet[4] | (packet[3] & 0xF) << 8);
  const uint8_t opcode = packet[5];
  const auto payload = packet.subspan(kHeaderSize);
  switch (opcode) {
    case kSyn:
      // A SYN sent again gets the same answer, another starts over.
      if (state_ != State::kSynReceived || local != remote_) {
        state_ = State::kSynReceived;
        remote_ = local;
        syn_ack_ = next_sequence_;
        next_sequence_ = Next(next_sequence_);
        outbound_.clear();
        assembling_.clear();
      }
      SendPacket(kSynAck, syn_ack_, local, kSynAckPayload);
      SendPacket(kAck, 0, local);
      break;
    case kAck:
      if (state_ == State::kSynReceived) {
        state_ = State::kEstablished;
      }
      Acknowledged(remote);
      break;
    case kHbt:
      Acknowledged(remote);
      SendPacket(kHbt, 0, remote_);
      break;
    case kDat:
    case kDatAck:
    case kFinAck:
      if (opcode == kDatAck) {
        Acknowledged(remote);
      }
      Sequenced(opcode, local, payload);
      break;
    case kFin:
      SendPacket(kFinAck, next_sequence_, local);
      state_ = State::kClosed;
      break;
    case kRst:
      state_ = State::kClosed;
      break;
    default:
      break;
  }
  Flush(now_ms);
}

void ReliableUdpConnection::Tick(uint64_t now_ms) {
  if (state_ == State::kClosed) {
    return;
  }
  if (now_ms - heard_ms_ >= kSilenceMs) {
    state_ = State::kClosed;
    return;
  }
  if (!outbound_.empty() && outbound_.front().sent) {
    Outbound& oldest = outbound_.front();
    if (now_ms - oldest.first_sent_ms >= kGiveUpMs) {
      state_ = State::kClosed;
      return;
    }
    if (now_ms - oldest.sent_ms >=
        (oldest.resent ? kResendAgainMs : kResendMs)) {
      oldest.sent_ms = now_ms;
      oldest.resent = true;
      handlers_.send(oldest.packet);
    }
  }
  Flush(now_ms);
}

void ReliableUdpConnection::Reply(const ReliableRequest& request,
                                  std::span<const uint8_t> body,
                                  uint64_t now_ms) {
  std::vector<uint8_t> message;
  Put32(message, kMessageHeaderSize);
  Put32(message, 0);
  message.insert(message.end(), request.index.begin(), request.index.end());
  // What every reply carries ahead of its body.
  Put32(message, 0);
  Put32(message, 1);
  Put32(message, 0);
  Put32(message, 0);
  message.insert(message.end(), body.begin(), body.end());
  SendMessage(message, request.sequence, now_ms);
}

void ReliableUdpConnection::Push(std::span<const uint8_t> body,
                                 uint64_t now_ms) {
  std::vector<uint8_t> message;
  Put32(message, kMessageHeaderSize);
  Put32(message, kPushType);
  Put32(message, 0xFFFFFFFF);
  message.insert(message.end(), body.begin(), body.end());
  SendMessage(message, std::nullopt, now_ms);
}

void ReliableUdpConnection::SendPacket(uint8_t opcode, uint16_t local,
                                       uint16_t remote,
                                       std::span<const uint8_t> payload) {
  handlers_.send(Encode(opcode, local, remote, payload));
}

void ReliableUdpConnection::Acknowledged(uint16_t remote) {
  while (!outbound_.empty() && outbound_.front().sent &&
         Covers(remote, outbound_.front().sequence)) {
    outbound_.pop_front();
  }
}

void ReliableUdpConnection::Sequenced(uint8_t opcode, uint16_t local,
                                      std::span<const uint8_t> payload) {
  if (state_ == State::kListening) {
    return;
  }
  if (local != Next(remote_)) {
    // Sent again or out of order, the client sends it again once it hears
    // what came before was taken.
    SendPacket(kAck, 0, remote_);
    return;
  }
  state_ = State::kEstablished;
  remote_ = local;
  SendPacket(kAck, 0, local);
  if (opcode == kFinAck) {
    SendPacket(kFinAck, next_sequence_, local);
    state_ = State::kClosed;
    return;
  }
  Fragment(local, payload);
}

void ReliableUdpConnection::Fragment(uint16_t sequence,
                                     std::span<const uint8_t> payload) {
  if (payload.size() < kFragmentHeaderSize) {
    return;
  }
  const bool compressed = payload[2] != 0;
  const uint16_t total = Get16(payload, 6);
  const uint8_t index = payload[9];
  size_t offset = kFragmentHeaderSize;
  if (index == 0) {
    assembling_.clear();
    compressed_ = compressed;
    if (compressed) {
      if (payload.size() < offset + 4) {
        return;
      }
      unpacked_size_ = Get32(payload, offset);
      offset += 4;
    }
  }
  assembling_.insert(assembling_.end(), payload.begin() + offset,
                     payload.end());
  if (assembling_.size() < total) {
    return;
  }
  std::vector<uint8_t> message = std::move(assembling_);
  assembling_.clear();
  if (compressed_) {
    if (unpacked_size_ > kMaxMessage) {
      return;
    }
    std::vector<uint8_t> unpacked(unpacked_size_);
    size_t size = unpacked.size();
    if (zng_uncompress(unpacked.data(), &size, message.data(),
                       message.size()) != Z_OK ||
        size != unpacked.size()) {
      XELOGW("Title server: a message doesn't unpack");
      return;
    }
    message = std::move(unpacked);
  }
  if (message.size() < kMessageHeaderSize) {
    return;
  }
  ReliableRequest request;
  request.type = Get32(message, 4);
  std::copy_n(message.begin() + 8, request.index.size(), request.index.begin());
  request.body.assign(message.begin() + kMessageHeaderSize, message.end());
  request.sequence = sequence;
  // Replies to what this end never asks.
  if (!request.type) {
    return;
  }
  handlers_.request(std::move(request));
}

void ReliableUdpConnection::SendMessage(std::span<const uint8_t> message,
                                        std::optional<uint16_t> acknowledges,
                                        uint64_t now_ms) {
  if (state_ != State::kEstablished) {
    return;
  }
  std::vector<uint8_t> payload(message.begin(), message.end());
  const bool compress = payload.size() >= kCompressFrom;
  if (compress) {
    auto packed = Compress(payload);
    if (!packed) {
      return;
    }
    payload = std::move(*packed);
  }
  if (payload.size() > 0xFFFF) {
    XELOGW("Title server: a {}-byte message is too large to send",
           message.size());
    return;
  }
  size_t offset = 0;
  for (uint8_t index = 0; index == 0 || offset < payload.size(); ++index) {
    const size_t length = std::min(kMaxFragment, payload.size() - offset);
    std::vector<uint8_t> fragment;
    Put16(fragment, next_fragment_);
    fragment.push_back(compress);
    fragment.insert(fragment.end(), 3, 0);
    Put16(fragment, uint16_t(payload.size()));
    fragment.push_back(0);
    fragment.push_back(index);
    Put16(fragment, uint16_t(length));
    if (compress && index == 0) {
      Put32(fragment, uint32_t(message.size()));
    }
    fragment.insert(fragment.end(), payload.begin() + offset,
                    payload.begin() + offset + length);
    offset += length;
    // The first fragment of a reply acknowledges the request.
    const bool acknowledging = index == 0 && acknowledges;
    Outbound outbound;
    outbound.sequence = next_sequence_;
    outbound.packet = Encode(acknowledging ? kDatAck : kDat, next_sequence_,
                             acknowledging ? *acknowledges : 0, fragment);
    outbound_.push_back(std::move(outbound));
    next_sequence_ = Next(next_sequence_);
  }
  next_fragment_ = uint16_t(next_fragment_ + 1);
  Flush(now_ms);
}

void ReliableUdpConnection::Flush(uint64_t now_ms) {
  for (size_t i = 0; i < outbound_.size() && i < kInFlight; ++i) {
    Outbound& outbound = outbound_[i];
    if (!outbound.sent) {
      outbound.sent = true;
      outbound.first_sent_ms = outbound.sent_ms = now_ms;
      handlers_.send(outbound.packet);
    }
  }
}

}  // namespace xe::net::title_servers
