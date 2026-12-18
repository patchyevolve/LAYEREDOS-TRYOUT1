/* Host test: cc -std=c11 -Wall -Wextra -Werror tools/test_pkg_repo_format.c
 * src/https/pkg_repo_format.c -o /tmp/test-pkg-repo-format */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../src/https/pkg_repo_format.h"

#define HASH "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"
#define STR_BYTES(s) (const uint8_t *)(s), strlen(s)

static const char config[] =
    "OPERTUR-REPO-1\nhost=repo.test\nport=443\npeer=-\nca=/ca.der\n"
    "ca-sha256=" HASH "\nkey=publisher\nkey-sha256=" HASH "\nfloor=3\n";
static const char good[] =
    "OPERTUR-INDEX-1\nrevision=3\nexpires=1100\n"
    "demo 1.0 1024 " HASH "\nzeta 2.0 512 " HASH "\n";

int main(void) {
    struct pkg_repo_config cfg;
    assert(!pkg_repo_parse_config(STR_BYTES(config), &cfg));
    assert(cfg.port == 443 && !cfg.has_peer && cfg.floor == 3 && !strcmp(cfg.key,"publisher"));
    char bad[sizeof config];
    strcpy(bad, config);
    *strchr(bad, '.') = '@';
    assert(pkg_repo_parse_config(STR_BYTES(bad), &cfg));
    assert(pkg_repo_parse_config((const uint8_t *)config, strlen(config) - 1, &cfg));

    struct pkg_repo_index entry;
    assert(!pkg_repo_parse_index(STR_BYTES(good), "demo", 1000, &entry));
    assert(entry.found && entry.revision == 3 && entry.size == 1024 && !strcmp(entry.version,"1.0"));
    assert(!pkg_repo_parse_index(STR_BYTES(good), "absent", 1000, &entry) && !entry.found);
    assert(pkg_repo_parse_index(STR_BYTES(good), "demo", 1100, &entry) == -2);
    const char *invalid[] = {
        "OPERTUR-INDEX-1\nrevision=03\nexpires=1100\ndemo 1.0 512 " HASH "\n",
        "OPERTUR-INDEX-1\nrevision=18446744073709551616\nexpires=1100\ndemo 1.0 512 " HASH "\n",
        "OPERTUR-INDEX-1\nrevision=3\nexpires=1100\ndemo ../x 512 " HASH "\n",
        "OPERTUR-INDEX-1\nrevision=3\nexpires=1100\ndemo 1.0 131584 " HASH "\n",
        "OPERTUR-INDEX-1\nrevision=3\nexpires=1100\ndemo 1.0 512 " HASH "\ndemo 1.1 512 " HASH "\n",
        "OPERTUR-INDEX-1\nrevision=3\nexpires=1100\nzeta 1.0 512 " HASH "\ndemo 1.1 512 " HASH "\n",
        "OPERTUR-INDEX-1\nrevision=3\nexpires=1100\ndemo 1.0 512 " HASH,
    };
    for (size_t i = 0; i < sizeof invalid / sizeof *invalid; ++i)
        assert(pkg_repo_parse_index(STR_BYTES(invalid[i]), "demo", 1000, &entry));
    assert(pkg_repo_parse_index(STR_BYTES(good), "../demo", 1000, &entry));

    uint8_t pin[32] = {1}, newest[32] = {2}, other[32] = {3};
    char state[PKG_REPO_STATE_RECORD * 2 + 1];
    int advance = 0;
    assert(!pkg_repo_make_state(state, pin, other, 3));
    assert(!pkg_repo_make_state(state + PKG_REPO_STATE_RECORD, pin, newest, 4));
    size_t n = strlen(state);
    assert(n == 2 * PKG_REPO_STATE_RECORD);
    assert(!pkg_repo_check_state((uint8_t *)state, n, pin, newest, 4, &advance) && !advance);
    assert(pkg_repo_check_state((uint8_t *)state, n, pin, other, 3, &advance) == -2);
    assert(pkg_repo_check_state((uint8_t *)state, n, pin, other, 4, &advance) == -2);
    assert(!pkg_repo_check_state((uint8_t *)state, n, pin, other, 5, &advance) && advance);
    assert(pkg_repo_check_state((uint8_t *)state, n, other, newest, 5, &advance) == -1);
    assert(pkg_repo_check_state((uint8_t *)state, n - 1, pin, newest, 5, &advance) == -1);
    puts("PASS repository config, canonical index, expiry, and persistent rollback record");
    return 0;
}
