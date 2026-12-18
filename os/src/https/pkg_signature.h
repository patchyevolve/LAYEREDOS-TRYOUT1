#ifndef OPERTUR_PKG_SIGNATURE_H
#define OPERTUR_PKG_SIGNATURE_H

#include <stddef.h>

#define PKG_RSA_SIGNATURE_BYTES 384U

/* Public key: PKCS#1 DER RSAPublicKey, exactly RSA-3072.
 * Algorithm: RSA-PSS with SHA-256, MGF1-SHA-256 and SHA-256-length salt. */
int pkg_rsa_pss_verify(const unsigned char *key, size_t key_len,
                       const unsigned char digest[32],
                       const unsigned char sig[PKG_RSA_SIGNATURE_BYTES]);

#endif
