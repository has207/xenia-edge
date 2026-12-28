/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_NOSTR_EVENT_H_
#define XENIA_NET_NOSTR_EVENT_H_

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Nostr events (NIP-01) and the messages clients and relays exchange.
namespace xe::net::nostr {

using Bytes32 = std::array<uint8_t, 32>;
// BIP-340 x-only.
using PublicKey = Bytes32;
using EventId = Bytes32;
using Signature = std::array<uint8_t, 64>;

std::string ToHex(std::span<const uint8_t> bytes);
// Lowercase or uppercase, false unless |hex| fills |bytes| exactly.
bool FromHex(std::string_view hex, std::span<uint8_t> bytes);
std::string ToBase64(std::span<const uint8_t> bytes);
std::optional<std::vector<uint8_t>> FromBase64(std::string_view text);

// A BIP-340 key pair, wiped when destroyed.
class Keys {
 public:
  // Nullopt when |secret| is zero or not below the curve order.
  static std::optional<Keys> FromSecret(const Bytes32& secret);
  static Keys Generate();

  Keys(const Keys& other) = default;
  Keys& operator=(const Keys& other) = default;
  ~Keys();

  const PublicKey& public_key() const { return public_key_; }
  // |aux| is BIP-340's auxiliary randomness.
  Signature Sign(const Bytes32& message, const Bytes32& aux) const;

 private:
  Keys() = default;

  Bytes32 secret_{};
  PublicKey public_key_{};
};

bool VerifySignature(const PublicKey& key, const Bytes32& message,
                     const Signature& signature);

struct Event {
  EventId id{};
  PublicKey pubkey{};
  int64_t created_at = 0;
  uint32_t kind = 0;
  std::vector<std::vector<std::string>> tags;
  std::string content;
  Signature sig{};

  bool operator==(const Event&) const = default;
};

// What NIP-01 hashes for the id.
std::string Serialize(const Event& event);
EventId ComputeId(const Event& event);
// Fills in the pubkey, id and signature.
void Sign(Event& event, const Keys& keys);
// The id matches the fields and the signature the id.
bool Verify(const Event& event);

// A REQ filter. Tag queries are by single-letter name, "#x" for 'x'.
struct Filter {
  std::vector<uint32_t> kinds;
  std::vector<PublicKey> authors;
  std::vector<std::pair<char, std::vector<std::string>>> tags;
  std::optional<int64_t> since;
  // Inclusive, as |since| is.
  std::optional<int64_t> until;
  // How many of the newest stored events relays send, not what comes after.
  std::optional<size_t> limit;
};

// An event as the JSON object EventMessage sends.
std::string EventJson(const Event& event);
std::string EventMessage(const Event& event);
std::string RequestMessage(std::string_view subscription,
                           std::span<const Filter> filters);
std::string CloseMessage(std::string_view subscription);

struct RelayMessage {
  enum class Type { kEvent, kOk, kEndOfStored, kClosed, kNotice, kAuth };

  Type type = Type::kNotice;
  // kEvent, kEndOfStored and kClosed.
  std::string subscription;
  // kEvent, not yet verified.
  Event event;
  // kOk.
  EventId event_id{};
  bool accepted = false;
  // kOk, kClosed and kNotice, or kAuth's challenge.
  std::string message;
};

std::optional<RelayMessage> ParseRelayMessage(std::string_view text);

}  // namespace xe::net::nostr

#endif  // XENIA_NET_NOSTR_EVENT_H_
