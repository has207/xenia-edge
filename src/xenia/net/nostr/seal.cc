/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/nostr/seal.h"

#include <array>

#include "xenia/net/xnet_secure.h"

#include "third_party/mbedtls/include/mbedtls/gcm.h"
#include "third_party/mbedtls/include/mbedtls/hkdf.h"
#include "third_party/mbedtls/include/mbedtls/md.h"

namespace xe::net::nostr {
namespace {

constexpr size_t kNonceSize = 12;
constexpr size_t kTagSize = 16;

class Gcm {
 public:
  explicit Gcm(const Bytes32& key) {
    mbedtls_gcm_init(&context_);
    mbedtls_gcm_setkey(&context_, MBEDTLS_CIPHER_ID_AES, key.data(),
                       unsigned(key.size() * 8));
  }
  Gcm(const Gcm&) = delete;
  Gcm& operator=(const Gcm&) = delete;
  ~Gcm() { mbedtls_gcm_free(&context_); }

  mbedtls_gcm_context* get() { return &context_; }

 private:
  mbedtls_gcm_context context_;
};

}  // namespace

Bytes32 Derive(std::span<const uint8_t> secret, std::string_view label) {
  Bytes32 derived;
  mbedtls_hkdf(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), nullptr, 0,
               secret.data(), secret.size(),
               reinterpret_cast<const unsigned char*>(label.data()),
               label.size(), derived.data(), derived.size());
  return derived;
}

std::string Seal(const Bytes32& key, std::span<const uint8_t> plaintext,
                 std::span<const uint8_t> context) {
  std::vector<uint8_t> sealed(kNonceSize + plaintext.size() + kTagSize);
  Random(std::span(sealed).first(kNonceSize));
  Gcm gcm(key);
  mbedtls_gcm_crypt_and_tag(gcm.get(), MBEDTLS_GCM_ENCRYPT, plaintext.size(),
                            sealed.data(), kNonceSize, context.data(),
                            context.size(), plaintext.data(),
                            sealed.data() + kNonceSize, kTagSize,
                            sealed.data() + kNonceSize + plaintext.size());
  return ToBase64(sealed);
}

std::optional<std::vector<uint8_t>> Open(const Bytes32& key,
                                         std::string_view sealed,
                                         std::span<const uint8_t> context) {
  const auto bytes = FromBase64(sealed);
  if (!bytes || bytes->size() < kNonceSize + kTagSize) {
    return std::nullopt;
  }
  const size_t size = bytes->size() - kNonceSize - kTagSize;
  std::vector<uint8_t> plaintext(size);
  Gcm gcm(key);
  if (mbedtls_gcm_auth_decrypt(gcm.get(), size, bytes->data(), kNonceSize,
                               context.data(), context.size(),
                               bytes->data() + kNonceSize + size, kTagSize,
                               bytes->data() + kNonceSize, plaintext.data())) {
    return std::nullopt;
  }
  return plaintext;
}

}  // namespace xe::net::nostr
