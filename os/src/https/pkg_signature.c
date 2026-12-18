#include "pkg_signature.h"
#include <psa/crypto.h>

int pkg_rsa_pss_verify(const unsigned char *key, size_t key_len,
                       const unsigned char digest[32],
                       const unsigned char sig[PKG_RSA_SIGNATURE_BYTES]) {
    if (psa_crypto_init() != PSA_SUCCESS) return -1;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    const psa_algorithm_t alg = PSA_ALG_RSA_PSS(PSA_ALG_SHA_256);
    psa_set_key_type(&attr, PSA_KEY_TYPE_RSA_PUBLIC_KEY);
    psa_set_key_bits(&attr, PKG_RSA_SIGNATURE_BYTES * 8U);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
    psa_set_key_algorithm(&attr, alg);
    mbedtls_svc_key_id_t id;
    psa_status_t rc = psa_import_key(&attr, key, key_len, &id);
    psa_reset_key_attributes(&attr);
    if (rc != PSA_SUCCESS) return -1;
    rc = psa_verify_hash(id, alg, digest, 32, sig, PKG_RSA_SIGNATURE_BYTES);
    psa_status_t erased = psa_destroy_key(id);
    return rc == PSA_SUCCESS && erased == PSA_SUCCESS ? 0 : -1;
}
