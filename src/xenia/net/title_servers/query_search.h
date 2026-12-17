/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_TITLE_SERVERS_QUERY_SEARCH_H_
#define XENIA_NET_TITLE_SERVERS_QUERY_SEARCH_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

// XOnlineQuerySearch, which some titles use to find their servers.
namespace xe::net::title_servers {

// The attribute a title requests to get server addresses.
inline constexpr uint32_t kServerAddressAttribute = 0x80200001;
// That address, laid out as an XNADDR.
inline constexpr size_t kServerAddressSize = 0x24;

// What a search asks for.
struct QuerySearch {
  // The most results a page holds.
  uint32_t page_size = 0;
  // IDs of the attributes to return.
  std::vector<uint32_t> attributes;
};

// A search request as titles send it, little-endian: title ID, dataset,
// procedure, page, page size, the number of attributes to return and to search
// by, then the ID and size of each attribute to return. Nullopt if the request
// is too short.
std::optional<QuerySearch> ParseQuerySearch(std::span<const uint8_t> request);

// Writes the results of |search| into |results|, which the title sees at
// |address|. The results list |servers| (IPv4, host order) when the search asks
// for server addresses and nothing otherwise. False if they don't fit.
bool WriteQueryResults(const QuerySearch& search,
                       std::span<const uint32_t> servers, uint32_t address,
                       std::span<uint8_t> results);

// The server IPv4, in host order, from a server address in the results.
uint32_t QueriedServer(std::span<const uint8_t, kServerAddressSize> address);

}  // namespace xe::net::title_servers

#endif  // XENIA_NET_TITLE_SERVERS_QUERY_SEARCH_H_
