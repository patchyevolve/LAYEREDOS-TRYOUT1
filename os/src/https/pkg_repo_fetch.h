#ifndef OPERTUR_PKG_REPO_FETCH_H
#define OPERTUR_PKG_REPO_FETCH_H

#include "pkg_repo_format.h"
#define PKG_REPO_CA_MAX (256U * 1024U)

/* All URLs are same-origin HTTPS; path is a bounded, caller-built absolute
 * request target. The configured optional address never replaces SNI. */
int pkg_repo_fetch(const struct pkg_repo_config *cfg,
                   const uint8_t *ca, size_t ca_len, const char *path,
                   uint8_t *body, size_t cap, size_t *used);
#endif
