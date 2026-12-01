/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_NOSTR_SEAL_H_
#define XENIA_NET_NOSTR_SEAL_H_

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/net/nostr/event.h"

// What only those who share a secret can read on public relays.
namespace xe::net::nostr {

// HKDF-SHA256 of |secret| for |label|, without a salt.
Bytes32 Derive(std::span<const uint8_t> secret, std::string_view label);

// AES-256-GCM under |key|, as base64 for an event's content: a random nonce,
// the ciphertext and the tag. |context| is authenticated but not sent.
std::string Seal(const Bytes32& key, std::span<const uint8_t> plaintext,
                 std::span<const uint8_t> context = {});
std::optional<std::vector<uint8_t>> Open(const Bytes32& key,
                                         std::string_view sealed,
                                         std::span<const uint8_t> context = {});

}  // namespace xe::net::nostr

#endif  // XENIA_NET_NOSTR_SEAL_H_
