#include "kernel.h"
#include "elf.h"
#include "process.h"
#include "pmm.h"
#include "vmm.h"
#include "hal.h"

static inline uint64_t min_u64(uint64_t a, uint64_t b) { return a < b ? a : b; }
static inline uint64_t max_u64(uint64_t a, uint64_t b) { return a > b ? a : b; }

/* Simple ASLR: generate a page-aligned random offset */
static uint64_t aslr_offset(uint64_t max_pages) {
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t rdtsc_val = ((uint64_t)hi << 32) | lo;
    uint64_t ticks = hal_timer_get_ticks();
    uint64_t stack_addr = (uint64_t)&lo;
    uint64_t seed = rdtsc_val ^ (ticks * 6364136223846793005ULL + 1442695040888963407ULL);
    seed ^= stack_addr << 12;
    uint64_t pages;
    if (max_pages & (max_pages - 1))
        pages = seed % max_pages;
    else
        pages = seed & (max_pages - 1);
    return pages * PAGE_SIZE;
}

static err_t elf_map_segment(process_t* proc, const elf64_phdr_t* ph,
                             uint64_t cr3, const void* elf_base,
                             uint64_t base_offset) {
    uint64_t vaddr  = ph->vaddr + base_offset;
    uint64_t filesz = ph->filesz;
    uint64_t memsz  = ph->memsz;
    uint64_t offset = ph->offset;
    uint64_t pgfl   = PAGE_USER;

    if (ph->flags & PF_W) pgfl |= PAGE_WRITE;
    if (!(ph->flags&PF_X)) pgfl|=PAGE_NX;

    if (memsz > ~vaddr) return ERR_INVAL;
    uint64_t seg_start = vaddr;
    uint64_t seg_end   = vaddr + memsz;
    uint64_t file_start = offset;

    uint64_t first_page = seg_start & PAGE_MASK;
    uint64_t last_page  = ((seg_end + PAGE_SIZE - 1) & PAGE_MASK);

    uint64_t alloc_start = last_page;
    uint64_t alloc_end = first_page;
    for (uint64_t page = first_page; page < last_page; page += PAGE_SIZE) {
        page_entry_t* existing_pte = vmm_walk_pagetable(cr3, page);
        if (existing_pte && (*existing_pte & PAGE_PRESENT)) {
            /* Page already mapped by a previous segment (e.g. .rodata shares
             * a page with .bss).  Reuse it — don't allocate a new page. */
            if (pgfl & PAGE_WRITE) *existing_pte |= PAGE_WRITE;
            if (!(pgfl&PAGE_NX)) *existing_pte &= ~PAGE_NX;
            /* Zero-fill the BSS portion (seg_start+filesz .. seg_end) */
            uint64_t z_start = max_u64(page, seg_start + filesz);
            uint64_t z_end   = min_u64(page + PAGE_SIZE, seg_end);
            if (z_start < z_end) {
                uint64_t page_off = z_start - page;
                uint64_t phys= *existing_pte & 0x000ffffffffff000ULL;
                kmemset((void*)(PHYS_TO_VIRT(phys) + page_off), 0, z_end - z_start);
            }
            vmm_flush_tlb_page(page);
            continue;
        }

        uint64_t phys = pmm_alloc_page();
        if (!phys) {
            /* Free pages already allocated in this segment */
            for (uint64_t p = alloc_start; p < alloc_end; p += PAGE_SIZE) {
                page_entry_t* pte = vmm_walk_pagetable(cr3, p);
                if (pte && (*pte & PAGE_PRESENT)) {
                    pmm_free_page(*pte & 0x000ffffffffff000ULL);
                    *pte = 0;
                }
            }
            return ERR_NOMEM;
        }

        if (alloc_start == last_page)
            alloc_start = page;
        alloc_end = page + PAGE_SIZE;

        kmemset((void*)PHYS_TO_VIRT(phys), 0, PAGE_SIZE);

        uint64_t overlap_start = max_u64(page, seg_start);
        uint64_t overlap_end   = min_u64(page + PAGE_SIZE, seg_start + filesz);

        if (overlap_start < overlap_end) {
            uint64_t page_off = overlap_start - page;
            uint64_t file_off = overlap_start - seg_start + file_start;
            uint64_t len      = overlap_end - overlap_start;

            kmemcpy((void*)(PHYS_TO_VIRT(phys) + page_off),
                    (const void*)((uint64_t)elf_base + file_off), len);
        }

        err_t e = vmm_map_page(cr3, page, phys, pgfl);
        if (e) {
            pmm_free_page(phys);
            /* Free pages already allocated in this segment */
            for (uint64_t p = alloc_start; p < alloc_end; p += PAGE_SIZE) {
                page_entry_t* pte2 = vmm_walk_pagetable(cr3, p);
                if (pte2 && (*pte2 & PAGE_PRESENT)) {
                    pmm_free_page(*pte2 & 0x000ffffffffff000ULL);
                    *pte2 = 0;
                }
            }
            return e;
        }
    }
    return ERR_OK;
}

err_t elf_load(process_t* proc, const void* elf_data, size_t elf_len) {
    if (!elf_data || elf_len < sizeof(elf64_hdr_t))
        return ERR_INVAL;

    const elf64_hdr_t* hdr = (const elf64_hdr_t*)elf_data;

    if (hdr->magic != ELF_MAGIC || hdr->cls != ELF_64)
        return ERR_INVAL;

    /* Accept both EXEC (non-PIE) and DYN (PIE) */
    if (hdr->type != ELF_EXEC && hdr->type != ELF_DYN)
        return ERR_INVAL;

    if (hdr->phentsize != sizeof(elf64_phdr_t)) return ERR_INVAL;
    if (hdr->phoff > elf_len ||
        (uint64_t)hdr->phnum * hdr->phentsize > elf_len - hdr->phoff)
        return ERR_INVAL;

    const elf64_phdr_t* ph = (const elf64_phdr_t*)((const uint8_t*)elf_data + hdr->phoff);
    uint64_t image_end = 0;
    const uint64_t user_end = 0x0000800000000000ULL;
    for (uint16_t i = 0; i < hdr->phnum; ++i) {
        if (ph[i].type != PT_LOAD) continue;
        if (ph[i].vaddr >= user_end || ph[i].memsz > user_end - ph[i].vaddr ||
            ph[i].filesz > ph[i].memsz || ph[i].offset > elf_len ||
            ph[i].filesz > elf_len - ph[i].offset)
            return ERR_INVAL;
        if (ph[i].memsz) image_end = max_u64(image_end, ph[i].vaddr + ph[i].memsz);
    }
    if (!image_end) return ERR_INVAL;

    uint64_t base_offset = 0;
    if (hdr->type == ELF_DYN) {
        uint64_t slots = elf_pie_slot_count(image_end);
        if (!slots) return ERR_INVAL;
        base_offset = ELF_PIE_BASE + aslr_offset(slots);
    }
    for (uint16_t i = 0; i < hdr->phnum; ++i) {
        if (ph[i].type != PT_LOAD || !ph[i].memsz) continue;
        err_t e = elf_map_segment(proc, &ph[i], proc->cr3, elf_data, base_offset);
        if (e) return e;
    }

    uint64_t first=~0ULL,last=0;
    ph=(const elf64_phdr_t*)((const uint8_t*)elf_data+hdr->phoff);
    for (uint16_t i=0;i<hdr->phnum;i++)
        if (ph[i].type==PT_LOAD && ph[i].memsz) {
            uint64_t start=ph[i].vaddr+base_offset,end=start+ph[i].memsz;
            first=min_u64(first,start&PAGE_MASK);
            last=max_u64(last,(end+PAGE_SIZE-1)&PAGE_MASK);
        }
    if (first<last) {
        proc->user_code_start=first;
        proc->user_code_size=last-first;
    }
    proc->entry_point = hdr->entry + base_offset;
    return ERR_OK;
}

err_t elf_load_fixed(process_t* proc, const void* elf_data, size_t elf_len, uint64_t base) {
    if (!elf_data || elf_len < sizeof(elf64_hdr_t))
        return ERR_INVAL;

    const elf64_hdr_t* hdr = (const elf64_hdr_t*)elf_data;

    if (hdr->magic != ELF_MAGIC || hdr->cls != ELF_64)
        return ERR_INVAL;

    if (hdr->type != ELF_EXEC && hdr->type != ELF_DYN)
        return ERR_INVAL;

    if (hdr->phentsize != sizeof(elf64_phdr_t)) return ERR_INVAL;
    if ((uint64_t)hdr->phnum > ~0ULL / (uint64_t)hdr->phentsize) return ERR_INVAL;
    if (hdr->phoff + (uint64_t)hdr->phnum * hdr->phentsize > elf_len)
        return ERR_INVAL;

    const elf64_phdr_t* ph = (const elf64_phdr_t*)((uint64_t)elf_data + hdr->phoff);
    for (uint16_t i = 0; i < hdr->phnum; i++) {
        if (ph->type == PT_LOAD) {
            if (ph->vaddr + ph->memsz > 0x00007FFFFFFFFFFFULL)
                return ERR_INVAL;
            if (ph->offset + ph->filesz > elf_len)
                return ERR_INVAL;
            err_t e = elf_map_segment(proc, ph, proc->cr3, elf_data, base);
            if (e) return e;
        }
        ph = (const elf64_phdr_t*)((uint8_t*)ph + hdr->phentsize);
    }

    uint64_t first=~0ULL,last=0;
    ph=(const elf64_phdr_t*)((const uint8_t*)elf_data+hdr->phoff);
    for (uint16_t i=0;i<hdr->phnum;i++)
        if (ph[i].type==PT_LOAD && ph[i].memsz) {
            uint64_t start=ph[i].vaddr+base,end=start+ph[i].memsz;
            first=min_u64(first,start&PAGE_MASK);
            last=max_u64(last,(end+PAGE_SIZE-1)&PAGE_MASK);
        }
    if (first<last) {
        proc->interpreter_start=first;
        proc->interpreter_size=last-first;
    }
    proc->entry_point = hdr->entry + base;
    return ERR_OK;
}

uint64_t elf_phdr_vaddr(const void* elf_data, uint64_t base) {
    const elf64_hdr_t* hdr = (const elf64_hdr_t*)elf_data;
    if (hdr->magic != ELF_MAGIC) return 0;

    const elf64_phdr_t* ph = (const elf64_phdr_t*)((uint64_t)elf_data + hdr->phoff);
    for (uint16_t i = 0; i < hdr->phnum; i++) {
        if (ph->type == PT_LOAD) {
            uint64_t seg_start = ph->vaddr + base;
            if (hdr->phoff >= ph->offset && hdr->phoff < ph->offset + ph->filesz) {
                return seg_start + (hdr->phoff - ph->offset);
            }
        }
        ph = (const elf64_phdr_t*)((uint8_t*)ph + hdr->phentsize);
    }
    /* Fallback: assume headers at base + phoff */
    return base + hdr->phoff;
}
