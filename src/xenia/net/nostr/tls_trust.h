/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_NET_NOSTR_TLS_TRUST_H_
#define XENIA_NET_NOSTR_TLS_TRUST_H_

#include <cstddef>
#include <string>

#include "third_party/mbedtls/include/mbedtls/ssl.h"
#include "third_party/mbedtls/include/mbedtls/x509_crt.h"

namespace xe::net::nostr {

// Adds the root certificates the host trusts to |roots|, returning how many.
size_t LoadSystemRoots(mbedtls_x509_crt& roots);

// Has |ssl| accept only a certificate for |host| that the host trusts. Where
// the host can verify a chain itself it decides instead of Mbed TLS so roots
// it fetches on demand count. |host| must outlive the handshake.
bool ExpectServer(mbedtls_ssl_context& ssl, const std::string& host);

}  // namespace xe::net::nostr

#endif  // XENIA_NET_NOSTR_TLS_TRUST_H_
