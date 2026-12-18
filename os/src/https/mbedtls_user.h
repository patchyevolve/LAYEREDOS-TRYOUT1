/* Guest policy: direct socket BIO only, no server, tickets, DTLS or file APIs. */
#undef MBEDTLS_NET_C
#undef MBEDTLS_TIMING_C
#undef MBEDTLS_DEBUG_C
#undef MBEDTLS_SSL_SRV_C
#undef MBEDTLS_SSL_CACHE_C
#undef MBEDTLS_SSL_TICKET_C
#undef MBEDTLS_SSL_SESSION_TICKETS
#undef MBEDTLS_SSL_PROTO_DTLS
#undef MBEDTLS_SSL_DTLS_ANTI_REPLAY
#undef MBEDTLS_SSL_DTLS_HELLO_VERIFY
#undef MBEDTLS_SSL_DTLS_SRTP
#undef MBEDTLS_SSL_RENEGOTIATION
#undef MBEDTLS_SSL_EARLY_DATA
/* Keep default certificate parsing and required date checking enabled. */

/* OPERtur has no inet_pton; use upstream parser without relaxing name checks. */
#define MBEDTLS_TEST_SW_INET_PTON
