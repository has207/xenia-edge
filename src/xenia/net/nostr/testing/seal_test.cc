/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <string>
#include <string_view>
#include <vector>

#include "xenia/net/nostr/seal.h"

#include "third_party/catch/include/catch.hpp"

namespace xe::net::nostr::test {
namespace {

std::span<const uint8_t> AsBytes(std::string_view text) {
  return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

std::string AsText(const std::vector<uint8_t>& bytes) {
  return {bytes.begin(), bytes.end()};
}

// From Node's crypto: hkdfSync("sha256", secret, "", label, 32) and
// AES-256-GCM with nonce a0..ab and the context as additional data.
constexpr std::string_view kSecret =
    "000102030405060708090a0b0c0d0e0f1011121314151617";
constexpr std::string_view kRoomTag =
    "26173bf7022a5d29fdb0f6f39daea679446a188fca0fd0dc311387b47327492c";
constexpr std::string_view kRoomKey =
    "c08da764c57c6a33e4665da9ebec0a9d7bcddb43c3a534ae0945c5652cdd675c";
constexpr std::string_view kContext = "20001";
constexpr std::string_view kPlaintext =
    R"({"ufrag":"abcd","candidates":["udp 192.0.2.1 3074"]})";
constexpr std::string_view kSealed =
    "oKGio6Slpqeoqaqr0TyfDEHrYWDnnE6MCKg1EQdYE99WB8DiUdjbj9GsTZHWQQskX6X/"
    "VowCHmT6dQOViD9jzX0ZyubaBI+AmM2euNnYZdM=";

std::vector<uint8_t> SecretBytes() {
  std::vector<uint8_t> secret(kSecret.size() / 2);
  REQUIRE(FromHex(kSecret, secret));
  return secret;
}

TEST_CASE("Derives keys like another implementation", "[nostr]") {
  const auto secret = SecretBytes();
  CHECK(ToHex(Derive(secret, "room tag")) == kRoomTag);
  CHECK(ToHex(Derive(secret, "room key")) == kRoomKey);
}

TEST_CASE("Opens what another implementation sealed", "[nostr]") {
  const auto key = Derive(SecretBytes(), "room key");
  const auto opened = Open(key, kSealed, AsBytes(kContext));
  REQUIRE(opened);
  CHECK(AsText(*opened) == kPlaintext);
}

TEST_CASE("Sealed messages open only unchanged and in context", "[nostr]") {
  const auto key = Derive(SecretBytes(), "room key");
  CHECK_FALSE(Open(key, kSealed, AsBytes("20002")));
  CHECK_FALSE(Open(key, kSealed));
  CHECK_FALSE(
      Open(Derive(SecretBytes(), "room tag"), kSealed, AsBytes(kContext)));
  std::string tampered(kSealed);
  tampered[20] = tampered[20] == 'A' ? 'B' : 'A';
  CHECK_FALSE(Open(key, tampered, AsBytes(kContext)));
  CHECK_FALSE(Open(key, kSealed.substr(0, 36), AsBytes(kContext)));
  CHECK_FALSE(Open(key, "not base64!", AsBytes(kContext)));
}

TEST_CASE("Sealing round trips with a fresh nonce", "[nostr]") {
  const auto key = Derive(SecretBytes(), "room key");
  const std::string first = Seal(key, AsBytes(kPlaintext), AsBytes(kContext));
  const std::string second = Seal(key, AsBytes(kPlaintext), AsBytes(kContext));
  CHECK(first != second);
  const auto opened = Open(key, first, AsBytes(kContext));
  REQUIRE(opened);
  CHECK(AsText(*opened) == kPlaintext);
  const auto empty = Open(key, Seal(key, {}));
  REQUIRE(empty);
  CHECK(empty->empty());
}

}  // namespace
}  // namespace xe::net::nostr::test
