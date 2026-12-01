/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/nostr/tls_trust.h"

#include <cstdlib>

#include "xenia/base/root_certificates.h"

namespace xe::net::nostr {
namespace {

size_t Count(const mbedtls_x509_crt& roots) {
  size_t count = 0;
  for (const mbedtls_x509_crt* cert = &roots; cert && cert->raw.len;
       cert = cert->next) {
    ++count;
  }
  return count;
}

}  // namespace

size_t LoadSystemRoots(mbedtls_x509_crt& roots) {
  const size_t before = Count(roots);
  const auto loaded = [&] { return Count(roots) - before; };
  // OpenSSL's overrides.
  if (const char* file = std::getenv("SSL_CERT_FILE")) {
    mbedtls_x509_crt_parse_file(&roots, file);
  }
  if (const char* dir = std::getenv("SSL_CERT_DIR")) {
    mbedtls_x509_crt_parse_path(&roots, dir);
  }
  if (loaded()) {
    return loaded();
  }
  for (const char* bundle : kRootCertificateBundles) {
    mbedtls_x509_crt_parse_file(&roots, bundle);
    if (loaded()) {
      return loaded();
    }
  }
  static constexpr const char* kDirectories[] = {
      "/system/etc/security/cacerts",  // Android
      "/etc/ssl/certs",
  };
  for (const char* directory : kDirectories) {
    mbedtls_x509_crt_parse_path(&roots, directory);
    if (loaded()) {
      break;
    }
  }
  return loaded();
}

bool ExpectServer(mbedtls_ssl_context& ssl, const std::string& host) {
  return !mbedtls_ssl_set_hostname(&ssl, host.c_str());
}

}  // namespace xe::net::nostr
