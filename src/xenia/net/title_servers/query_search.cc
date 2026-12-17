/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/title_servers/query_search.h"

#include <algorithm>

#include "xenia/net/xnet_secure.h"

namespace xe::net::title_servers {
namespace {

// The request header, with the page size and attribute count.
constexpr size_t kRequestHeaderSize = 0x1C;
constexpr size_t kPageSizeOffset = 0x10;
constexpr size_t kAttributeCountOffset = 0x14;
// Each requested attribute: its ID and size.
constexpr size_t kRequestAttributeSize = 8;
// XONLINE_QUERY_SEARCHRESULT: total results found, results returned, attribute
// count and the attribute array's address.
constexpr size_t kResultsHeaderSize = 0x10;
// Each result attribute: its ID, data size and data address.
constexpr size_t kAttributeSize = 0x10;
// The key ID and key the title registers for a server.
constexpr uint32_t kServerKeyIdAttribute = 0x80200002;
constexpr uint32_t kServerKeyAttribute = 0x80200003;
constexpr size_t kKeyIdSize = 8;
constexpr size_t kKeySize = 16;
// Where a server's address holds its IPv4, as an XNADDR's inaOnline.
constexpr size_t kServerAddressOffset = 4;

uint32_t ReadLittle(std::span<const uint8_t> bytes, size_t offset) {
  return uint32_t(bytes[offset]) | uint32_t(bytes[offset + 1]) << 8 |
         uint32_t(bytes[offset + 2]) << 16 | uint32_t(bytes[offset + 3]) << 24;
}

void WriteBig(std::span<uint8_t> bytes, size_t offset, uint32_t value) {
  bytes[offset] = uint8_t(value >> 24);
  bytes[offset + 1] = uint8_t(value >> 16);
  bytes[offset + 2] = uint8_t(value >> 8);
  bytes[offset + 3] = uint8_t(value);
}

// Data size of attribute |id|, 0 for attributes that don't describe a server.
size_t DataSize(uint32_t id) {
  switch (id) {
    case kServerAddressAttribute:
      return kServerAddressSize;
    case kServerKeyIdAttribute:
      return kKeyIdSize;
    case kServerKeyAttribute:
      return kKeySize;
  }
  return 0;
}

}  // namespace

std::optional<QuerySearch> ParseQuerySearch(std::span<const uint8_t> request) {
  if (request.size() < kRequestHeaderSize) {
    return std::nullopt;
  }
  const uint32_t count = ReadLittle(request, kAttributeCountOffset);
  if (count > (request.size() - kRequestHeaderSize) / kRequestAttributeSize) {
    return std::nullopt;
  }
  QuerySearch search;
  search.page_size = ReadLittle(request, kPageSizeOffset);
  for (uint32_t i = 0; i < count; ++i) {
    search.attributes.push_back(ReadLittle(
        request, kRequestHeaderSize + size_t(i) * kRequestAttributeSize));
  }
  return search;
}

bool WriteQueryResults(const QuerySearch& search,
                       std::span<const uint32_t> servers, uint32_t address,
                       std::span<uint8_t> results) {
  const bool finds_servers =
      std::ranges::find(search.attributes, kServerAddressAttribute) !=
      search.attributes.end();
  const size_t found = finds_servers ? servers.size() : 0;
  const size_t returned = std::min<size_t>(found, search.page_size);
  size_t data_size = 0;
  for (uint32_t id : search.attributes) {
    data_size += DataSize(id);
  }
  const size_t attributes_size =
      returned * search.attributes.size() * kAttributeSize;
  const size_t size =
      kResultsHeaderSize + attributes_size + returned * data_size;
  if (results.size() < size) {
    return false;
  }
  std::fill_n(results.begin(), size, uint8_t(0));
  WriteBig(results, 0, uint32_t(found));
  WriteBig(results, 4, uint32_t(returned));
  WriteBig(results, 8, uint32_t(returned * search.attributes.size()));
  WriteBig(results, 12, address + uint32_t(kResultsHeaderSize));
  size_t entry = kResultsHeaderSize;
  size_t data = kResultsHeaderSize + attributes_size;
  for (size_t i = 0; i < returned; ++i) {
    for (uint32_t id : search.attributes) {
      WriteBig(results, entry, id);
      if (const size_t length = DataSize(id)) {
        WriteBig(results, entry + 4, uint32_t(length));
        WriteBig(results, entry + 8, address + uint32_t(data));
        const auto out = results.subspan(data, length);
        if (id == kServerAddressAttribute) {
          WriteBig(out, kServerAddressOffset, servers[i]);
        } else if (id == kServerKeyIdAttribute) {
          // Unique per server and the same in every search.
          out[0] = secure::kTitleServerKeyType;
          WriteBig(out, 4, servers[i]);
        }
        // Title server traffic isn't encrypted so the key stays zero.
        data += length;
      }
      entry += kAttributeSize;
    }
  }
  return true;
}

uint32_t QueriedServer(std::span<const uint8_t, kServerAddressSize> address) {
  return uint32_t(address[kServerAddressOffset]) << 24 |
         uint32_t(address[kServerAddressOffset + 1]) << 16 |
         uint32_t(address[kServerAddressOffset + 2]) << 8 |
         address[kServerAddressOffset + 3];
}

}  // namespace xe::net::title_servers
