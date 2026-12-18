#include "vma.h"
#include "process.h"
#include "pmm.h"
#include "vmm.h"
#include "kmalloc.h"
#include "hal.h"
#include "kernel.h"

/* Forward declaration of PAGE_DIRTY (x86-64 PTE bit 6) */
#define PAGE_DIRTY      (1ULL << 6)
#define PAGE_ACCESSED   (1ULL << 5)

/* Stable address order makes a bounded merge with resident PTE extents possible. */
static void vma_insert_locked(process_t* proc,vma_t* entry) {
    vma_t** at=(vma_t**)&proc->vmas;
    while (*at && (*at)->start<entry->start) at=&(*at)->next;
    entry->next=*at;
    *at=entry;
}

/* Add a VMA to the process's linked list. */
vma_t* vma_add(process_t* proc, uint64_t start, uint64_t end,
               int prot, int flags, vfs_node_t* node, uint64_t file_offset) {
    vma_t* v = (vma_t*)kmalloc(sizeof(vma_t));
    if (!v) return NULL;
    v->start = start;
    v->end = end;
    v->prot = prot;
    v->flags = flags;
    v->file_offset = file_offset;
    v->next = NULL;

    if (node) {
        __sync_fetch_and_add(&node->refcount, 1);
    }
    v->node = node;

    cpu_flags_t _vf;
    spinlock_acquire(&proc->vma_lock, &_vf);
    vma_insert_locked(proc,v);
    spinlock_release(&proc->vma_lock, _vf);
    return v;
}

enum { USER_RESERVE_MIN=0x40000000, USER_RESERVE_LIMIT=0x7fff0000 };
typedef struct { uint64_t begin,end,next; } mapping_hole_t;
static int mapping_native_overlap(uint64_t begin,uint64_t end,unsigned flags,void* arg) {
    (void)flags;
    mapping_hole_t* hole=arg;
    if (begin>=hole->end) return 1;
    if (end>hole->begin) { hole->next=end; return 1; }
    return 0;
}

vma_t* vma_reserve(process_t* proc,uint64_t address,size_t length,int prot,
                   int flags,vfs_node_t* node,uint64_t offset) {
    if (!proc || !length || ((address|length)&(PAGE_SIZE-1)) ||
        (address && address<USER_RESERVE_MIN)) return NULL;
    vma_t* v=kmalloc(sizeof *v);
    if (!v) return NULL;
    cpu_flags_t vf,pt;
    spinlock_acquire(&proc->vma_lock,&vf);
    spinlock_acquire(&proc->pt_lock,&pt);
    uint64_t at=address?address:proc->mmap_brk;
    if (at<USER_RESERVE_MIN) at=USER_RESERVE_MIN;
    at=(at+PAGE_SIZE-1)&PAGE_MASK;
    int found=0;
    while (at<USER_RESERVE_LIMIT && length<=USER_RESERVE_LIMIT-at) {
        mapping_hole_t hole={.begin=at,.end=at+length,.next=at};
        for (const vma_t* existing=proc->vmas;existing && existing->start<hole.end;
             existing=existing->next)
            if (existing->end>hole.next) hole.next=existing->end;
        /* The page immediately beneath the native stack is a guard even
         * though it deliberately has no present leaf. */
        if (proc->stack_base && at<proc->stack_base && hole.end>proc->stack_base-PAGE_SIZE)
            if (hole.next<proc->stack_base) hole.next=proc->stack_base;
        if (hole.next==at && proc->cr3)
            (void)vmm_user_ranges(proc->cr3,mapping_native_overlap,&hole);
        if (hole.next==at) { found=1; break; }
        if (address) break;
        at=hole.next;
    }
    if (found) {
        *v=(vma_t){.start=at,.end=at+length,.prot=prot,.flags=flags,
            .node=node,.file_offset=offset};
        if (node) __sync_fetch_and_add(&node->refcount,1);
        vma_insert_locked(proc,v);
        if (!address) proc->mmap_brk=v->end;
    }
    spinlock_release(&proc->pt_lock,pt);
    spinlock_release(&proc->vma_lock,vf);
    if (!found) { kfree(v); return NULL; }
    return v;
}

/* Find VMA containing address. */
vma_t* vma_find(process_t* proc, uint64_t addr) {
    cpu_flags_t _vf;
    spinlock_acquire(&proc->vma_lock, &_vf);
    vma_t* v = (vma_t*)proc->vmas;
    while (v) {
        if (addr >= v->start && addr < v->end) {
            spinlock_release(&proc->vma_lock, _vf);
            return v;
        }
        v = v->next;
    }
    spinlock_release(&proc->vma_lock, _vf);
    return NULL;
}

/* Remove a VMA entry by unlinking and freeing the struct.
 * Does NOT unmap pages or free vfs_node — caller handles that. */
static void vma_free_entry(process_t* proc, vma_t* target) {
    vma_t** pp = (vma_t**)&proc->vmas;
    while (*pp) {
        if (*pp == target) {
            *pp = target->next;
            if (target->node)
                vfs_put_node(target->node);
            kfree(target);
            return;
        }
        pp = &(*pp)->next;
    }
}

static void vma_unmap_range(process_t* proc, uint64_t start, uint64_t end) {
    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        cpu_flags_t _ptf;
        spinlock_acquire(&proc->pt_lock, &_ptf);
        page_entry_t* pte = vmm_walk_pagetable(proc->cr3, p);
        if (!pte || !(*pte & PAGE_PRESENT)) {
            spinlock_release(&proc->pt_lock, _ptf);
            continue;
        }
        uint64_t phys = *pte & PAGE_PHYS_MASK;
        if (!(*pte & PAGE_FILE_OWNED)) pmm_free_page(phys);
        vmm_unmap_page(proc->cr3, p);
        spinlock_release(&proc->pt_lock, _ptf);
    }
}

static void vma_unmap_range_shared(process_t* proc, uint64_t start, uint64_t end,
                                   vfs_node_t* node, uint64_t base_file_off) {
    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        uint64_t phys = 0;
        int dirty = 0, shm_page = 0;
        uint64_t file_off = 0;
        {
            cpu_flags_t _ptf;
            spinlock_acquire(&proc->pt_lock, &_ptf);
            page_entry_t* pte = vmm_walk_pagetable(proc->cr3, p);
            if (!pte || !(*pte & PAGE_PRESENT)) {
                spinlock_release(&proc->pt_lock, _ptf);
                continue;
            }
            phys = *pte & PAGE_PHYS_MASK;
            dirty = (*pte & PAGE_DIRTY) ? 1 : 0;
            shm_page = (*pte & PAGE_FILE_OWNED) != 0;
            file_off = base_file_off + (p - start);
            vmm_unmap_page(proc->cr3, p);
            spinlock_release(&proc->pt_lock, _ptf);
        }

        /* For get_page-backed objects (shm), pages belong to the object —
         * skip writeback (writes happen directly to shared pages) and
         * skip freeing (object owns the page). */

        if (dirty && node && !shm_page) {
            node->fs->ops->write(node, (const void*)PHYS_TO_VIRT(phys),
                                 PAGE_SIZE, file_off);
        }

        if (!shm_page)
            pmm_free_page(phys);
    }
}

/* Detach a complete view, including fragments left by mprotect. Match
 * the unique attachment node and backing offset before changing anything. */
err_t vma_detach_shared(process_t* proc,uint64_t addr,size_t len,vfs_node_t* node) {
    if (!len || addr+len<addr) return ERR_INVAL;
    cpu_flags_t irq;
    spinlock_acquire(&proc->vma_lock,&irq);
    vma_t* first=(vma_t*)proc->vmas;
    while (first && first->start<addr) first=first->next;
    vma_t* cursor=first;
    const uint64_t end=addr+len;
    for (uint64_t page=addr;page<end;page=cursor->end,cursor=cursor->next) {
        if (!cursor || cursor->start!=page || cursor->end>end || cursor->node!=node ||
            !(cursor->flags&1) || cursor->file_offset!=page-addr) {
            spinlock_release(&proc->vma_lock,irq);
            return ERR_INVAL;
        }
    }
    while (first!=cursor) {
        vma_t* next=first->next;
        vma_unmap_range_shared(proc,first->start,first->end,node,first->file_offset);
        vma_free_entry(proc,first);
        first=next;
    }
    spinlock_release(&proc->vma_lock,irq);
    return ERR_OK;
}

/* Remove VMA entries covering [addr, addr+len).  Unmaps pages in the
 * intersection; for MAP_SHARED dirty pages are written back to the file. */
err_t vma_remove(process_t* proc, uint64_t addr, size_t len) {
    if (addr & 0xFFF) return ERR_INVAL;
    size_t page_len = (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    uint64_t end = addr + page_len;

    cpu_flags_t _vf;
    spinlock_acquire(&proc->vma_lock, &_vf);

    /* Collect all VMAs that intersect [addr, end) */
    vma_t* v = (vma_t*)proc->vmas;
    while (v) {
        vma_t* next = v->next;

        uint64_t inter_start = (addr > v->start) ? addr : v->start;
        uint64_t inter_end   = (end < v->end) ? end : v->end;

        if (inter_start < inter_end) {
            /* There is overlap */
            if (v->flags & 0x01) {
                /* MAP_SHARED: write-back dirty pages */
                uint64_t base_file_off = v->file_offset + (inter_start - v->start);
                vma_unmap_range_shared(proc, inter_start, inter_end, v->node,
                                       base_file_off);
            } else {
                vma_unmap_range(proc, inter_start, inter_end);
            }

            if (inter_start == v->start && inter_end == v->end) {
                /* VMA fully covered — remove entirely */
                vma_free_entry(proc, v);
            } else if (inter_start == v->start) {
                /* Overlap at start — truncate start upward */
                v->file_offset+=inter_end-v->start;
                v->start = inter_end;
            } else if (inter_end == v->end) {
                /* Overlap at end — truncate end downward */
                v->end = inter_start;
            } else {
                /* Overlap in middle — split: create new VMA for the tail */
                vma_t* tail = (vma_t*)kmalloc(sizeof(vma_t));
                if (tail) {
                    tail->start = inter_end;
                    tail->end = v->end;
                    tail->prot = v->prot;
                    tail->flags = v->flags;
                    tail->file_offset = v->file_offset + (inter_end - v->start);
                    tail->next = v->next;
                    if (v->node) {
                        __sync_fetch_and_add(&v->node->refcount, 1);
                    }
                    tail->node = v->node;
                    v->next = tail;
                }
                v->end = inter_start;
            }
        }

        v = next;
    }
    spinlock_release(&proc->vma_lock, _vf);
    return ERR_OK;
}

static vma_t* vma_split_at(vma_t* left,uint64_t at,vma_t* right) {
    *right=*left;
    right->start=at;
    right->file_offset+=at-left->start;
    if (right->node) __sync_fetch_and_add(&right->node->refcount,1);
    left->end=at;
    left->next=right;
    return right;
}

err_t vma_protect(process_t* proc,uint64_t start,uint64_t end,int prot) {
    /* With nonoverlapping VMA reservations, at most two entries can split. */
    vma_t* spare[2]={kmalloc(sizeof(vma_t)),kmalloc(sizeof(vma_t))};
    if (!spare[0] || !spare[1]) {
        if (spare[0]) kfree(spare[0]);
        if (spare[1]) kfree(spare[1]);
        return ERR_NOMEM;
    }
    unsigned used=0;
    err_t result=ERR_OK;
    cpu_flags_t vf,pt;
    spinlock_acquire(&proc->vma_lock,&vf);
    spinlock_acquire(&proc->pt_lock,&pt);
    uint64_t last=0;
    for (const vma_t* q=proc->vmas;q;q=q->next) {
        if (q->start<last || q->start>=q->end) { result=ERR_BUSY; goto done; }
        last=q->end;
    }
    const vma_t* region=proc->vmas;
    for (uint64_t at=start;at<end;) {
        while (region && region->end<=at) region=region->next;
        if (region && region->start<=at) {
            if ((prot&2) && (region->flags&VMA_NO_MAYWRITE)) { result=ERR_PERM; goto done; }
            at=region->end;
            continue;
        }
        page_entry_t* pte=vmm_walk_pagetable(proc->cr3,at);
        if (!pte || !(*pte&(PAGE_USER|PAGE_PROT_NONE))) { result=ERR_NOMEM; goto done; }
        at+=PAGE_SIZE;
    }
    for (vma_t* v=proc->vmas;v && v->start<end;v=v->next) {
        if (v->end<=start) continue;
        if (v->start<start) v=vma_split_at(v,start,spare[used++]);
        if (v->end>end) vma_split_at(v,end,spare[used++]);
        v->prot=prot;
    }
    for (uint64_t at=start;at<end;at+=PAGE_SIZE) {
        page_entry_t* pte=vmm_walk_pagetable(proc->cr3,at);
        if (!pte || !(*pte&(PAGE_USER|PAGE_PROT_NONE))) continue;
        page_entry_t old=*pte;
        page_entry_t new_pte=old&~(PAGE_USER|PAGE_PROT_NONE|PAGE_WRITE|PAGE_NX);
        new_pte|=prot?PAGE_USER:PAGE_PROT_NONE;
        if (prot&2) new_pte|=PAGE_WRITE;
        if (!(prot&4)) new_pte|=PAGE_NX;
        if (old!=new_pte) { *pte=new_pte; vmm_flush_tlb_page(at); }
    }
done:
    spinlock_release(&proc->pt_lock,pt);
    spinlock_release(&proc->vma_lock,vf);
    while (used<2) kfree(spare[used++]);
    return result;
}

/* Page fault handler for file-backed VMAs.
 * Called from the interrupt handler (vector 14) for user-mode faults
 * that are not swap pages.  Returns 1 if the fault was resolved,
 * 0 if the fault address does not belong to a file-backed VMA. */
int vma_handle_fault(process_t* proc, uint64_t fault_addr, uint64_t error_code) {
    uint64_t page_start = fault_addr & ~0xFFFULL;
    vfs_node_t* node = NULL;
    uint64_t file_off = 0;
    int prot = 0, flags = 0;

    cpu_flags_t _vf;
    spinlock_acquire(&proc->vma_lock, &_vf);

    /* Inline search (lock already held) */
    vma_t* v = (vma_t*)proc->vmas;
    while (v) {
        if (fault_addr >= v->start && fault_addr < v->end)
            break;
        v = v->next;
    }
    int access=(error_code&16)?4:(error_code&2)?2:1;
    if (!v || !(v->prot&access)) {
        spinlock_release(&proc->vma_lock,_vf);
        return 0;
    }

    /* Already mapped?  This can happen for COW protection faults on
     * MAP_PRIVATE writable pages (mapped read-only, write triggers fault). */
    page_entry_t* pte = vmm_walk_pagetable(proc->cr3, page_start);
    if (pte && (*pte & PAGE_PRESENT)) {
        /* Page exists but protection fault (e.g., write to read-only).
         * For MAP_PRIVATE with PROT_WRITE, re-map writable. */
        if ((v->flags & 0x01) == 0 && (v->prot & 0x2)) {
            uint64_t phys = *pte & PAGE_PHYS_MASK;
            *pte = phys | PAGE_USER | PAGE_PRESENT | PAGE_WRITE |
                   (*pte&(PAGE_FILE_OWNED|PAGE_NX));
            vmm_flush_tlb_page(page_start);
            spinlock_release(&proc->vma_lock, _vf);
            return 1;
        }
        spinlock_release(&proc->vma_lock, _vf);
        return 0;
    }

    /* Already mapped? Check under pt_lock for SMP safety. */
    {
        cpu_flags_t _ptf;
        spinlock_acquire(&proc->pt_lock, &_ptf);
        pte = vmm_walk_pagetable(proc->cr3, page_start);
        if (pte && (*pte & PAGE_PRESENT)) {
            if ((v->flags & 0x01) == 0 && (v->prot & 0x2)) {
                uint64_t phys = *pte & PAGE_PHYS_MASK;
                *pte = phys | PAGE_USER | PAGE_PRESENT | PAGE_WRITE |
                   (*pte&(PAGE_FILE_OWNED|PAGE_NX));
                vmm_flush_tlb_page(page_start);
            }
            spinlock_release(&proc->pt_lock, _ptf);
            spinlock_release(&proc->vma_lock, _vf);
            return 1;
        }
        spinlock_release(&proc->pt_lock, _ptf);
    }

    /* Extract VMA parameters under lock, bump node refcount so it stays
     * alive during the I/O phase when the lock is released. */
    prot = v->prot;
    flags = v->flags;
    if (v->node) {
        node = v->node;
        __sync_fetch_and_add(&node->refcount, 1);
        uint64_t page_off = page_start - v->start;
        file_off = v->file_offset + page_off;
    }
    spinlock_release(&proc->vma_lock, _vf);

    /* Try direct page mapping for shared memory objects */
    uint64_t phys = 0;
    int shm_page = 0;
    if (node && node->fs->ops->get_page && (flags & 0x01)) {
        phys = node->fs->ops->get_page(node, file_off);
        if (!phys) { vfs_put_node(node); return 0; }
        shm_page = 1;
    }

    /* Allocate a physical page if not a direct-mapped shm page */
    if (!phys) {
        phys = pmm_alloc_page();
        if (!phys) {
            if (node) vfs_put_node(node);
            return 0;
        }
        kmemset((void*)PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
    }

    /* If file-backed (non-shm), read the page content from the file */
    if (node && !shm_page) {
        node->fs->ops->read(node, (void*)PHYS_TO_VIRT(phys),
                            PAGE_SIZE, file_off);
    }
    /* Determine mapping flags */
    uint64_t pgflags = PAGE_USER | (shm_page ? PAGE_FILE_OWNED : 0);
    if (!(prot&4)) pgflags|=PAGE_NX;
    if (prot & 0x2) {
        if (flags & 0x01) {
            pgflags |= PAGE_WRITE;
        } else {
            pgflags |= PAGE_WRITE;
        }
    }

    /* Re-acquire locks and re-validate VMA + page before mapping */
    spinlock_acquire(&proc->vma_lock, &_vf);
    v = (vma_t*)proc->vmas;
    while (v) {
        if (fault_addr >= v->start && fault_addr < v->end)
            break;
        v = v->next;
    }
    if (!v || v->node != node || v->prot != prot || v->flags != flags ||
        (node && v->file_offset + page_start - v->start != file_off)) {
        /* VMA was removed while we were doing I/O — free the page */
        if (!shm_page) pmm_free_page(phys);
        spinlock_release(&proc->vma_lock, _vf);
        vfs_put_node(node);
        return 0;
    }

    err_t mapped;
    {
        cpu_flags_t _ptf;
        spinlock_acquire(&proc->pt_lock, &_ptf);

        /* Re-check page not already mapped (another thread may have faulted it) */
        pte = vmm_walk_pagetable(proc->cr3, page_start);
        if (pte && (*pte & PAGE_PRESENT)) {
            spinlock_release(&proc->pt_lock, _ptf);
            spinlock_release(&proc->vma_lock, _vf);
            if (!shm_page) pmm_free_page(phys);
            vfs_put_node(node);
            return 1;
        }

        mapped = vmm_map_page(proc->cr3, page_start, phys, pgflags);
        spinlock_release(&proc->pt_lock, _ptf);
    }
    spinlock_release(&proc->vma_lock, _vf);
    vfs_put_node(node);
    if (mapped != ERR_OK && !shm_page) pmm_free_page(phys);
    return mapped == ERR_OK;
}

/* Duplicate VMA list for fork.  Shallow-copies vma_t structs,
 * increments vfs_node refcount for file-backed mappings. */
err_t vma_duplicate(process_t* dst) {
    process_t* src = NULL;
    if (current_thread) src = current_thread->proc;
    if (!src) return ERR_INVAL;

    cpu_flags_t _vf;
    spinlock_acquire(&src->vma_lock, &_vf);

    /* Preserve ascending virtual address order in the child. */
    vma_t* out=NULL;
    vma_t** tail=&out;
    vma_t* v = (vma_t*)src->vmas;
    while (v) {
        vma_t* n = (vma_t*)kmalloc(sizeof(vma_t));
        if (!n) {
            spinlock_release(&src->vma_lock, _vf);
            dst->vmas = (void*)out;
            vma_cleanup(dst);
            return ERR_NOMEM;
        }
        n->start = v->start;
        n->end = v->end;
        n->prot = v->prot;
        n->flags = v->flags;
        n->file_offset = v->file_offset;
        n->node = v->node;
        if (n->node)
            __sync_fetch_and_add(&n->node->refcount, 1);
        n->next=NULL;
        *tail=n;
        tail=&n->next;
        v = v->next;
    }
    spinlock_release(&src->vma_lock, _vf);
    dst->vmas = (void*)out;
    return ERR_OK;
}

/* Atomically replace VMAs in [addr, addr+len) with a new VMA.
 * Holds vma_lock across the entire remove+add to prevent MAP_FIXED races. */
vma_t* vma_replace(process_t* proc, uint64_t addr, size_t len,
                   int prot, int flags, vfs_node_t* node, uint64_t file_offset) {
    size_t page_len = (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    uint64_t end = addr + page_len;

    cpu_flags_t _vf;
    spinlock_acquire(&proc->vma_lock, &_vf);

    /* Remove overlapping VMAs from the list */
    vma_t* removed_head = NULL;
    vma_t** pp = (vma_t**)&proc->vmas;
    while (*pp) {
        vma_t* v = *pp;
        uint64_t inter_start = (addr > v->start) ? addr : v->start;
        uint64_t inter_end   = (end < v->end) ? end : v->end;

        if (inter_start < inter_end) {
            if (inter_start == v->start && inter_end == v->end) {
                *pp = v->next;
                v->next = removed_head;
                removed_head = v;
                continue;
            } else if (inter_start == v->start) {
                v->file_offset+=inter_end-v->start;
                v->start = inter_end;
            } else if (inter_end == v->end) {
                v->end = inter_start;
            } else {
                vma_t* tail = (vma_t*)kmalloc(sizeof(vma_t));
                if (tail) {
                    tail->start = inter_end;
                    tail->end = v->end;
                    tail->prot = v->prot;
                    tail->flags = v->flags;
                    tail->file_offset = v->file_offset + (inter_end - v->start);
                    tail->next = v->next;
                    if (v->node) __sync_fetch_and_add(&v->node->refcount, 1);
                    tail->node = v->node;
                    v->next = tail;
                }
                v->end = inter_start;
            }
        }
        pp = &(*pp)->next;
    }

    /* Create the new VMA */
    vma_t* new_v = (vma_t*)kmalloc(sizeof(vma_t));
    if (!new_v) {
        /* Re-attach removed VMAs on OOM */
        vma_t* r = removed_head;
        while (r) {
            vma_t* next = r->next;
            vma_insert_locked(proc,r);
            r = next;
        }
        spinlock_release(&proc->vma_lock, _vf);
        return NULL;
    }
    new_v->start = addr;
    new_v->end = end;
    new_v->prot = prot;
    new_v->flags = flags;
    new_v->file_offset = file_offset;
    new_v->node = node;
    if (node) __sync_fetch_and_add(&node->refcount, 1);
    vma_insert_locked(proc,new_v);

    spinlock_release(&proc->vma_lock, _vf);

    /* Free the removed VMAs (page unmaps, struct kfree) — no lock held */
    vma_t* r = removed_head;
    while (r) {
        vma_t* next = r->next;
        uint64_t r_start = r->start;
        uint64_t r_end = r->end;
        if (r->flags & 0x01) {
            /* MAP_SHARED: write-back dirty pages */
            vma_unmap_range_shared(proc, r_start, r_end, r->node, r->file_offset);
        } else {
            vma_unmap_range(proc, r_start, r_end);
        }
        if (r->node)
            vfs_put_node(r->node);
        kfree(r);
        r = next;
    }

    return new_v;
}

void vma_free_list(vma_t* head) {
    while (head) {
        vma_t* next=head->next;
        if (head->node) vfs_put_node(head->node);
        kfree(head);
        head=next;
    }
}

/* Detach under the VMA lock. Final filesystem references are released
 * outside it, including after exec has switched to an unrelated image. */
void vma_cleanup(process_t* proc) {
    cpu_flags_t vf;
    spinlock_acquire(&proc->vma_lock,&vf);
    vma_t* old=proc->vmas;
    proc->vmas=NULL;
    spinlock_release(&proc->vma_lock,vf);
    vma_free_list(old);
}
