#include <assert.h>

#define main native_pkg_entry
#include "../src/boot/pkg-c.c"
#undef main

static unsigned char data[8192];
static unsigned pos;
static void fixture_entry(const char* name, const char* text, int type) {
    unsigned char* h = data + pos;
    size_t n = strlen(text), num = n;
    strcpy((char*)h, name);
    memcpy(h + 257, "ustar\0" "00", 8);
    h[156] = (unsigned char)type;
    for (int i = 134; i >= 124; --i) { h[i] = (unsigned char)('0' + (num & 7)); num >>= 3; }
    memset(h + 148, ' ', 8);
    for (unsigned i = 0; i < TAR_BLOCK; i++) num += h[i];
    h[155] = 0;
    for (int i = 154; i >= 148; --i) { h[i] = (unsigned char)('0' + (num & 7)); num >>= 3; }
    memcpy(h + 512, text, n);
    pos += 512 + ((n + 511) & ~511U);
}

static void reset(void) { memset(data, 0, sizeof data); pos = 0; }
static int archive_result(struct package* pkg) { return parse(data, pos + 1024, pkg); }

int main(void) {
    static const char plan[] = "[package]\nname=test\nversion=1\nformat=system\n"
                               "[files]\nprogram=/usr/bin/prog\nhelp=/usr/share/doc/prog.txt\n";
    struct package pkg;
    reset(); fixture_entry("metadata.ini", plan, '0');
    fixture_entry("data/help", "document", '0'); fixture_entry("data/program", "payload", '0');
    assert(!archive_result(&pkg) && pkg.path_plan && pkg.count == 2);
    reset(); fixture_entry("metadata.ini", plan, '0'); fixture_entry("data/help", "document", '0');
    assert(archive_result(&pkg) == -1);
    fixture_entry("data/service", "unknown", '0'); assert(archive_result(&pkg) == -1);
    reset(); fixture_entry("metadata.ini", plan, '0'); fixture_entry("data/help", "document", '0');
    fixture_entry("data/program", "symlink", '2'); assert(archive_result(&pkg) == -1);
    reset(); fixture_entry("metadata.ini", plan, '0'); fixture_entry("data/help", "document", '0');
    fixture_entry("data/program", "payload", '0'); fixture_entry("data/program", "duplicate", '0');
    assert(archive_result(&pkg) == -1);
    reset(); fixture_entry("metadata.ini", "[package]\nname=test\nversion=1\nformat=system\n"
                           "[files]\nprogram=/usr/bin/prog\n", '0');
    fixture_entry("data/program", "payload", '0');
    assert(!archive_result(&pkg) && pkg.count == 1);
    reset(); fixture_entry("metadata.ini", "[package]\nname=test\nversion=1\nformat=bundle\n", '0');
    fixture_entry("data/member", "payload", '0'); assert(archive_result(&pkg) == -1);
    fixture_entry("data/second", "payload", '0'); assert(!archive_result(&pkg) && !pkg.path_plan);
    reset(); fixture_entry("metadata.ini", "[package]\nname=test\nversion=1\n", '0');
    fixture_entry("data/payload", "payload", '0'); assert(!archive_result(&pkg) && !pkg.path_plan);
    puts("PASS: exact regular-file coverage for system path archives and legacy archive compatibility");
    return 0;
}
