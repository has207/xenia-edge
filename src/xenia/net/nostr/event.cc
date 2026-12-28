/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/nostr/event.h"

#include <string>

#include "xenia/net/xnet_secure.h"

#include "third_party/mbedtls/include/mbedtls/base64.h"
#include "third_party/mbedtls/include/mbedtls/platform_util.h"
#include "third_party/mbedtls/include/mbedtls/sha256.h"
#include "third_party/rapidjson/include/rapidjson/document.h"
#include "third_party/secp256k1/include/secp256k1.h"
#include "third_party/secp256k1/include/secp256k1_extrakeys.h"
#include "third_party/secp256k1/include/secp256k1_schnorrsig.h"

namespace xe::net::nostr {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

int Nibble(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

// For key pairs and signing, randomized against side channels.
const secp256k1_context* SigningContext() {
  static secp256k1_context* const context = [] {
    secp256k1_context* created =
        secp256k1_context_create(SECP256K1_CONTEXT_NONE);
    Bytes32 seed;
    Random(seed);
    // Fails only for the static context.
    [[maybe_unused]] const int randomized =
        secp256k1_context_randomize(created, seed.data());
    return created;
  }();
  return context;
}

// JSON.stringify's escaping, which NIP-01 hashes.
void AppendString(std::string& out, std::string_view text) {
  out.push_back('"');
  for (char c : text) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      default:
        if (uint8_t(c) < 0x20) {
          out += "\\u00";
          out.push_back(kHexDigits[uint8_t(c) >> 4]);
          out.push_back(kHexDigits[uint8_t(c) & 0xF]);
        } else {
          out.push_back(c);
        }
        break;
    }
  }
  out.push_back('"');
}

void AppendStrings(std::string& out, std::span<const std::string> strings) {
  out.push_back('[');
  for (size_t i = 0; i < strings.size(); ++i) {
    if (i) {
      out.push_back(',');
    }
    AppendString(out, strings[i]);
  }
  out.push_back(']');
}

void AppendTags(std::string& out,
                const std::vector<std::vector<std::string>>& tags) {
  out.push_back('[');
  for (size_t i = 0; i < tags.size(); ++i) {
    if (i) {
      out.push_back(',');
    }
    AppendStrings(out, tags[i]);
  }
  out.push_back(']');
}

void AppendEvent(std::string& out, const Event& event) {
  out += "{\"id\":";
  AppendString(out, ToHex(event.id));
  out += ",\"pubkey\":";
  AppendString(out, ToHex(event.pubkey));
  out += ",\"created_at\":" + std::to_string(event.created_at);
  out += ",\"kind\":" + std::to_string(event.kind);
  out += ",\"tags\":";
  AppendTags(out, event.tags);
  out += ",\"content\":";
  AppendString(out, event.content);
  out += ",\"sig\":";
  AppendString(out, ToHex(event.sig));
  out.push_back('}');
}

std::string_view View(const rapidjson::Value& value) {
  return {value.GetString(), value.GetStringLength()};
}

const rapidjson::Value* Member(const rapidjson::Value& object,
                               const char* name) {
  const auto member = object.FindMember(name);
  return member == object.MemberEnd() ? nullptr : &member->value;
}

bool HexMember(const rapidjson::Value& object, const char* name,
               std::span<uint8_t> bytes) {
  const auto* value = Member(object, name);
  return value && value->IsString() && FromHex(View(*value), bytes);
}

std::optional<Event> ParseEvent(const rapidjson::Value& object) {
  if (!object.IsObject()) {
    return std::nullopt;
  }
  Event event;
  if (!HexMember(object, "id", event.id) ||
      !HexMember(object, "pubkey", event.pubkey) ||
      !HexMember(object, "sig", event.sig)) {
    return std::nullopt;
  }
  const auto* created_at = Member(object, "created_at");
  const auto* kind = Member(object, "kind");
  const auto* tags = Member(object, "tags");
  const auto* content = Member(object, "content");
  if (!created_at || !created_at->IsInt64() || !kind || !kind->IsUint() ||
      !tags || !tags->IsArray() || !content || !content->IsString()) {
    return std::nullopt;
  }
  event.created_at = created_at->GetInt64();
  event.kind = kind->GetUint();
  event.content = View(*content);
  for (const auto& tag : tags->GetArray()) {
    if (!tag.IsArray()) {
      return std::nullopt;
    }
    auto& strings = event.tags.emplace_back();
    for (const auto& string : tag.GetArray()) {
      if (!string.IsString()) {
        return std::nullopt;
      }
      strings.emplace_back(View(string));
    }
  }
  return event;
}

}  // namespace

std::string ToHex(std::span<const uint8_t> bytes) {
  std::string hex;
  hex.reserve(bytes.size() * 2);
  for (uint8_t byte : bytes) {
    hex.push_back(kHexDigits[byte >> 4]);
    hex.push_back(kHexDigits[byte & 0xF]);
  }
  return hex;
}

bool FromHex(std::string_view hex, std::span<uint8_t> bytes) {
  if (hex.size() != bytes.size() * 2) {
    return false;
  }
  for (size_t i = 0; i < bytes.size(); ++i) {
    const int high = Nibble(hex[2 * i]);
    const int low = Nibble(hex[2 * i + 1]);
    if (high < 0 || low < 0) {
      return false;
    }
    bytes[i] = uint8_t(high << 4 | low);
  }
  return true;
}

std::string ToBase64(std::span<const uint8_t> bytes) {
  std::string text((bytes.size() + 2) / 3 * 4 + 1, '\0');
  size_t written = 0;
  mbedtls_base64_encode(reinterpret_cast<unsigned char*>(text.data()),
                        text.size(), &written, bytes.data(), bytes.size());
  text.resize(written);
  return text;
}

std::optional<std::vector<uint8_t>> FromBase64(std::string_view text) {
  std::vector<uint8_t> bytes(text.size() / 4 * 3 + 3);
  size_t written = 0;
  if (mbedtls_base64_decode(bytes.data(), bytes.size(), &written,
                            reinterpret_cast<const unsigned char*>(text.data()),
                            text.size())) {
    return std::nullopt;
  }
  bytes.resize(written);
  return bytes;
}

std::optional<Keys> Keys::FromSecret(const Bytes32& secret) {
  secp256k1_keypair keypair;
  if (!secp256k1_keypair_create(SigningContext(), &keypair, secret.data())) {
    return std::nullopt;
  }
  secp256k1_xonly_pubkey public_key;
  secp256k1_keypair_xonly_pub(SigningContext(), &public_key, nullptr, &keypair);
  mbedtls_platform_zeroize(&keypair, sizeof(keypair));
  Keys keys;
  keys.secret_ = secret;
  secp256k1_xonly_pubkey_serialize(SigningContext(), keys.public_key_.data(),
                                   &public_key);
  return keys;
}

Keys Keys::Generate() {
  Bytes32 secret;
  std::optional<Keys> keys;
  while (!keys) {
    Random(secret);
    keys = FromSecret(secret);
  }
  mbedtls_platform_zeroize(secret.data(), secret.size());
  return *keys;
}

Keys::~Keys() { mbedtls_platform_zeroize(secret_.data(), secret_.size()); }

Signature Keys::Sign(const Bytes32& message, const Bytes32& aux) const {
  secp256k1_keypair keypair;
  // The secret was checked when these keys were made.
  [[maybe_unused]] const int valid =
      secp256k1_keypair_create(SigningContext(), &keypair, secret_.data());
  Signature signature;
  secp256k1_schnorrsig_sign32(SigningContext(), signature.data(),
                              message.data(), &keypair, aux.data());
  mbedtls_platform_zeroize(&keypair, sizeof(keypair));
  return signature;
}

bool VerifySignature(const PublicKey& key, const Bytes32& message,
                     const Signature& signature) {
  secp256k1_xonly_pubkey public_key;
  return secp256k1_xonly_pubkey_parse(secp256k1_context_static, &public_key,
                                      key.data()) &&
         secp256k1_schnorrsig_verify(secp256k1_context_static, signature.data(),
                                     message.data(), message.size(),
                                     &public_key);
}

std::string Serialize(const Event& event) {
  std::string out = "[0,";
  AppendString(out, ToHex(event.pubkey));
  out += "," + std::to_string(event.created_at);
  out += "," + std::to_string(event.kind) + ",";
  AppendTags(out, event.tags);
  out.push_back(',');
  AppendString(out, event.content);
  out.push_back(']');
  return out;
}

EventId ComputeId(const Event& event) {
  const std::string serialized = Serialize(event);
  EventId id;
  mbedtls_sha256(reinterpret_cast<const unsigned char*>(serialized.data()),
                 serialized.size(), id.data(), 0);
  return id;
}

void Sign(Event& event, const Keys& keys) {
  event.pubkey = keys.public_key();
  event.id = ComputeId(event);
  Bytes32 aux;
  Random(aux);
  event.sig = keys.Sign(event.id, aux);
}

bool Verify(const Event& event) {
  return ComputeId(event) == event.id &&
         VerifySignature(event.pubkey, event.id, event.sig);
}

std::string EventJson(const Event& event) {
  std::string out;
  AppendEvent(out, event);
  return out;
}

std::string EventMessage(const Event& event) {
  std::string out = "[\"EVENT\",";
  AppendEvent(out, event);
  out.push_back(']');
  return out;
}

std::string RequestMessage(std::string_view subscription,
                           std::span<const Filter> filters) {
  std::string out = "[\"REQ\",";
  AppendString(out, subscription);
  for (const auto& filter : filters) {
    out += ",{";
    bool first = true;
    const auto key = [&](std::string_view name) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      AppendString(out, name);
      out.push_back(':');
    };
    if (!filter.kinds.empty()) {
      key("kinds");
      out.push_back('[');
      for (size_t i = 0; i < filter.kinds.size(); ++i) {
        if (i) {
          out.push_back(',');
        }
        out += std::to_string(filter.kinds[i]);
      }
      out.push_back(']');
    }
    if (!filter.authors.empty()) {
      key("authors");
      std::vector<std::string> authors;
      for (const PublicKey& author : filter.authors) {
        authors.push_back(ToHex(author));
      }
      AppendStrings(out, authors);
    }
    for (const auto& [name, values] : filter.tags) {
      key(std::string{'#', name});
      AppendStrings(out, values);
    }
    if (filter.since) {
      key("since");
      out += std::to_string(*filter.since);
    }
    if (filter.until) {
      key("until");
      out += std::to_string(*filter.until);
    }
    if (filter.limit) {
      key("limit");
      out += std::to_string(*filter.limit);
    }
    out.push_back('}');
  }
  out.push_back(']');
  return out;
}

std::string CloseMessage(std::string_view subscription) {
  std::string out = "[\"CLOSE\",";
  AppendString(out, subscription);
  out.push_back(']');
  return out;
}

std::optional<RelayMessage> ParseRelayMessage(std::string_view text) {
  rapidjson::Document document;
  // Iterative, as nesting too deep would overflow the stack otherwise.
  document.Parse<rapidjson::kParseIterativeFlag>(text.data(), text.size());
  if (document.HasParseError() || !document.IsArray() || document.Empty() ||
      !document[0].IsString()) {
    return std::nullopt;
  }
  const auto array = document.GetArray();
  const auto string_at = [&](rapidjson::SizeType i) {
    return i < array.Size() && array[i].IsString();
  };
  const std::string_view type = View(array[0]);
  RelayMessage message;
  if (type == "EVENT") {
    if (!string_at(1) || array.Size() < 3) {
      return std::nullopt;
    }
    auto event = ParseEvent(array[2]);
    if (!event) {
      return std::nullopt;
    }
    message.type = RelayMessage::Type::kEvent;
    message.subscription = View(array[1]);
    message.event = std::move(*event);
  } else if (type == "OK") {
    if (!string_at(1) || !FromHex(View(array[1]), message.event_id) ||
        array.Size() < 3 || !array[2].IsBool()) {
      return std::nullopt;
    }
    message.type = RelayMessage::Type::kOk;
    message.accepted = array[2].GetBool();
    if (string_at(3)) {
      message.message = View(array[3]);
    }
  } else if (type == "EOSE") {
    if (!string_at(1)) {
      return std::nullopt;
    }
    message.type = RelayMessage::Type::kEndOfStored;
    message.subscription = View(array[1]);
  } else if (type == "CLOSED") {
    if (!string_at(1)) {
      return std::nullopt;
    }
    message.type = RelayMessage::Type::kClosed;
    message.subscription = View(array[1]);
    if (string_at(2)) {
      message.message = View(array[2]);
    }
  } else if (type == "NOTICE" || type == "AUTH") {
    if (!string_at(1)) {
      return std::nullopt;
    }
    message.type = type == "NOTICE" ? RelayMessage::Type::kNotice
                                    : RelayMessage::Type::kAuth;
    message.message = View(array[1]);
  } else {
    return std::nullopt;
  }
  return message;
}

}  // namespace xe::net::nostr
