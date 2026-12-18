/* No host OS defaults. These unresolved platform functions are intentional
 * until the guest provides a vetted source. Do not relax HAVE_TIME_DATE. */
#undef MBEDTLS_FS_IO
#undef MBEDTLS_PSA_CRYPTO_STORAGE_C
#undef MBEDTLS_PSA_ITS_FILE_C
#undef MBEDTLS_PSA_BUILTIN_GET_ENTROPY
#define MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG
#define MBEDTLS_PLATFORM_TIME_MACRO opertur_tls_platform_time
#define MBEDTLS_PLATFORM_GMTIME_R_ALT
#include <time.h>
/* The hosted self-test's toy rand() is not linked into the guest. */
#undef MBEDTLS_SELF_TEST
#define MBEDTLS_PLATFORM_MS_TIME_ALT
