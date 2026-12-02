/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <thread>
#include <vector>

#include <asio.hpp>

#include "xenia/net/nat_probe.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::test {
namespace {

using asio::ip::udp;
using stun::Mapped;

constexpr uint32_t kMagicCookie = 0x2112A442;
// TEST-NET-3.
constexpr uint32_t kInternet = 0xCB007105;

void Write16(std::vector<uint8_t>& out, size_t at, uint16_t value) {
  out[at] = uint8_t(value >> 8);
  out[at + 1] = uint8_t(value);
}

void Write32(std::vector<uint8_t>& out, size_t at, uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out[at + i] = uint8_t(value >> (24 - 8 * i));
  }
}

// A response to |transaction| reporting |mapped| in the attribute |type|,
// XOR-MAPPED-ADDRESS or MAPPED-ADDRESS.
std::vector<uint8_t> Response(const stun::Transaction& transaction,
                              Mapped mapped, uint16_t type = 0x0020,
                              uint16_t message_type = 0x0101) {
  std::vector<uint8_t> out(32, 0);
  Write16(out, 0, message_type);
  Write16(out, 2, 12);
  Write32(out, 4, kMagicCookie);
  std::copy(transaction.begin(), transaction.end(), out.begin() + 8);
  Write16(out, 20, type);
  Write16(out, 22, 8);
  out[25] = 0x01;
  if (type == 0x0020) {
    mapped.port ^= uint16_t(kMagicCookie >> 16);
    mapped.address ^= kMagicCookie;
  }
  Write16(out, 26, mapped.port);
  Write32(out, 28, mapped.address);
  return out;
}

// A STUN server on the loopback that tells each asker it sees |mapped|, or
// stays silent without one.
class FakeStun {
 public:
  explicit FakeStun(std::optional<Mapped> mapped)
      : socket_(io_, {asio::ip::address_v4::loopback(), 0}), mapped_(mapped) {
    Receive();
    thread_ = std::thread([this] { io_.run(); });
  }
  ~FakeStun() {
    io_.stop();
    thread_.join();
  }

  StunServer server() const {
    return {"127.0.0.1", socket_.local_endpoint().port()};
  }
  int asked() const { return asked_; }

 private:
  void Receive() {
    socket_.async_receive_from(
        asio::buffer(buffer_), from_,
        [this](const asio::error_code& error, size_t size) {
          if (error) {
            return;
          }
          ++asked_;
          if (mapped_ && size >= 20) {
            stun::Transaction transaction;
            std::copy_n(buffer_.begin() + 8, 12, transaction.begin());
            asio::error_code ignored;
            socket_.send_to(asio::buffer(Response(transaction, *mapped_)),
                            from_, 0, ignored);
          }
          Receive();
        });
  }

  asio::io_context io_;
  udp::socket socket_;
  udp::endpoint from_;
  std::array<uint8_t, 512> buffer_;
  const std::optional<Mapped> mapped_;
  std::atomic<int> asked_{0};
  std::thread thread_;
};

}  // namespace

TEST_CASE("STUN binding responses tell the mapped address", "[net][nat]") {
  const stun::Transaction transaction{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
  const auto request = stun::BindingRequest(transaction);
  CHECK(request[0] == 0x00);
  CHECK(request[1] == 0x01);
  CHECK(request[2] == 0x00);
  CHECK(request[3] == 0x00);
  CHECK(request[4] == 0x21);
  CHECK(request[7] == 0x42);
  CHECK(
      std::equal(transaction.begin(), transaction.end(), request.begin() + 8));

  const Mapped mapped{kInternet, 40000};
  CHECK(stun::ParseBindingResponse(Response(transaction, mapped),
                                   transaction) == mapped);
  CHECK(stun::ParseBindingResponse(Response(transaction, mapped, 0x0001),
                                   transaction) == mapped);

  stun::Transaction other = transaction;
  other[0] ^= 1;
  CHECK_FALSE(stun::ParseBindingResponse(Response(transaction, mapped), other));
  // An error response.
  CHECK_FALSE(stun::ParseBindingResponse(
      Response(transaction, mapped, 0x0020, 0x0111), transaction));
  auto truncated = Response(transaction, mapped);
  truncated.resize(28);
  CHECK_FALSE(stun::ParseBindingResponse(truncated, transaction));
}

TEST_CASE("NAT probes tell cone, symmetric and no NAT apart", "[net][nat]") {
  FakeStun a(Mapped{kInternet, 40000}), b(Mapped{kInternet, 40000}),
      c(Mapped{kInternet, 40001});
  const std::vector<uint32_t> none;
  const std::vector<StunServer> same{a.server(), b.server()};
  const std::vector<StunServer> different{a.server(), c.server()};
  CHECK(ProbeNat(same, none) == NatType::kCone);
  CHECK(ProbeNat(different, none) == NatType::kSymmetric);
  const std::vector<uint32_t> local{0x0A000102, kInternet};
  CHECK(ProbeNat(same, local) == NatType::kOpen);
  // Only the first two that answer are asked.
  const std::vector<StunServer> three{a.server(), b.server(), c.server()};
  CHECK(ProbeNat(three, none) == NatType::kCone);
  CHECK(c.asked() == 1);
}

TEST_CASE("NAT probes with too few answers can't tell", "[net][nat]") {
  FakeStun answering(Mapped{kInternet, 40000}), also(Mapped{kInternet, 40000}),
      silent(std::nullopt);
  const std::vector<uint32_t> none;
  const std::vector<StunServer> one{silent.server(), answering.server()};
  CHECK(ProbeNat(one, none) == NatType::kUnknown);
  CHECK(silent.asked() == 3);
  const std::vector<StunServer> nobody{silent.server()};
  CHECK(ProbeNat(nobody, none) == NatType::kNoUdp);
  // A server whose name doesn't resolve is passed over.
  const std::vector<StunServer> unnamed{
      {"stun.invalid", 3478}, answering.server(), also.server()};
  CHECK(ProbeNat(unnamed, none) == NatType::kCone);
}

}  // namespace xe::net::test
