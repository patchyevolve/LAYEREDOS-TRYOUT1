#include "process.h"
#include "kernel.h"
#include "pkgview.h"
#include "service_group.h"
#include "pmm.h"
#include "vmm.h"
#include "sched.h"
#include "sync.h"
#include "elf.h"
#include "hal.h"
#include "vfs.h"
#include "kmalloc.h"
#include "vma.h"
#include "eventbus.h"
#include "mqueue.h"
#include "epoll.h"
#include "security.h"

/* ASLR helpers */
#define ASLR_STACK_PAGES 0x100
#define ASLR_STACK_BASE  0x60000000ULL

uint64_t aslr_rand(void) {
    uint32_t lo, hi;
    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t rdtsc_val = ((uint64_t)hi << 32) | lo;
    uint64_t ticks = hal_timer_get_ticks();
    return rdtsc_val ^ (ticks * 6364136223846793005ULL + 1442695040888963407ULL);
}

static process_t process_table[MAX_PROCESSES];
static pid_t next_pid = 1;
static list_head_t process_list;
static spinlock_t process_lock;
static uint64_t kernel_cr3 = 0;

err_t process_init(void) {
    kmemset(process_table, 0, sizeof(process_table));
    list_init(&process_list);
    spinlock_init(&process_lock, "process_lock");

    /* Save kernel CR3 (identity mapping available) for PMM ops
     * that need to access physical addresses directly */
    asm volatile("mov %%cr3, %0" : "=r"(kernel_cr3));

    // Create init process (pid 1)
    process_t* init_proc = process_create("init", 0);
    if (!init_proc) {
        return ERR_NOMEM;
    }

    kprintf("[PROCESS] Process manager initialized, init pid = %d\n", init_proc->pid);
    return ERR_OK;
}

/* Keep the parent table slot live throughout the FD/label snapshot. */
static int proc_inherit(const process_t* parent, void* data) {
    process_t* child=data;
    /* Copy identity and restrictions before a child can acquire a thread.
     * A verified updater's grant is tied to that image, not its children. */
    child->uid = parent->uid;
    child->euid = parent->euid;
    child->console_domain = parent->console_domain;
    child->gid = parent->gid;
    child->egid = parent->egid;
    child->caps = parent->caps & ~CAP_OS_UPDATE;
    child->no_new_privs = parent->no_new_privs;
    kmemcpy(child->syscall_mask, parent->syscall_mask, sizeof child->syscall_mask);
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock,&irq);
    kmemcpy(child->fds,parent->fds,sizeof child->fds);
    kmemcpy(child->cwd,parent->cwd,sizeof child->cwd);
    kmemcpy(child->exe_path,parent->exe_path,sizeof child->exe_path);
    kmemcpy(child->cmdline,parent->cmdline,parent->cmdline_size);
    child->cmdline_size=parent->cmdline_size;
    for (unsigned i=0;i<MAX_FDS;i++) if (child->fds[i].used) {
        if (child->fds[i].node) __sync_fetch_and_add(&child->fds[i].node->refcount,1);
        vfs_hold_path_label(child->fds[i].path_label);
        vfs_regular_pos_hold(vfs_fd_regular_pos(&child->fds[i]));
    }
    spinlock_release(&vfs_global_lock,irq);
    return 0;
}

static process_t* create_process(const char* name, pid_t ppid, int new_service) {
    cpu_flags_t _sflags; spinlock_acquire(&process_lock, &_sflags);

    // Find free slot in process table
    int slot = -1;
    for (int i = 0; i < MAX_PROCESSES; i++) {
        if (process_table[i].pid == 0) {
            slot = i;
            break;
        }
    }
    if (slot == -1) {
        spinlock_release(&process_lock, _sflags);
        return NULL;
    }

    process_t* proc = &process_table[slot];
    kmemset(proc, 0, sizeof(process_t));
    proc->syscall_mask[0] = ~0ULL;
    proc->syscall_mask[1] = ~0ULL;
    proc->syscall_mask[2] = ~0ULL;
    proc->syscall_mask[3] = ~0ULL;
    proc->pid = next_pid++;
    proc->ppid = ppid;
    proc->pgid = proc->pid;
    if (new_service) {
        proc->service_owner = ppid;
        proc->service_group = proc->pid;
    } else if (ppid) {
        /* Serialize inheritance with force requests, before publishing the child. */
        for (int i = 0; i < MAX_PROCESSES; ++i) {
            process_t* parent = &process_table[i];
            if (parent->pid != ppid || parent->reaped || !parent->service_group) continue;
            proc->service_owner = parent->service_owner;
            proc->pgid = proc->service_group = parent->service_group;
            proc->service_force_exit = process_service_forced(parent);
            break;
        }
    }
    kstrncpy(proc->name, name, PROCESS_NAME_MAX - 1);
    list_init(&proc->threads);
    proc->pending_signals = 0;
    proc->blocked_signals = 0;
    proc->flags = 0;
    kmemset(proc->signal_actions, 0, sizeof(proc->signal_actions));
    spinlock_init(&proc->signal_lock, "signal_lock");
    spinlock_init(&proc->vma_lock, "vma_lock");
    spinlock_init(&proc->pt_lock, "pt_lock");
    wait_queue_init(&proc->exit_waiters);
    proc->fork_limit = -1;
    proc->cwd[0] = '/';
    proc->cwd[1] = 0;

    // Allocate new page table (copy kernel mappings)
    uint64_t pml4_phys = pmm_alloc_page();
    if (!pml4_phys) {
        proc->pid = 0;
        spinlock_release(&process_lock, _sflags);
        return NULL;
    }

    // Zero new PML4
    kmemset((void*)PHYS_TO_VIRT(pml4_phys), 0, PAGE_SIZE);

    // Copy kernel mappings (top half) from current CR3
    cpu_flags_t irq_flags = hal_save_irq();
    uint64_t cr3_val;
    asm volatile("mov %%cr3, %0" : "=r"(cr3_val));
    uint64_t* current_pml4 = (uint64_t*)PHYS_TO_VIRT(cr3_val);
    uint64_t* new_pml4 = (uint64_t*)PHYS_TO_VIRT(pml4_phys);
    for (int i = 256; i < 512; i++) {
        new_pml4[i] = current_pml4[i];
    }
    hal_restore_irq(irq_flags);

    /* Stamp PML4 with pid so process_exit can detect stale reuse */
    new_pml4[255] = (uint64_t)proc->pid;

    proc->cr3 = pml4_phys;
    proc->mmap_brk = 0x40000000;

    list_add_tail(&process_list, &proc->process_node);
    spinlock_release(&process_lock, _sflags);

    if (ppid > 0 && process_inspect(ppid,proc_inherit,proc) != ERR_OK) {
        process_exit(proc, 1);
        process_reap(proc);
        return NULL;
    }

    return proc;
}

process_t* process_create(const char* name, pid_t ppid) {
    return create_process(name, ppid, 0);
}

process_t* process_create_service(const char* name, pid_t owner) {
    return create_process(name, owner, 1);
}

int process_service_forced(process_t* proc) {
    return proc && __atomic_load_n(&proc->service_force_exit, __ATOMIC_ACQUIRE);
}

void process_exit_current_thread(int exit_code) {
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (proc && __sync_fetch_and_sub(&proc->thread_count, 1) == 1)
        process_exit(proc, exit_code);
    thread_exit(exit_code);
}

void* process_map_signal_trampoline(uint64_t cr3) {
    const uint8_t code[] = {
        0x48, 0x89, 0xE7,             /* mov rsp, rdi */
        0x48, 0xC7, 0xC0, 27, 0, 0, 0, /* mov SYS_SIGRETURN, rax */
        0xCD, 0x80, 0xEB, 0xFC       /* int 0x80; stay here on error */
    };
    uint64_t page = pmm_alloc_page();
    if (!page) return NULL;
    void* trampoline = (void*)PHYS_TO_VIRT(page);
    kmemset(trampoline, 0, PAGE_SIZE);
    kmemcpy(trampoline, code, sizeof code);
    if (vmm_map_page(cr3, SIGNAL_TRAMPOLINE_ADDR, page, PAGE_PRESENT | PAGE_USER) != ERR_OK) {
        pmm_free_page(page);
        return NULL;
    }
    return trampoline;
}

err_t process_exec(process_t* proc, const void* elf_data, size_t elf_len) {
    char* args[] = {proc->name};
    return process_exec_argv(proc, elf_data, elf_len, 1, args, NULL);
}

err_t process_prepare_image(process_t* proc, const void* elf_data, size_t elf_len,
                            int argc, char* const argv[], int envc, char* const envp[],
                            process_image_start_t* start) {
    if (argc < 1 || argc > 32 || !argv || envc < 0 || envc > 16 || !start)
        return ERR_INVAL;
    size_t bytes = 0;
    for (int i = 0; i < argc + envc; ++i) {
        const char* str = i < argc ? argv[i] : envp[i - argc];
        if (!str) return ERR_INVAL;
        bytes += kstrlen(str) + 1;
        if (bytes > 2048) return ERR_INVAL;
    }
    /* Step 1: Scan for PT_INTERP in the ELF */
    char interp_path[256] = {0};
    int has_interp = 0;
    {
        const elf64_hdr_t* hdr = (const elf64_hdr_t*)elf_data;
        if (elf_len >= sizeof(elf64_hdr_t) && hdr->magic == ELF_MAGIC && hdr->cls == ELF_64) {
            if (hdr->phentsize != sizeof(elf64_phdr_t) || hdr->phoff > elf_len ||
                (uint64_t)hdr->phnum * sizeof(elf64_phdr_t) > elf_len - hdr->phoff)
                return ERR_INVAL;
            const elf64_phdr_t* ph = (const elf64_phdr_t*)((uint64_t)elf_data + hdr->phoff);
            for (uint16_t i = 0; i < hdr->phnum; i++) {
                if (ph[i].type == PT_INTERP) {
                    size_t plen = ph[i].filesz;
                    if (plen < 2 || plen >= sizeof interp_path || ph[i].offset > elf_len ||
                        plen > elf_len - ph[i].offset) return ERR_INVAL;
                    kmemcpy(interp_path, (const void*)((uint64_t)elf_data + ph[i].offset), plen);
                    if (interp_path[0] != '/' || interp_path[plen-1] != '\0') return ERR_INVAL;
                    /* Trim trailing newline if present */
                    while (plen > 0 && (interp_path[plen-1] == '\n' || interp_path[plen-1] == '\r'))
                        interp_path[--plen] = '\0';
                    has_interp = 1;
                    break;
                }
            }
        }
    }

    /* Step 2: Load main program */
    err_t e = elf_load(proc, elf_data, elf_len);
    if (e) return e;

    /* Save main program info for aux vector */
    const elf64_hdr_t* mhdr = (const elf64_hdr_t*)elf_data;
    uint64_t main_entry  = proc->entry_point;
    uint64_t main_base   = main_entry - mhdr->entry;
    uint64_t main_phdr   = elf_phdr_vaddr(elf_data, main_base);
    uint16_t main_phnum  = mhdr->phnum;

    /* Step 3: Load interpreter if needed */
    uint64_t interp_entry = 0;
    uint64_t interp_base  = 0;

    if (has_interp) {
        int fd = vfs_open(interp_path, 0);
        if (fd < 0) {
            kprintf("[PROCESS] Interpreter '%s' not found\n", interp_path);
            return ERR_NOENT;
        }
        uint64_t fsz = vfs_lseek(fd, 0, VFS_SEEK_END);
        if (fsz < sizeof(elf64_hdr_t) || fsz > 1024 * 1024 ||
            vfs_lseek(fd, 0, VFS_SEEK_SET) < 0) {
            vfs_close(fd);
            return ERR_INVAL;
        }
        uint8_t* ibuf = (uint8_t*)kmalloc(fsz);
        if (!ibuf) { vfs_close(fd); return ERR_NOMEM; }
        int64_t got = vfs_read(fd, ibuf, fsz);
        vfs_close(fd);
        if (got < 0 || (uint64_t)got != fsz) { kfree(ibuf); return ERR_IO; }

        /* Load interpreter at fixed address to avoid conflict with main program */
        const elf64_hdr_t* ihdr = (const elf64_hdr_t*)ibuf;
        uint64_t interp_load_at = 0x7F000000;
        e = elf_load_fixed(proc, ibuf, fsz, interp_load_at);
        if (e) { kfree(ibuf); return e; }

        interp_entry = proc->entry_point;
        interp_base  = interp_entry - ihdr->entry;
        int interp_type = ihdr->type;
        kfree(ibuf);

        /* Verify the interpreter was loaded at the expected base */
        if (interp_base != interp_load_at && interp_type != ELF_EXEC)
            interp_base = interp_load_at; /* for EXEC the base is the linked address itself */
    }

    /* Step 4: Set heap base (brk) to just after the ELF's last mapped page */
    {
        uint64_t max_addr = 0x40000000; /* safe fallback */
        const elf64_hdr_t* eh = (const elf64_hdr_t*)elf_data;
        if (elf_len >= sizeof(elf64_hdr_t) && eh->magic == ELF_MAGIC) {
            uint64_t base_offset = 0;
            if (eh->type == ELF_DYN)
                base_offset = 0x40000000; /* conservative: DYN loads at 0x40000000..0x60000000 */
            const elf64_phdr_t* ph = (const elf64_phdr_t*)((uint64_t)elf_data + eh->phoff);
            for (uint16_t i = 0; i < eh->phnum; i++) {
                if (ph[i].type == PT_LOAD) {
                    uint64_t end = ph[i].vaddr + base_offset + ph[i].memsz;
                    if (end > max_addr) max_addr = end;
                }
            }
        }
        /* Page-align, leave a 64KB gap, add ASLR random offset (0-8MB) */
        proc->mmap_brk = (max_addr + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ULL);
        if (proc->mmap_brk <= max_addr) proc->mmap_brk = max_addr + 0x10000;
    
    }

    /* Leave a guard below a 16 KiB default stack for nested native calls.
     * An ELF may request a bigger non-executable stack; argv stays at the top. */
    unsigned pages = 4;
    const elf64_phdr_t* programs = (const elf64_phdr_t*)((const uint8_t*)elf_data + mhdr->phoff);
    for (uint16_t i = 0; i < mhdr->phnum; ++i) {
        if (programs[i].type != 0x6474e551U || !programs[i].memsz) continue; /* PT_GNU_STACK */
        if (programs[i].memsz > 128 * 1024 || (programs[i].flags & PF_X)) return ERR_INVAL;
        unsigned requested=(unsigned)((programs[i].memsz+PAGE_SIZE-1)/PAGE_SIZE);
        if (requested>pages) pages=requested;
    }
    size_t args_size = 0;
    for (int i = 0; i < argc; ++i) args_size += kstrlen(argv[i]) + 1;
    for (int i = 0; i < envc; ++i) args_size += kstrlen(envp[i]) + 1;
    if (args_size > PAGE_SIZE || (size_t)(3 + argc + envc + (has_interp ? 14 : 0)) * 8 + 15 >
        PAGE_SIZE - args_size) return ERR_INVAL;

    uint64_t stack_offset = (aslr_rand() & (ASLR_STACK_PAGES - 1)) * PAGE_SIZE;
    uint64_t bottom = ASLR_STACK_BASE + stack_offset + PAGE_SIZE;
    uint64_t user_stack = bottom + (pages - 1) * PAGE_SIZE;
    uint64_t user_stack_top = user_stack + PAGE_SIZE;
    uint64_t cr3 = proc->cr3;
    for (uint64_t va = bottom - PAGE_SIZE; va < user_stack_top; va += PAGE_SIZE) {
        page_entry_t* entry = vmm_peek_pte(cr3, va);
        if (entry && (*entry & PAGE_PRESENT)) return ERR_BUSY;
    }
    uint64_t phys[32];
    unsigned mapped = 0;
    for (; mapped < pages; ++mapped) {
        phys[mapped] = pmm_alloc_page();
        if (!phys[mapped]) { e = ERR_NOMEM; break; }
        kmemset((void*)PHYS_TO_VIRT(phys[mapped]), 0, PAGE_SIZE);
        e = vmm_map_page(cr3, bottom + mapped * PAGE_SIZE, phys[mapped],
                         PAGE_USER | PAGE_WRITE | PAGE_NX);
        if (e) { pmm_free_page(phys[mapped]); break; }
    }
    if (mapped != pages) {
        while (mapped) {
            --mapped;
            vmm_unmap_page(cr3, bottom + mapped * PAGE_SIZE);
            pmm_free_page(phys[mapped]);
        }
        return e;
    }
    uint64_t stack_page = phys[pages - 1];

    /* Build ELF ABI stack layout */
    uint8_t* stk = (uint8_t*)PHYS_TO_VIRT(stack_page);

    uint64_t string_off = PAGE_SIZE;
    uint64_t args_user[32], env_user[16];
    for (int i = envc - 1; i >= 0; --i) {
        size_t n = kstrlen(envp[i]) + 1;
        string_off -= n;
        kmemcpy(stk + string_off, envp[i], n);
        env_user[i] = user_stack + string_off;
    }
    for (int i = argc - 1; i >= 0; --i) {
        size_t n = kstrlen(argv[i]) + 1;
        string_off -= n;
        kmemcpy(stk + string_off, argv[i], n);
        args_user[i] = user_stack + string_off;
    }
    uint64_t n_auxv = has_interp ? 14 : 0;
    uint64_t abi_size = (3 + argc + envc + n_auxv) * 8;
    uint64_t rsp_off = (string_off - abi_size) & ~15ULL;
    user_stack_top = user_stack + rsp_off;

    uint64_t pos = rsp_off;
    *(uint64_t*)(stk + pos) = (uint64_t)argc; pos += 8;
    const uint64_t argv_ptr = user_stack + pos;
    for (int i = 0; i < argc; ++i) {
        *(uint64_t*)(stk + pos) = args_user[i];
        pos += 8;
    }
    *(uint64_t*)(stk + pos) = 0; pos += 8;
    const uint64_t env_ptr = user_stack + pos;
    for (int i = 0; i < envc; ++i) {
        *(uint64_t*)(stk + pos) = env_user[i];
        pos += 8;
    }
    *(uint64_t*)(stk + pos) = 0; pos += 8;

    if (has_interp) {
        *(uint64_t*)(stk + pos) = 3;          pos += 8;
        *(uint64_t*)(stk + pos) = main_phdr;  pos += 8;
        *(uint64_t*)(stk + pos) = 4;                     pos += 8;
        *(uint64_t*)(stk + pos) = sizeof(elf64_phdr_t);  pos += 8;
        *(uint64_t*)(stk + pos) = 5;           pos += 8;
        *(uint64_t*)(stk + pos) = main_phnum;  pos += 8;
        *(uint64_t*)(stk + pos) = 6;      pos += 8;
        *(uint64_t*)(stk + pos) = 4096;   pos += 8;
        *(uint64_t*)(stk + pos) = 7;           pos += 8;
        *(uint64_t*)(stk + pos) = interp_base; pos += 8;
        *(uint64_t*)(stk + pos) = 9;          pos += 8;
        *(uint64_t*)(stk + pos) = main_entry; pos += 8;
        *(uint64_t*)(stk + pos) = 0; pos += 8;
        *(uint64_t*)(stk + pos) = 0; pos += 8;
    }

    /* Update entry point to interpreter if dynamic linking */
    if (has_interp) {
        proc->entry_point = interp_entry;
    }

    /* Set heap base (brk) immediately after the user stack */
    proc->stack_base=bottom;
    proc->stack_limit=user_stack+PAGE_SIZE;
    proc->user_stack_top=proc->stack_limit;

    /* Map signal trampoline page for sigreturn, plus auxv data at a fixed offset */
    {
        uint8_t* tramp = process_map_signal_trampoline(cr3);
        if (!tramp) return ERR_NOMEM;

        /* Write auxv + argc at fixed offset 0x100 in the trampoline page */
        uint64_t* ap = (uint64_t*)(tramp + 0x100);
        if (has_interp) {
            *ap++ = 3;    *ap++ = main_phdr;
            *ap++ = 4;    *ap++ = sizeof(elf64_phdr_t);
            *ap++ = 5;    *ap++ = main_phnum;
            *ap++ = 6;    *ap++ = 4096;
            *ap++ = 7;    *ap++ = interp_base;
            *ap++ = 9;    *ap++ = main_entry;
            *ap++ = 0;    *ap++ = 0;
        } else {
            *ap++ = 0; *ap++ = 0; /* AT_NULL sentinel */
        }
        /* Store argc and argv[0] at fixed offsets for ld.so */
        *(uint64_t*)(tramp + 0x0F0) = (uint64_t)argc;
        *(uint64_t*)(tramp + 0x0F8) = args_user[0];
        *(uint64_t*)(tramp + 0x180) = argv_ptr;
    }

    *start = (process_image_start_t){user_stack_top, argv_ptr, env_ptr, stack_page};
    return ERR_OK;
}

/* Executable pathname is supplied by the loader, never inferred from
 * argv[0]. Publish metadata only after the new image is viable. */
void process_set_launch(process_t* proc,const char* exe,int argc,char* const argv[]) {
    cpu_flags_t irq;
    spinlock_acquire(&process_lock,&irq);
    proc->exe_path[0]=0;
    if (exe && *exe) {
        unsigned prefix=exe[0]!='/' ? 1 : 0;
        size_t len=kstrlen(exe);
        if (len+prefix<sizeof proc->exe_path) {
            if (prefix) proc->exe_path[0]='/';
            kmemcpy(proc->exe_path+prefix,exe,len+1);
        }
    }
    unsigned used=0;
    for (int i=0;i<argc;i++) {
        size_t len=kstrlen(argv[i])+1;
        if (len>sizeof proc->cmdline-used) break;
        kmemcpy(proc->cmdline+used,argv[i],len);
        used+=(unsigned)len;
    }
    proc->cmdline_size=used;
    spinlock_release(&process_lock,irq);
}

err_t process_exec_argv(process_t* proc, const void* elf_data, size_t elf_len,
                        int argc, char* const argv[], const char* exe) {
    process_image_start_t start;
    err_t ret = process_prepare_image(proc, elf_data, elf_len, argc, argv, 0, NULL, &start);
    if (ret != ERR_OK) return ret;
    thread_t* tcb = thread_alloc();
    if (!tcb) return ERR_NOMEM;
    uint64_t* sp = (uint64_t*)((uint8_t*)tcb->kernel_stack + tcb->kernel_stack_size);

    *(--sp) = USER_DS;
    *(--sp) = start.rsp;
    *(--sp) = 0x202;
    *(--sp) = USER_CS;
    *(--sp) = proc->entry_point;

    *(--sp) = 0;
    *(--sp) = 0;

    /* fork_child_entry pops rax..r15 in the reverse of this order. */
    *(--sp) = 0; *(--sp) = 0; *(--sp) = 0; /* r15, r14, r13 */
    *(--sp) = 0; *(--sp) = 0; *(--sp) = 0; /* r12, r11, r10 */
    *(--sp) = 0; *(--sp) = 0; *(--sp) = 0; /* r9, r8, rbp */
    *(--sp) = (uint64_t)argc;
    *(--sp) = start.argv;
    *(--sp) = start.envp;
    *(--sp) = 0; *(--sp) = 0; *(--sp) = 0; /* rcx, rbx, rax */

    *(--sp) = (uint64_t)fork_child_entry;
    *(--sp) = 0; *(--sp) = 0; *(--sp) = 0;
    *(--sp) = 0; *(--sp) = 0; *(--sp) = 0;

    tcb->id = __sync_fetch_and_add(&next_thread_id, 1);
    tcb->rsp = (uint64_t)sp;
    tcb->cr3 = proc->cr3;
    tcb->state = THREAD_CREATED;
    tcb->priority = THREAD_DEF_PRIO;
    tcb->base_priority = THREAD_DEF_PRIO;
    tcb->time_slice_remaining = 0;
    tcb->user_code_page = 0;
    tcb->user_stack_page = start.stack_page;
    tcb->proc = proc;
    kstrncpy(tcb->name, proc->name, THREAD_NAME_MAX - 1);

    extern void all_threads_add(thread_t* t);
    all_threads_add(tcb);

    process_link_thread(proc, tcb);
    process_set_launch(proc, exe, argc, argv);
    __atomic_store_n(&proc->memory_ready,1,__ATOMIC_RELEASE);

    sched_add_thread(tcb);

    return ERR_OK;
}

void process_release_vfs_refs(process_t* proc) {
    vfs_node_t* nodes[MAX_FDS];
    vfs_path_label_t* labels[MAX_FDS];
    vfs_regular_pos_t* positions[MAX_FDS];
    unsigned count = 0;
    cpu_flags_t flags;
    spinlock_acquire(&vfs_global_lock, &flags);
    for (unsigned i = 0; i < MAX_FDS; ++i) {
        if (proc->fds[i].used) {
            labels[count] = proc->fds[i].path_label;
            positions[count] = vfs_fd_regular_pos(&proc->fds[i]);
            nodes[count++] = proc->fds[i].node;
        }
        proc->fds[i] = (vfs_fd_t){0};
    }
    spinlock_release(&vfs_global_lock, flags);
    /* Put each open reference without reporting an early pipe close for
     * an inherited copy. As elsewhere, last references run destructors. */
    for (unsigned i = 0; i < count; ++i) {
        vfs_drop_path_label(labels[i]);
        vfs_regular_pos_put(positions[i]);
        vfs_put_node(nodes[i]);
    }
}

extern void shell_console_release(uint64_t pid, uint64_t domain, int status);

err_t process_exit(process_t* proc, int exit_code) {
    if (!proc) return ERR_INVAL;

    if (!__sync_bool_compare_and_swap(&proc->exited, 0, 1)) return ERR_OK;
    proc->exit_code = exit_code;
    /* An active service supervisor adopts its worker descendants. Otherwise
     * preserve the ordinary init reparenting path. */
    cpu_flags_t _sflags; spinlock_acquire(&process_lock, &_sflags);
    pid_t adopter = 1;
    for (int i = 0; proc->service_owner && i < MAX_PROCESSES; ++i) {
        const process_t* owner = &process_table[i];
        if (owner->pid == proc->service_owner && !owner->exited && !owner->reaped) {
            adopter = owner->pid;
            break;
        }
    }
    for (int i = 0; i < MAX_PROCESSES; i++) {
        process_t* child = &process_table[i];
        if (child->pid && !child->reaped && child->ppid == proc->pid)
            child->ppid = proc->service_group && child->service_group == proc->service_group ? adopter : 1;
    }
    spinlock_release(&process_lock, _sflags);

    /* Free resources: user pages and slot.  If we are the last thread
     * in the process (thread_count <= 0) then free everything.
     * NOTE: the slot (proc->pid) stays valid for waitpid to collect
     * the exit status — it is cleared by process_reap() instead. */
    if (proc->thread_count <= 0 && current_thread && current_thread->proc == proc) {
        shell_console_release(proc->pid, proc->console_domain, exit_code);
        kernel_mq_process_exit(proc->pid);
        process_release_vfs_refs(proc);
        pkgview_drop_writer(proc->pid);
    }
    if (proc->cr3 && proc->thread_count <= 0) {
        /* Save kernel CR3 on first call */
        if (!kernel_cr3) {
            uint64_t cr3_val;
            asm volatile("mov %%cr3, %0" : "=r"(cr3_val));
            kernel_cr3 = cr3_val;
        }

        /* Switch to kernel page table for PMM operations */
        uint64_t saved_cr3;
        asm volatile("mov %%cr3, %0" : "=r"(saved_cr3));
        if (saved_cr3 != kernel_cr3)
            asm volatile("mov %0, %%cr3" : : "r"(kernel_cr3) : "memory");

        /* Validate PML4 belongs to this process before freeing */
        {
            page_entry_t* pml4v = (page_entry_t*)PHYS_TO_VIRT(proc->cr3);
            uint64_t stamp = pml4v[255];
            if (stamp != (uint64_t)proc->pid) {
                kprintf("[EXIT] WARN pid %d (%s) PML4=0x%lx stamp=%lu != pid=%d — "
                        "page reused, skipping free\n",
                        proc->pid, proc->name, proc->cr3, stamp, proc->pid);
                proc->cr3 = 0;
                if (saved_cr3 != kernel_cr3)
                    asm volatile("mov %0, %%cr3" : : "r"(kernel_cr3) : "memory");
                goto publish;
            }
            /* Clear PID stamp so vmm_free_user_pages doesn't misinterpret
             * pml4[255] as a present page-table entry and try to read
             * physical page 0 (BIOS IVT) as a PDPT */
            pml4v[255] = 0;
        }

        vmm_free_user_pages(proc->cr3);
        vma_cleanup(proc);
        pmm_free_page(proc->cr3);
        proc->cr3 = 0;

        /* Stay on kernel CR3 -- do NOT restore saved_cr3 if it was
         * the process's now-freed PML4 (e.g., clone threads sharing CR3) */
    }

publish:;
    /* Capture identifiers before publishing: the waiter may consume and
     * scheduler may retire the slot as soon as the lock is released. */
    spinlock_acquire(&process_lock, &_sflags);
    pid_t parent_id = proc->ppid, child_id = proc->pid;
    eventbus_child_exit(parent_id, child_id, exit_code);
    __atomic_store_n(&proc->exit_ready, 1, __ATOMIC_RELEASE);
    sched_wake(&proc->exit_waiters);
    spinlock_release(&process_lock, _sflags);
    if (parent_id > 0) {
        process_t* parent = process_find(parent_id);
        if (parent) {
            signal_send(parent_id, SIGCHLD);
            signal_process(parent);
        }
    }
    return ERR_OK;
}

int process_exit_ready(const process_t* proc) {
    return __atomic_load_n(&proc->exit_ready, __ATOMIC_ACQUIRE);
}

void process_link_thread(process_t* proc, thread_t* thread) {
    cpu_flags_t flags;
    spinlock_acquire(&process_lock, &flags);
    list_add_tail(&proc->threads, &thread->threads_node);
    __sync_fetch_and_add(&proc->thread_count, 1);
    spinlock_release(&process_lock, flags);
}

static void release_if_detached(process_t* proc) {
    if (proc->threads.next != &proc->threads) return;
    if (proc->exited) pkgview_drop_writer(proc->pid);
    if (proc->reaped) proc->pid = 0;
}

void process_detach_thread(thread_t* thread) {
    cpu_flags_t flags;
    spinlock_acquire(&process_lock, &flags);
    process_t* proc = thread->proc;
    if (proc) {
        list_del(&thread->threads_node);
        thread->proc = NULL;
        release_if_detached(proc);
    }
    spinlock_release(&process_lock, flags);
}

static void reap_locked(process_t* proc) {
    if (!proc->pid || proc->reaped) return;
    list_del(&proc->process_node);
    proc->reaped = 1;
    release_if_detached(proc);
}

int process_service_group(process_t* owner, pid_t group, unsigned operation) {
    if (!owner || group <= 1 || operation > OP_SERVICE_FORCE) return ERR_INVAL;
    int live = 0, seen = 0;
    cpu_flags_t flags;
    spinlock_acquire(&process_lock, &flags);
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        process_t* p = &process_table[i];
        if (!p->pid || p->reaped || p->service_group != group ||
            p->service_owner != owner->pid || p->pid == owner->pid) continue;
        seen = 1;
        if (process_exit_ready(p)) {
            /* Preserve the leader's status for the ordinary waitpid API. */
            if (p->pid != group && p->ppid == owner->pid) reap_locked(p);
            continue;
        }
        ++live;
        if (p->exited) continue;
        if (operation == OP_SERVICE_FORCE) {
            /* Never free a different CPU's active address space or stack. */
            __atomic_store_n(&p->service_force_exit, 1, __ATOMIC_RELEASE);
        } else if (operation == OP_SERVICE_TERM) {
            cpu_flags_t sig_flags;
            spinlock_acquire(&p->signal_lock, &sig_flags);
            if (p->signal_actions[SIGTERM].sa_handler &&
                p->signal_actions[SIGTERM].sa_handler != SIG_IGN)
                __sync_fetch_and_or(&p->pending_signals, 1ULL << SIGTERM);
            spinlock_release(&p->signal_lock, sig_flags);
        }
    }
    spinlock_release(&process_lock, flags);
    return seen || operation == OP_SERVICE_QUERY ? live : ERR_NOENT;
}

int process_console_domain_drained(pid_t domain) {
    if (!domain) return 0;
    int drained = 1;
    cpu_flags_t flags;
    spinlock_acquire(&process_lock, &flags);
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        process_t* p = &process_table[i];
        if (p->pid && p->console_domain == domain &&
            (!process_exit_ready(p) || p->threads.next != &p->threads)) {
            drained = 0;
            break;
        }
    }
    spinlock_release(&process_lock, flags);
    return drained;
}

int process_init_running(void) {
    int live = 0;
    cpu_flags_t flags;
    spinlock_acquire(&process_lock, &flags);
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        process_t* p = &process_table[i];
        if (p->pid == 1 && !p->reaped) {
            live = !p->exited && p->thread_count;
            break;
        }
    }
    spinlock_release(&process_lock, flags);
    return live;
}

int process_services_live(void) {
    int live = 0;
    cpu_flags_t flags;
    spinlock_acquire(&process_lock, &flags);
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        process_t* p = &process_table[i];
        if (p->pid && !p->reaped && p->service_group && !process_exit_ready(p)) {
            live = 1;
            break;
        }
    }
    spinlock_release(&process_lock, flags);
    return live;
}

void process_reap(process_t* proc) {
    if (!proc) return;
    cpu_flags_t flags;
    spinlock_acquire(&process_lock, &flags);
    if (process_exit_ready(proc) || proc->threads.next == &proc->threads)
        reap_locked(proc);
    spinlock_release(&process_lock, flags);
}

int64_t process_wait_peek(pid_t parent, pid_t wanted, int options, int* status, int* exited) {
    cpu_flags_t flags;
    spinlock_acquire(&process_lock, &flags);
    int64_t ret = ERR_NOENT;
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        process_t* p = &process_table[i];
        if (!p->pid || p->reaped || p->ppid != parent ||
            (wanted != (pid_t)-1 && p->pid != wanted)) continue;
        ret = 0;
        *exited = process_exit_ready(p);
        if (*exited || ((options & WUNTRACED) && (p->flags & PROC_FLAG_STOPPED))) {
            *status = *exited ? p->exit_code : W_STOPCODE(SIGTSTP);
            ret = p->pid;
            break;
        }
    }
    spinlock_release(&process_lock, flags);
    return ret;
}

int process_reap_child(pid_t parent, pid_t pid) {
    cpu_flags_t flags;
    spinlock_acquire(&process_lock, &flags);
    int ret = ERR_NOENT;
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        process_t* p = &process_table[i];
        if (p->pid == pid && !p->reaped && p->ppid == parent && process_exit_ready(p)) {
            reap_locked(p);
            ret = ERR_OK;
            break;
        }
    }
    spinlock_release(&process_lock, flags);
    return ret;
}

process_t* process_find(pid_t pid) {
    cpu_flags_t _sflags; spinlock_acquire(&process_lock, &_sflags);
    for (int i = 0; i < MAX_PROCESSES; i++) {
        if (pid && process_table[i].pid == pid && !process_table[i].reaped) {
            spinlock_release(&process_lock, _sflags);
            return &process_table[i];
        }
    }
    spinlock_release(&process_lock, _sflags);
    return NULL;
}

int process_inspect(pid_t pid, int (*inspect)(const process_t*, void*), void* data) {
    if (!pid || !inspect) return ERR_INVAL;
    int result = ERR_NOENT;
    cpu_flags_t irq;
    spinlock_acquire(&process_lock, &irq);
    for (int i = 0; i < MAX_PROCESSES; ++i) {
        if (process_table[i].pid == pid && !process_table[i].reaped) {
            result = inspect(&process_table[i], data);
            break;
        }
    }
    spinlock_release(&process_lock, irq);
    return result;
}

pid_t process_get_current_pid(void) {
    if (current_thread && current_thread->proc)
        return current_thread->proc->pid;
    return 0;
}

static int signal_default_action(int sig) {
    switch (sig) {
        case SIGKILL:
        case SIGTERM:
        case SIGINT:
        case SIGQUIT:
        case SIGILL:
        case SIGABRT:
        case SIGFPE:
        case SIGSEGV:
        case SIGPIPE:
        case SIGALRM:
        case SIGBUS:
        case SIGSYS:
        case SIGXCPU:
        case SIGXFSZ:
            return SIGACT_TERM;
        case SIGSTOP:
        case SIGTSTP:
        case SIGTTIN:
        case SIGTTOU:
            return SIGACT_STOP;
        case SIGCONT:
            return SIGACT_CONT;
        default:
            return SIGACT_IGN;
    }
}

/* Userspace shipped different signal numbers from the kernel's internal
 * numbering. Preserve the userspace ABI at both directions of the boundary. */
static const uint8_t user_signal_map[] = {
    0, SIGABRT, SIGALRM, SIGBUS, SIGCHLD, SIGCONT, SIGFPE, SIGHUP, SIGILL,
    SIGINT, SIGKILL, SIGPIPE, SIGQUIT, SIGSEGV, SIGSTOP, SIGTERM, SIGTSTP,
    SIGUSR1, SIGUSR2
};

int signal_from_user(int signo) {
    if (signo < 0 || (unsigned)signo >= sizeof user_signal_map) return -1;
    return user_signal_map[signo];
}

int signal_to_user(int signo) {
    for (unsigned i = 1; i < sizeof user_signal_map; ++i)
        if (user_signal_map[i] == signo) return (int)i;
    return -1;
}

void signal_send(pid_t pid, int sig) {
    if (sig < 0 || sig >= NSIG) return;
    if (!pid) return;
    cpu_flags_t slots;
    spinlock_acquire(&process_lock,&slots);
    process_t* proc=NULL;
    for (int i=0;i<MAX_PROCESSES;i++) {
        process_t* p=&process_table[i];
        if (p->pid==pid && !p->reaped && !p->exited) { proc=p; break; }
    }
    if (!proc) {
        spinlock_release(&process_lock,slots);
        return;
    }

    cpu_flags_t _sflags; spinlock_acquire(&proc->signal_lock, &_sflags);
    /* SIGCONT cancels pending stop signals */
    if (sig == SIGCONT)
        proc->pending_signals &= ~((1UL << SIGSTOP) | (1UL << SIGTSTP));

    /* SIGSTOP/SIGTSTP cancel pending SIGCONT */
    if (sig == SIGSTOP || sig == SIGTSTP)
        proc->pending_signals &= ~(1UL << SIGCONT);

    proc->pending_signals |= (1UL << sig);
    epoll_signal_source(&proc->signal_lock);
    sched_wake_timed(&proc->signal_lock);
    spinlock_release(&proc->signal_lock, _sflags);
    spinlock_release(&process_lock,slots);
}

void signal_process(process_t* proc) {
    if (!proc) return;
    uint64_t pending = proc->pending_signals & ~proc->blocked_signals;
    if (!pending) return;

    for (int sig = 1; sig < NSIG; sig++) {
        if (!(pending & (1UL << sig))) continue;
        /* Check for custom handler */
        if (proc->signal_actions[sig].sa_handler &&
            proc->signal_actions[sig].sa_handler != SIG_DFL &&
            proc->signal_actions[sig].sa_handler != SIG_IGN) {
            /* Custom handler delivery happens in interrupt_handler
             * where the int_frame_t is available. Skip here. */
            continue;
        }

        __sync_fetch_and_and(&proc->pending_signals, ~(1UL << sig));

        /* Check for ignore */
        if (proc->signal_actions[sig].sa_handler == SIG_IGN)
            continue;

        /* The boot process only acts on signals with an explicit handler. */
        if (proc->pid == 1) continue;
        /* Default action */
        switch (signal_default_action(sig)) {
            case SIGACT_TERM: {
                kprintf("[SIGNAL] pid %d TERMINATED by signal %d (exit_code=%d)\n", proc->pid, sig, 128 + sig);
                /* Decrement all remaining threads so process_exit frees page tables */
                proc->thread_count = 0;
                process_exit(proc, 128 + sig);
                return;
            }
            case SIGACT_STOP: {
                if (!(proc->flags & PROC_FLAG_STOPPED)) {
                    proc->flags |= PROC_FLAG_STOPPED;
                    kprintf("[SIGNAL] pid %d stopped by signal %d\n", proc->pid, sig);
                    /* Block all threads in the process */
                    cpu_flags_t _sflags; spinlock_acquire(&process_lock, &_sflags);
                    struct list_head* iter = proc->threads.next;
                    while (iter != &proc->threads) {
                        thread_t* t = container_of(iter, thread_t, threads_node);
                        iter = iter->next;
                        if (t->state == THREAD_READY || t->state == THREAD_RUNNING) {
                            sched_remove_thread(t);
                            t->state = THREAD_BLOCKED;
                        }
                    }
                    spinlock_release(&process_lock, _sflags);
                }
                return;
            }
            case SIGACT_CONT: {
                if (proc->flags & PROC_FLAG_STOPPED) {
                    proc->flags &= ~PROC_FLAG_STOPPED;
                    kprintf("[SIGNAL] pid %d continued by signal %d\n", proc->pid, sig);
                    /* Unblock all threads in the process */
                    struct list_head* iter = proc->threads.next;
                    while (iter != &proc->threads) {
                        thread_t* t = container_of(iter, thread_t, threads_node);
                        iter = iter->next;
                        if (t->state == THREAD_BLOCKED) {
                            sched_add_thread(t);
                        }
                    }
                }
                return;
            }
            default:
                break;
        }
    }
}

void signal_send_pgid(pid_t pgid, int sig) {
    if (sig < 0 || sig >= NSIG) return;
    if (pgid <= 0) return;

    pid_t pids[MAX_PROCESSES];
    int count = 0;

    cpu_flags_t _sflags; spinlock_acquire(&process_lock, &_sflags);
    for (int i = 0; i < MAX_PROCESSES; i++) {
        if (process_table[i].pid > 0 && process_table[i].pgid == pgid) {
            pids[count++] = process_table[i].pid;
        }
    }
    spinlock_release(&process_lock, _sflags);

    for (int i = 0; i < count; i++) {
        signal_send(pids[i], sig);
        process_t* p = process_find(pids[i]);
        signal_process(p);
    }
}

void signal_deliver_custom(process_t* proc, int_frame_t* frame) {
    if (!proc || !frame) return;
    if ((frame->cs & 3) != 3) return; /* not from user mode */

    cpu_flags_t _sflags; spinlock_acquire(&proc->signal_lock, &_sflags);
    uint64_t pending = proc->pending_signals & ~proc->blocked_signals;
    if (!pending) { spinlock_release(&proc->signal_lock, _sflags); return; }

    for (int sig = 1; sig < NSIG; sig++) {
        if (!(pending & (1UL << sig))) continue;

        void* handler = proc->signal_actions[sig].sa_handler;
        if (!handler || handler == SIG_DFL || handler == SIG_IGN)
            continue;

        proc->pending_signals &= ~(1UL << sig);
        spinlock_release(&proc->signal_lock, _sflags);

        /* Build sigframe from saved user context */
        sigframe_t sf;
        sf.rax  = frame->rax;
        sf.rbx  = frame->rbx;
        sf.rcx  = frame->rcx;
        sf.rdx  = frame->rdx;
        sf.rsi  = frame->rsi;
        sf.rdi  = frame->rdi;
        sf.rbp  = frame->rbp;
        sf.r8   = frame->r8;
        sf.r9   = frame->r9;
        sf.r10  = frame->r10;
        sf.r11  = frame->r11;
        sf.r12  = frame->r12;
        sf.r13  = frame->r13;
        sf.r14  = frame->r14;
        sf.r15  = frame->r15;
        sf.rip  = frame->rip;
        sf.cs   = frame->cs;
        sf.rflags = frame->rflags;
        sf.rsp  = frame->rsp;
        sf.ss   = frame->ss;
        sf.sig  = signal_to_user(sig);
        sf.pad  = 0;

        /* Push onto user stack (low to high):
         *   [return address = SIGNAL_TRAMPOLINE_ADDR]  <- handler's RSP
         *   [sigframe_t]                                 <- rdi for sigreturn
         */
        uint64_t user_rsp = frame->rsp - 128; /* preserve the AMD64 red zone */
        user_rsp -= sizeof(sigframe_t);
        user_rsp &= ~15ULL;
        user_rsp -= 8;

        {
            uint64_t tramp_addr = SIGNAL_TRAMPOLINE_ADDR;
            if (copy_to_user((void*)user_rsp, &tramp_addr, 8) != 0)
                return;
        }
        if (copy_to_user((void*)(user_rsp + 8), &sf, sizeof(sf)) != 0)
            return;

        /* Modify int_frame to invoke user handler */
        frame->rdi = (uint64_t)sf.sig;
        frame->rip = (uint64_t)handler;
        frame->rsp = user_rsp;
        return;
    }
    spinlock_release(&proc->signal_lock, _sflags);
}

void process_iterate(void (*cb)(process_t* proc, void* arg), void* arg) {
    cpu_flags_t _sf;
    spinlock_acquire(&process_lock, &_sf);
    list_head_t* pos = process_list.next;
    while (pos != &process_list) {
        process_t* p = container_of(pos, process_t, process_node);
        pos = pos->next;
        cb(p, arg);
    }
    spinlock_release(&process_lock, _sf);
}

int process_count(void) {
    cpu_flags_t _sf;
    spinlock_acquire(&process_lock, &_sf);
    int cnt = 0;
    list_head_t* pos = process_list.next;
    while (pos != &process_list) { cnt++; pos = pos->next; }
    spinlock_release(&process_lock, _sf);
    return cnt;
}
