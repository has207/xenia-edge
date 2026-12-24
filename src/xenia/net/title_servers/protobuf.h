/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_TITLE_SERVERS_PROTOBUF_H_
#define XENIA_NET_TITLE_SERVERS_PROTOBUF_H_

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

// Protocol Buffers' wire format, without schemas.
namespace xe::net::title_servers::protobuf {

struct Field {
  uint32_t number = 0;
  uint8_t wire_type = 0;
  // Varint and fixed fields.
  uint64_t value = 0;
  // Length-delimited fields, and the fields of groups.
  std::span<const uint8_t> bytes;
};

// Nullopt when |message| is malformed.
std::optional<std::vector<Field>> Parse(std::span<const uint8_t> message);
// The first field numbered |number|, null without one.
const Field* Find(const std::vector<Field>& fields, uint32_t number);

class Writer {
 public:
  Writer& Varint(uint32_t number, uint64_t value);
  Writer& Bytes(uint32_t number, std::span<const uint8_t> bytes);
  Writer& String(uint32_t number, std::string_view text);
  Writer& Message(uint32_t number, const Writer& message);
  // |message| between start and end group tags, as older messages nest.
  Writer& Group(uint32_t number, const Writer& message);

  const std::vector<uint8_t>& bytes() const { return bytes_; }

 private:
  void Raw(uint64_t value);

  std::vector<uint8_t> bytes_;
};

}  // namespace xe::net::title_servers::protobuf

#endif  // XENIA_NET_TITLE_SERVERS_PROTOBUF_H_
