/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/nostr/tls_trust.h"

#include "xenia/base/platform_win.h"

#include <wincrypt.h>  // NOLINT(build/include_order)

namespace xe::net::nostr {
namespace {

// Builds the chain the server sent with Windows and checks it for a TLS server
// named |host|. Windows fetches the roots it doesn't have yet.
bool VerifyChain(const mbedtls_x509_crt& leaf, const std::string& host) {
  HCERTSTORE sent = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0,
                                  CERT_STORE_CREATE_NEW_FLAG, nullptr);
  if (!sent) {
    return false;
  }
  PCCERT_CONTEXT leaf_context = nullptr;
  for (const mbedtls_x509_crt* cert = &leaf; cert && cert->raw.len;
       cert = cert->next) {
    CertAddEncodedCertificateToStore(
        sent, X509_ASN_ENCODING, cert->raw.p, DWORD(cert->raw.len),
        CERT_STORE_ADD_ALWAYS, cert == &leaf ? &leaf_context : nullptr);
  }
  bool trusted = false;
  if (leaf_context) {
    LPSTR server_auth = const_cast<LPSTR>(szOID_PKIX_KP_SERVER_AUTH);
    CERT_CHAIN_PARA chain_para = {sizeof(chain_para)};
    chain_para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
    chain_para.RequestedUsage.Usage.cUsageIdentifier = 1;
    chain_para.RequestedUsage.Usage.rgpszUsageIdentifier = &server_auth;
    PCCERT_CHAIN_CONTEXT chain = nullptr;
    if (CertGetCertificateChain(nullptr, leaf_context, nullptr, sent,
                                &chain_para, 0, nullptr, &chain)) {
      std::wstring name(host.begin(), host.end());
      SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl_para = {};
      ssl_para.cbSize = sizeof(ssl_para);
      ssl_para.dwAuthType = AUTHTYPE_SERVER;
      ssl_para.pwszServerName = name.data();
      CERT_CHAIN_POLICY_PARA policy_para = {sizeof(policy_para)};
      policy_para.pvExtraPolicyPara = &ssl_para;
      CERT_CHAIN_POLICY_STATUS status = {sizeof(status)};
      trusted = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain,
                                                 &policy_para, &status) &&
                !status.dwError;
      CertFreeCertificateChain(chain);
    }
    CertFreeCertificateContext(leaf_context);
  }
  CertCloseStore(sent, 0);
  return trusted;
}

// Mbed TLS calls this for each certificate it chained, the server's own last.
int Verify(void* host, mbedtls_x509_crt* cert, int depth, uint32_t* flags) {
  *flags = !depth && !VerifyChain(*cert, *static_cast<std::string*>(host))
               ? MBEDTLS_X509_BADCERT_NOT_TRUSTED
               : 0;
  return 0;
}

}  // namespace

size_t LoadSystemRoots(mbedtls_x509_crt& roots) {
  HCERTSTORE store = CertOpenSystemStoreW(0, L"ROOT");
  if (!store) {
    return 0;
  }
  size_t loaded = 0;
  for (PCCERT_CONTEXT cert = CertEnumCertificatesInStore(store, nullptr); cert;
       cert = CertEnumCertificatesInStore(store, cert)) {
    if (cert->dwCertEncodingType == X509_ASN_ENCODING &&
        !mbedtls_x509_crt_parse_der(&roots, cert->pbCertEncoded,
                                    cert->cbCertEncoded)) {
      ++loaded;
    }
  }
  CertCloseStore(store, 0);
  return loaded;
}

bool ExpectServer(mbedtls_ssl_context& ssl, const std::string& host) {
  if (mbedtls_ssl_set_hostname(&ssl, host.c_str())) {
    return false;
  }
  mbedtls_ssl_set_verify(&ssl, Verify, const_cast<std::string*>(&host));
  return true;
}

}  // namespace xe::net::nostr
