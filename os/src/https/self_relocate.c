/* Static PIE pre-init for the linked OPERtur TLS command only.
 * All pointers are resolved with ASLR still in effect; no dynamic loader
 * or symbol lookup. Supports only the linker-emitted RELATIVE table. */
#include <stddef.h>
#include <stdint.h>
typedef struct { uint32_t type, flags; uint64_t off, va, pa, filesz, memsz, align; } Phdr;
typedef struct { int64_t tag; uint64_t val; } Dyn;
typedef struct { uint64_t target, info; int64_t addend; } Rela;
typedef struct {
    uint8_t ident[16]; uint16_t type, machine; uint32_t version;
    uint64_t entry, phoff, shoff; uint32_t flags;
    uint16_t ehsize, phsize, phnum, shsize, shnum, shstr;
} Ehdr;
static int contains(const Phdr *p, uint64_t addr, uint64_t n, int file) {
    if (p->type != 1 || addr < p->va) return 0;
    uint64_t size = file ? p->filesz : p->memsz;
    uint64_t off = addr - p->va;
    return off <= size && n <= size - off;
}
int tls_self_relocate(uintptr_t base) {
    const Ehdr *e = (const Ehdr*)base;
    if (e->ident[0] != 0x7f || e->ident[1] != 'E' || e->ident[2] != 'L' ||
        e->ident[3] != 'F' || e->ident[4] != 2 || e->ident[5] != 1 ||
        e->type != 3 || e->machine != 62 || e->phsize != sizeof(Phdr) || !e->phnum ||
        e->phnum > 32 || e->phoff > 4096 - e->phnum * sizeof(Phdr)) return -1;
    const Phdr *ph = (const Phdr *)(base + e->phoff), *dyn = NULL;
    for (unsigned i = 0; i < e->phnum; ++i)
        if (ph[i].type == 2) { if (dyn) return -1; dyn = &ph[i]; }
    if (!dyn) return 0;
    if (!dyn->filesz || dyn->filesz > 4096 || dyn->filesz % sizeof(Dyn)) return -1;
    int mapped = 0;
    for (unsigned i = 0; i < e->phnum; ++i) mapped |= contains(&ph[i], dyn->va, dyn->filesz, 1);
    if (!mapped) return -1;
    const Dyn *d = (const Dyn*)(base + dyn->va);
    uint64_t reloc = 0, size = 0, entsize = 0;
    int terminated = 0;
    for (unsigned i = 0; i < dyn->filesz / sizeof(Dyn); ++i) {
        if (!d[i].tag) { terminated = 1; break; }
        if (d[i].tag == 1 || d[i].tag == 17 || d[i].tag == 23 || d[i].tag == 36) return -1;
        if (d[i].tag == 7) reloc = d[i].val;
        if (d[i].tag == 8) size = d[i].val;
        if (d[i].tag == 9) entsize = d[i].val;
    }
    if (!terminated) return -1;
    if (!size) return 0;
    if (!reloc || entsize != sizeof(Rela) || size % entsize || size / entsize > 4096) return -1;
    mapped = 0;
    for (unsigned i = 0; i < e->phnum; ++i) mapped |= contains(&ph[i], reloc, size, 1);
    if (!mapped) return -1;
    const Rela *r = (const Rela*)(base + reloc);
    for (unsigned i = 0; i < size / entsize; ++i) {
        if (r[i].info != 8 || r[i].addend < 0 || r[i].target % sizeof(uint64_t)) return -1;
        int slot = 0, referent = 0;
        for (unsigned j = 0; j < e->phnum; ++j) {
            if ((ph[j].flags & 2U) && !(ph[j].flags & 1U))
                slot |= contains(&ph[j], r[i].target, sizeof(uint64_t), 0);
            referent |= contains(&ph[j], (uint64_t)r[i].addend, 0, 0);
        }
        if (!slot || !referent) return -1;
        *(uint64_t*)(base + r[i].target) = base + (uint64_t)r[i].addend;
    }
    return 0;
}
