#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "pkg_paths.h"

static int parse(const char* text, struct pkg_path_entry* paths) {
    return pkg_path_metadata((const unsigned char*)text,
                              (const unsigned char*)text + strlen(text), paths);
}

int main(void) {
    struct pkg_path_entry entries[PKG_PATH_FILES];
    assert(parse("[files]\nhello=/usr/bin/hello\nmanual=/usr/share/doc/demo/manual.txt\n", entries) == 2);
    assert(!strcmp(entries[0].source, "hello"));
    assert(!strcmp(entries[1].dest, "/usr/share/doc/demo/manual.txt"));
    const char* invalid[] = {
        "", "[files]\n", "[files]\na=/usr/bin/x", "[files]\na=/usr/bin/\n",
        "[files]\na=/usr/bin/x\nb=/usr/bin/x\n",
        "[files]\na=/usr/bin/x\nb=/usr/bin/x/z\n",
        "[files]\na=/usr/bin/x/z\nb=/usr/bin/x\n",
        "[files]\na=/usr/bin/x\na=/usr/bin/y\n",
        "[files]\na=/etc/init.conf\n", "[files]\na=usr/bin/x\n",
        "[files]\na=/usr/bin/.pending\n", "[files]\na=/usr/bin/./x\n",
        "[files]\na=/usr/other/x\n", "[files]\na=/usr/bin/x/../y\n",
        "[files]\na=/usr//x\n", "[files]\na=/usr/bin//x\n",
        "[files]\na=/usr/bin/a/b/c/d/e/f\n", "[files]\na=/usr/bin/X\n",
        "[files]\na=/usr/bin/x=bad\n", "[files]\na=/usr/bin/x\r\n",
        "[files]\na=/usr/bin/x\n[scripts]\n", "[files]\na.t.=/usr/bin/x\n",
        "[files]\na=/usr/bin/1\nb=/usr/bin/2\nc=/usr/bin/3\nd=/usr/bin/4\ne=/usr/bin/5\nf=/usr/bin/6\ng=/usr/bin/7\nh=/usr/bin/8\ni=/usr/bin/9\n"
    };
    for (unsigned i = 0; i < sizeof invalid / sizeof invalid[0]; i++)
        assert(parse(invalid[i], entries) == -1);
    assert(!pkg_path_conflict("/usr/bin/x", "/usr/bin/xyz"));
    assert(pkg_path_conflict("/usr/bin/x", "/usr/bin/x/z"));
    assert(pkg_path_conflict("/usr/bin/x/z", "/usr/bin/x"));
    assert(pkg_path_conflict("/usr/bin/x", "/usr/bin/x"));
    assert(pkg_path_version("0") && pkg_path_version("12.100.0.9999"));
    assert(!pkg_path_version("") && !pkg_path_version("1.00") && !pkg_path_version("1.2.3.4.5"));
    assert(!pkg_path_version("1.") && !pkg_path_version("1234567") && !pkg_path_version("1.0-rc"));
    puts("PASS: package system-path grammar, ownership conflicts and malformed metadata");
    return 0;
}
