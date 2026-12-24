/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/title_servers/protobuf.h"

namespace xe::net::title_servers::protobuf {
namespace {

enum WireType : uint8_t {
  kVarint = 0,
  kFixed64 = 1,
  kLengthDelimited = 2,
  kStartGroup = 3,
  kEndGroup = 4,
  kFixed32 = 5,
};

std::optional<uint64_t> ReadVarint(std::span<const uint8_t> bytes,
                                   size_t& offset) {
  uint64_t value = 0;
  for (unsigned shift = 0; shift < 64; shift += 7) {
    if (offset >= bytes.size()) {
      return std::nullopt;
    }
    const uint8_t byte = bytes[offset++];
    value |= uint64_t(byte & 0x7F) << shift;
    if (!(byte & 0x80)) {
      return value;
    }
  }
  return std::nullopt;
}

uint64_t ReadLittleEndian(std::span<const uint8_t> bytes) {
  uint64_t value = 0;
  for (size_t i = 0; i < bytes.size(); ++i) {
    value |= uint64_t(bytes[i]) << (8 * i);
  }
  return value;
}

// How deep groups may nest, as deep as messages may in protobuf's parsers.
constexpr int kMaxDepth = 100;

// The fields of |message| from |offset| up to the end of the group numbered
// |group|, or of |message| when 0. Leaves |offset| past the group's end tag
// and |group_end| at the tag.
std::optional<std::vector<Field>> ParseFields(std::span<const uint8_t> message,
                                              size_t& offset, uint32_t group,
                                              int depth, size_t& group_end) {
  std::vector<Field> fields;
  while (offset < message.size()) {
    const size_t at = offset;
    const auto key = ReadVarint(message, offset);
    if (!key || !(*key >> 3) || *key >> 35) {
      return std::nullopt;
    }
    Field field;
    field.number = uint32_t(*key >> 3);
    field.wire_type = uint8_t(*key & 7);
    switch (field.wire_type) {
      case kVarint: {
        const auto value = ReadVarint(message, offset);
        if (!value) {
          return std::nullopt;
        }
        field.value = *value;
        break;
      }
      case kFixed64:
      case kFixed32: {
        const size_t size = field.wire_type == kFixed64 ? 8 : 4;
        if (message.size() - offset < size) {
          return std::nullopt;
        }
        field.value = ReadLittleEndian(message.subspan(offset, size));
        offset += size;
        break;
      }
      case kLengthDelimited: {
        const auto size = ReadVarint(message, offset);
        if (!size || *size > message.size() - offset) {
          return std::nullopt;
        }
        field.bytes = message.subspan(offset, size_t(*size));
        offset += size_t(*size);
        break;
      }
      case kStartGroup: {
        const size_t start = offset;
        size_t end = 0;
        if (depth >= kMaxDepth ||
            !ParseFields(message, offset, field.number, depth + 1, end)) {
          return std::nullopt;
        }
        field.bytes = message.subspan(start, end - start);
        break;
      }
      case kEndGroup:
        if (!group || field.number != group) {
          return std::nullopt;
        }
        group_end = at;
        return fields;
      default:
        return std::nullopt;
    }
    fields.push_back(field);
  }
  if (group) {
    return std::nullopt;
  }
  return fields;
}

}  // namespace

std::optional<std::vector<Field>> Parse(std::span<const uint8_t> message) {
  size_t offset = 0;
  size_t end = 0;
  return ParseFields(message, offset, 0, 0, end);
}

const Field* Find(const std::vector<Field>& fields, uint32_t number) {
  for (const Field& field : fields) {
    if (field.number == number) {
      return &field;
    }
  }
  return nullptr;
}

Writer& Writer::Varint(uint32_t number, uint64_t value) {
  Raw(uint64_t(number) << 3 | kVarint);
  Raw(value);
  return *this;
}

Writer& Writer::Bytes(uint32_t number, std::span<const uint8_t> bytes) {
  Raw(uint64_t(number) << 3 | kLengthDelimited);
  Raw(bytes.size());
  bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
  return *this;
}

Writer& Writer::String(uint32_t number, std::string_view text) {
  return Bytes(number,
               {reinterpret_cast<const uint8_t*>(text.data()), text.size()});
}

Writer& Writer::Message(uint32_t number, const Writer& message) {
  return Bytes(number, message.bytes());
}

Writer& Writer::Group(uint32_t number, const Writer& message) {
  Raw(uint64_t(number) << 3 | kStartGroup);
  bytes_.insert(bytes_.end(), message.bytes().begin(), message.bytes().end());
  Raw(uint64_t(number) << 3 | kEndGroup);
  return *this;
}

void Writer::Raw(uint64_t value) {
  while (value >= 0x80) {
    bytes_.push_back(uint8_t(value | 0x80));
    value >>= 7;
  }
  bytes_.push_back(uint8_t(value));
}

}  // namespace xe::net::title_servers::protobuf
