#ifndef VMA_H
#define VMA_H

#include "types.h"
#include "vfs.h"

typedef struct process_t process_t;

#define VMA_NO_MAYWRITE (1U << 20)

typedef struct vma {
    uint64_t start;
    uint64_t end;
    int      prot;
    int      flags;
    vfs_node_t* node;
    uint64_t file_offset;
    struct vma* next;
} vma_t;

/* Zero address chooses a gap; nonzero address must be available exactly. */
vma_t* vma_reserve(process_t* proc,uint64_t address,size_t length,int prot,
                   int flags,vfs_node_t* node,uint64_t file_offset);
vma_t* vma_add(process_t* proc, uint64_t start, uint64_t end,
               int prot, int flags, vfs_node_t* node, uint64_t file_offset);
err_t  vma_remove(process_t* proc, uint64_t addr, size_t len);
err_t  vma_detach_shared(process_t* proc,uint64_t addr,size_t len,vfs_node_t* node);
err_t  vma_protect(process_t* proc,uint64_t start,uint64_t end,int prot);
vma_t* vma_find(process_t* proc, uint64_t addr);
int    vma_handle_fault(process_t* proc, uint64_t fault_addr, uint64_t error_code);
err_t  vma_duplicate(process_t* dst);
void   vma_cleanup(process_t* proc);
void   vma_free_list(vma_t* head);
/* Atomically replace VMAs in [addr, addr+len) with a new VMA.
 * Removes overlapping VMAs and adds the new one under a single vma_lock
 * acquisition to prevent MAP_FIXED window races. */
vma_t* vma_replace(process_t* proc, uint64_t addr, size_t len,
                   int prot, int flags, vfs_node_t* node, uint64_t file_offset);

#endif
