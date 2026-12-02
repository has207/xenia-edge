/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/nat_probe.h"

#include <algorithm>
#include <chrono>
#include <vector>

#include <asio.hpp>

#include "xenia/net/xnet_secure.h"

namespace xe::net {
namespace {

using Clock = std::chrono::steady_clock;
using asio::ip::udp;

constexpr uint32_t kMagicCookie = 0x2112A442;
constexpr uint16_t kBindingRequest = 0x0001;
constexpr uint16_t kBindingSuccess = 0x0101;
constexpr uint16_t kMappedAddress = 0x0001;
constexpr uint16_t kXorMappedAddress = 0x0020;
constexpr uint8_t kIpv4 = 0x01;
constexpr size_t kHeaderSize = 20;
constexpr int kAttempts = 3;
constexpr auto kAttemptWait = std::chrono::milliseconds(400);

uint16_t Read16(std::span<const uint8_t> bytes) {
  return uint16_t(bytes[0] << 8 | bytes[1]);
}

uint32_t Read32(std::span<const uint8_t> bytes) {
  return uint32_t(bytes[0]) << 24 | uint32_t(bytes[1]) << 16 |
         uint32_t(bytes[2]) << 8 | bytes[3];
}

// What |server| sees |socket| as, if it answers.
std::optional<stun::Mapped> Ask(asio::io_context& io, udp::socket& socket,
                                const udp::endpoint& server) {
  for (int attempt = 0; attempt < kAttempts; ++attempt) {
    stun::Transaction transaction;
    Random(transaction);
    const auto request = stun::BindingRequest(transaction);
    asio::error_code error;
    socket.send_to(asio::buffer(request), server, 0, error);
    if (error) {
      return std::nullopt;
    }
    const auto deadline = Clock::now() + kAttemptWait;
    while (Clock::now() < deadline) {
      std::array<uint8_t, 1024> buffer;
      udp::endpoint from;
      std::optional<size_t> received;
      socket.async_receive_from(
          asio::buffer(buffer), from,
          [&](const asio::error_code& error, size_t size) {
            if (!error) {
              received = size;
            }
          });
      io.restart();
      io.run_for(deadline - Clock::now());
      if (!received) {
        // Settles the receive before its buffer goes.
        socket.cancel();
        io.restart();
        io.run();
        break;
      }
      // Any source, as the transaction is what a reply has to match.
      if (const auto mapped = stun::ParseBindingResponse(
              {buffer.data(), *received}, transaction)) {
        return mapped;
      }
    }
  }
  return std::nullopt;
}

}  // namespace

std::string_view NatName(NatType type) {
  switch (type) {
    case NatType::kNoUdp:
      return "noudp";
    case NatType::kOpen:
      return "open";
    case NatType::kCone:
      return "cone";
    case NatType::kSymmetric:
      return "symmetric";
    default:
      return {};
  }
}

NatType ParseNat(std::string_view name) {
  for (const NatType type :
       {NatType::kNoUdp, NatType::kOpen, NatType::kCone, NatType::kSymmetric}) {
    if (name == NatName(type)) {
      return type;
    }
  }
  return NatType::kUnknown;
}

NatType ProbeNat(std::span<const StunServer> servers,
                 std::span<const uint32_t> local) {
  asio::io_context io;
  udp::socket socket(io);
  asio::error_code error;
  socket.open(udp::v4(), error);
  if (!error) {
    socket.bind({udp::v4(), 0}, error);
  }
  if (error) {
    return NatType::kUnknown;
  }
  udp::resolver resolver(io);
  std::vector<stun::Mapped> answers;
  for (const auto& server : servers) {
    if (answers.size() == 2) {
      break;
    }
    const auto endpoints = resolver.resolve(udp::v4(), server.host,
                                            std::to_string(server.port), error);
    if (error || endpoints.empty()) {
      continue;
    }
    if (const auto mapped = Ask(io, socket, *endpoints.begin())) {
      answers.push_back(*mapped);
    }
  }
  if (answers.empty()) {
    return NatType::kNoUdp;
  }
  if (std::ranges::find(local, answers[0].address) != local.end()) {
    return NatType::kOpen;
  }
  if (answers.size() < 2) {
    return NatType::kUnknown;
  }
  return answers[0] == answers[1] ? NatType::kCone : NatType::kSymmetric;
}

namespace stun {

std::array<uint8_t, 20> BindingRequest(const Transaction& transaction) {
  std::array<uint8_t, 20> request{};
  request[1] = uint8_t(kBindingRequest);
  for (int i = 0; i < 4; ++i) {
    request[4 + i] = uint8_t(kMagicCookie >> (24 - 8 * i));
  }
  std::ranges::copy(transaction, request.begin() + 8);
  return request;
}

std::optional<Mapped> ParseBindingResponse(std::span<const uint8_t> message,
                                           const Transaction& transaction) {
  if (message.size() < kHeaderSize || Read16(message) != kBindingSuccess ||
      Read32(message.subspan(4)) != kMagicCookie ||
      !std::ranges::equal(message.subspan(8, 12), transaction)) {
    return std::nullopt;
  }
  const size_t length = Read16(message.subspan(2));
  if (length % 4 || kHeaderSize + length > message.size()) {
    return std::nullopt;
  }
  std::optional<Mapped> mapped, xor_mapped;
  auto attributes = message.subspan(kHeaderSize, length);
  while (attributes.size() >= 4) {
    const uint16_t type = Read16(attributes);
    const size_t size = Read16(attributes.subspan(2));
    if (4 + size > attributes.size()) {
      return std::nullopt;
    }
    const auto value = attributes.subspan(4, size);
    if ((type == kMappedAddress || type == kXorMappedAddress) && size >= 8 &&
        value[1] == kIpv4) {
      Mapped address{Read32(value.subspan(4)), Read16(value.subspan(2))};
      if (type == kXorMappedAddress) {
        address.address ^= kMagicCookie;
        address.port ^= uint16_t(kMagicCookie >> 16);
        xor_mapped = address;
      } else {
        mapped = address;
      }
    }
    attributes = attributes.subspan(
        std::min(attributes.size(), 4 + ((size + 3) & ~size_t(3))));
  }
  return xor_mapped ? xor_mapped : mapped;
}

}  // namespace stun

}  // namespace xe::net
