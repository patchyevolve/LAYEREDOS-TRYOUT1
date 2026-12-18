#ifndef VMM_H
#define VMM_H

#include "types.h"

#define PAGE_PRESENT    (1ULL << 0)
#define PAGE_WRITE      (1ULL << 1)
#define PAGE_USER       (1ULL << 2)
#define PAGE_HUGE       (1ULL << 7)
#define PAGE_FILE_OWNED (1ULL << 10) /* release through the backing object */
#define PAGE_PROT_NONE (1ULL << 9)  /* resident user allocation, temporarily inaccessible */
#define PAGE_PHYS_MASK 0x000ffffffffff000ULL
#define PAGE_NX         (1ULL << 63)

typedef uint64_t page_entry_t;

/* Page-table index helpers (x86-64 4-level paging) */
#define PML4_INDEX(v)  (((v) >> 39) & 0x1FF)
#define PDPT_INDEX(v)  (((v) >> 30) & 0x1FF)
#define PD_INDEX(v)    (((v) >> 21) & 0x1FF)
#define PT_INDEX(v)    (((v) >> 12) & 0x1FF)

err_t  vmm_init(void);
uint64_t vmm_alloc_page_table(void);
err_t vmm_map_page(uint64_t pml4_phys, uint64_t virt, uint64_t phys,
                   uint64_t flags);
err_t vmm_unmap_page(uint64_t pml4_phys, uint64_t virt);
void  vmm_flush_tlb_page(uint64_t virt);
err_t vmm_duplicate_user_pages(uint64_t dst_pml4, uint64_t src_pml4);
void vmm_free_user_pages(uint64_t pml4_phys);
uint64_t vmm_get_kernel_pml4(void);
page_entry_t* vmm_walk_pagetable(uint64_t pml4_phys, uint64_t virt);
page_entry_t* vmm_peek_pte(uint64_t pml4_phys, uint64_t virt);
/* Read-only user page-table diagnostics. Caller pins the address space and
 * holds its page-table lock. Non-present, non-swapped holes are not emitted. */
#define VMM_VIEW_RESIDENT 1U
#define VMM_VIEW_WRITE    2U
#define VMM_VIEW_EXEC     4U
#define VMM_VIEW_READ     8U
typedef int (*vmm_user_range_fn)(uint64_t start,uint64_t end,unsigned mode,void* arg);
int vmm_user_ranges(uint64_t pml4_phys,vmm_user_range_fn visit,void* arg);
int vmm_user_page_phys(uint64_t pml4_phys,uint64_t address,uint64_t* out);

void vmm_protect_kernel_text(void);
void vmm_split_identity_map(void);

#endif
