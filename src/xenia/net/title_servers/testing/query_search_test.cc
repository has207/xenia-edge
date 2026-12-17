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

#include "xenia/net/title_servers/query_search.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::title_servers::test {
namespace {

using Bytes = std::vector<uint8_t>;

// Where the title's results buffer is.
constexpr uint32_t kResults = 0x40001000;
// Offset of the request's attribute count.
constexpr size_t kAttributeCountOffset = 0x14;
constexpr uint32_t kHeaderSize = 0x10;
constexpr uint32_t kAttributeSize = 0x10;

void AppendLittle(Bytes& out, uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out.push_back(uint8_t(value >> shift));
  }
}

uint32_t Big(const Bytes& bytes, size_t offset) {
  return uint32_t(bytes[offset]) << 24 | uint32_t(bytes[offset + 1]) << 16 |
         uint32_t(bytes[offset + 2]) << 8 | bytes[offset + 3];
}

// A search request returning |attributes| (ID and size pairs), followed by
// |search_data|.
Bytes Request(const std::vector<std::pair<uint32_t, uint32_t>>& attributes,
              uint32_t page_size = 10, const Bytes& search_data = {},
              uint32_t searched = 0) {
  Bytes request;
  for (uint32_t value : {0x12340001u, 0xAAAAu, 1u, 0u, page_size,
                         uint32_t(attributes.size()), searched}) {
    AppendLittle(request, value);
  }
  for (const auto& [id, size] : attributes) {
    AppendLittle(request, id);
    AppendLittle(request, size);
  }
  request.insert(request.end(), search_data.begin(), search_data.end());
  return request;
}

const std::vector<std::pair<uint32_t, uint32_t>> kServerAttributes = {
    {kServerAddressAttribute, 0x24}, {0x80200002, 8}, {0x80200003, 0x10}};

// The data of result attribute |index|.
Bytes Data(const Bytes& results, uint32_t index) {
  const size_t entry = kHeaderSize + index * kAttributeSize;
  const uint32_t length = Big(results, entry + 4);
  const uint32_t pointer = Big(results, entry + 8);
  REQUIRE(pointer >= kResults);
  REQUIRE(pointer - kResults + length <= results.size());
  const auto start = results.begin() + (pointer - kResults);
  return Bytes(start, start + length);
}

Bytes Write(const Bytes& request, std::span<const uint32_t> servers,
            size_t size = 0x400) {
  const auto search = ParseQuerySearch(request);
  REQUIRE(search);
  Bytes results(size, 0xCD);
  REQUIRE(WriteQueryResults(*search, servers, kResults, results));
  return results;
}

TEST_CASE("Query search lists servers to titles that ask where they are",
          "[net][title_servers]") {
  const std::vector<uint32_t> servers = {0x0A000001, 0x0A000002};
  const Bytes results = Write(Request(kServerAttributes), servers);
  CHECK(Big(results, 0) == 2);
  CHECK(Big(results, 4) == 2);
  CHECK(Big(results, 8) == 6);
  CHECK(Big(results, 12) == kResults + kHeaderSize);
  for (uint32_t i = 0; i < 2; ++i) {
    const uint32_t first = i * 3;
    for (uint32_t j = 0; j < 3; ++j) {
      CHECK(Big(results, kHeaderSize + (first + j) * kAttributeSize) ==
            kServerAttributes[j].first);
    }
    const Bytes address = Data(results, first);
    REQUIRE(address.size() == kServerAddressSize);
    CHECK(QueriedServer(std::span<const uint8_t, kServerAddressSize>(
              address.data(), kServerAddressSize)) == servers[i]);
    const Bytes key_id = Data(results, first + 1);
    REQUIRE(key_id.size() == 8);
    // Key IDs have the title server type.
    CHECK((key_id[0] & 0xE0) == 0xE0);
    CHECK(Data(results, first + 2).size() == 16);
  }
  // Each server has its own key ID, the same every search.
  CHECK(Data(results, 1) != Data(results, 4));
  CHECK(Data(Write(Request(kServerAttributes), servers), 1) ==
        Data(results, 1));
}

TEST_CASE("Query search lists as many servers as a page holds",
          "[net][title_servers]") {
  const std::vector<uint32_t> servers = {0x0A000001, 0x0A000002};
  const Bytes results = Write(Request(kServerAttributes, 1), servers);
  CHECK(Big(results, 0) == 2);
  CHECK(Big(results, 4) == 1);
  CHECK(Big(results, 8) == 3);
  const Bytes none = Write(Request(kServerAttributes, 0), servers);
  CHECK(Big(none, 0) == 2);
  CHECK(Big(none, 4) == 0);
  CHECK(Big(none, 8) == 0);
}

TEST_CASE("Query search leaves attributes of no server empty",
          "[net][title_servers]") {
  const std::vector<uint32_t> servers = {0x0A000001};
  const Bytes results = Write(
      Request(
          {{kServerAddressAttribute, 0x24}, {0x00000001, 8}, {0x80200002, 8}}),
      servers);
  CHECK(Big(results, 8) == 3);
  const size_t other = kHeaderSize + kAttributeSize;
  CHECK(Big(results, other) == 0x00000001);
  CHECK(Big(results, other + 4) == 0);
  CHECK(Big(results, other + 8) == 0);
  // The key ID follows the address.
  const size_t data = kHeaderSize + 3 * kAttributeSize;
  CHECK(Big(results, kHeaderSize + 8) == kResults + data);
  CHECK(Big(results, other + kAttributeSize + 8) ==
        kResults + data + kServerAddressSize);
  const Bytes address = Data(results, 0);
  REQUIRE(address.size() == kServerAddressSize);
  CHECK(QueriedServer(std::span<const uint8_t, kServerAddressSize>(
            address.data(), kServerAddressSize)) == servers[0]);
}

TEST_CASE("Query search finds nothing when there are no servers",
          "[net][title_servers]") {
  const Bytes results = Write(Request(kServerAttributes), {});
  CHECK(Big(results, 0) == 0);
  CHECK(Big(results, 4) == 0);
  CHECK(Big(results, 8) == 0);
  CHECK(Big(results, 12) == kResults + kHeaderSize);
}

TEST_CASE("Query search finds nothing for searches of other attributes",
          "[net][title_servers]") {
  const std::vector<uint32_t> servers = {0x0A000001};
  const Bytes results = Write(Request({{0x00000001, 8}}), servers);
  CHECK(Big(results, 0) == 0);
  CHECK(Big(results, 4) == 0);
  CHECK(Big(results, 8) == 0);
  CHECK(Big(results, 12) == kResults + kHeaderSize);
  // Asking for keys without server addresses finds nothing too.
  const Bytes keys =
      Write(Request({{0x80200002, 8}, {0x80200003, 0x10}}), servers);
  CHECK(Big(keys, 0) == 0);
  CHECK(Big(keys, 4) == 0);
}

TEST_CASE("Query search fails when the results don't fit",
          "[net][title_servers]") {
  const std::vector<uint32_t> servers = {0x0A000001};
  const auto search = ParseQuerySearch(Request(kServerAttributes));
  REQUIRE(search);
  // The header, three attributes, then an address, key ID and key.
  Bytes results(kHeaderSize + 3 * kAttributeSize + 0x24 + 8 + 16);
  CHECK(WriteQueryResults(*search, servers, kResults, results));
  results.pop_back();
  CHECK_FALSE(WriteQueryResults(*search, servers, kResults, results));
  CHECK_FALSE(WriteQueryResults(*search, servers, kResults, {}));
}

TEST_CASE("Query search reads requests with what they search by",
          "[net][title_servers]") {
  const auto search =
      ParseQuerySearch(Request(kServerAttributes, 10, Bytes(0x18, 1), 1));
  REQUIRE(search);
  CHECK(search->page_size == 10);
  CHECK(search->attributes ==
        std::vector<uint32_t>{0x80200001, 0x80200002, 0x80200003});
}

TEST_CASE("Query search turns down requests cut short",
          "[net][title_servers]") {
  Bytes request = Request(kServerAttributes);
  request.resize(request.size() - 1);
  CHECK_FALSE(ParseQuerySearch(request));
  CHECK_FALSE(ParseQuerySearch(Bytes(0x1B)));
  Bytes many = Request({});
  many[kAttributeCountOffset] = 0xFF;
  many[kAttributeCountOffset + 1] = 0xFF;
  CHECK_FALSE(ParseQuerySearch(many));
}

}  // namespace
}  // namespace xe::net::title_servers::test
