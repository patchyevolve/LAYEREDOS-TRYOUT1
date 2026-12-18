#ifndef OPERTUR_PKG_SYSTEM_STORE_H
#define OPERTUR_PKG_SYSTEM_STORE_H

#include "pkg_selection.h"

#define PKG_SYS_ROOT "/var/pkg/db"
#define PKG_SYS_SWITCH PKG_SYS_ROOT "/switch.log" /* predecessor append log */
#define PKG_SYS_SLOT_A PKG_SYS_ROOT "/view-a"
#define PKG_SYS_SLOT_B PKG_SYS_ROOT "/view-b"
#define PKG_SYS_SEQ_FOOTER (PKG_SEL_BLOCK - 8)
#define PKG_SYS_VIEW "/pkg-view"
#define PKG_SYS_ACTIVE PKG_SYS_VIEW "/active"
#define PKG_SYS_COMPLETE "OPERtur system path generation 1\n"
#define PKG_SYS_PATH 256
#define PKG_WRITER_ACQUIRE 1U
#define PKG_WRITER_RELEASE 2U
#define PKG_WRITER_BOOT_SEQ 3U
#define PKG_WRITER_CAN_PRUNE 4U
#define PKG_WRITER_CAN_REUSE 5U

static inline const char* pkg_sys_slot(unsigned seq) {
    return (seq & 1U) ? PKG_SYS_SLOT_B : PKG_SYS_SLOT_A;
}

static inline void pkg_sys_encode(char* record, struct pkg_selection new_view) {
    pkg_sel_encode(record, new_view);
    pkg_sel_hex(new_view.seq, record + PKG_SYS_SEQ_FOOTER);
}

/* Header and final sector must describe the same sequence. A record which
 * overwrites an older complete bank cannot look committed mid-write. */
static inline int pkg_sys_decode(char* record, unsigned parity, struct pkg_selection* out) {
    unsigned seq;
    if (pkg_sel_unhex(record + PKG_SYS_SEQ_FOOTER, &seq) || !seq || (seq & 1U) != parity)
        return -1;
    for (unsigned i = PKG_SYS_SEQ_FOOTER; i < PKG_SEL_BLOCK; i++) record[i] = 0;
    int result = pkg_sel_decode(record, seq, out);
    pkg_sel_hex(seq, record + PKG_SYS_SEQ_FOOTER);
    if (result || out->active == PKG_SEL_LEGACY || out->previous == PKG_SEL_LEGACY)
        return -1;
    return 0;
}

static inline void pkg_sys_generation(unsigned gen, char out[sizeof PKG_SYS_ROOT + 10]) {
    static const char prefix[] = PKG_SYS_ROOT "/";
    for (unsigned i = 0; i < sizeof prefix - 1; i++) out[i] = prefix[i];
    pkg_sel_dir(gen, out + sizeof prefix - 1);
}
#endif
