/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_BASE_ROOT_CERTIFICATES_H_
#define XENIA_BASE_ROOT_CERTIFICATES_H_

namespace xe {

// Where POSIX systems keep the bundle of root certificates they trust.
inline constexpr const char* kRootCertificateBundles[] = {
    "/etc/ssl/certs/ca-certificates.crt",  // Debian, Ubuntu, Arch
    "/etc/pki/tls/certs/ca-bundle.crt",    // Fedora, RHEL
    "/etc/ssl/ca-bundle.pem",              // openSUSE
    "/etc/ssl/cert.pem",                   // macOS, Alpine
};

}  // namespace xe

#endif  // XENIA_BASE_ROOT_CERTIFICATES_H_
