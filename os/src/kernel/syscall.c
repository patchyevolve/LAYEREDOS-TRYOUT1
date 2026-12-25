#include "opertur_update_state.h"
#include "boot_update.h"
#include "opertur_version.h"
#include "kernel.h"
#include "pkgview.h"
#include "pkg_system_store.h"
#include "syscall.h"
#include "syscall_defs.h"
#include "eventbus.h"
#include "eventfd.h"
#include "timerfd.h"
#include "mqueue.h"
#include "dns.h"
#include "signalfd.h"
#include "sched.h"
#include "hal.h"
#include "pmm.h"
#include "vmm.h"
#include "process.h"
#include "service_group.h"
#include "init_power.h"
#include "power_request.h"
#include "hpet.h"
#include "vfs.h"
#include "elf.h"
#include "kmalloc.h"
#include "pipe.h"
#include "tty.h"
#include "pty.h"
#include "net.h"
#include "ntp.h"
#include "platform_rtc.h"
#include "errno.h"
#include "fcntl.h"
#include "security.h"
#include "random.h"
#include "sha256.h"
#include "vma.h"
#include "net_ns.h"

/* Syscall-local constants */
#define CLONE_NEWNET  0x40000000
#include "unix.h"
#include "secure_boot.h"
#include "futex.h"
#include "net_ns.h"
#include "veth.h"
#include "netconfig.h"
#include "block.h"
#include "arp.h"
#include "ndp.h"
#include "ipv4.h"
#include "route.h"
#include "epoll.h"
#include "shm.h"
#include <sys/shm.h>

#define USER_VIRT_START 0x40000000UL
#define USER_VIRT_END   0x80000000UL

/* Translate kernel ERR_* codes to POSIX errno values for userspace.
 * Called at the syscall return boundary so all userspace syscall
 * wrappers (which do `errno = (int)(-ret)`) get the correct errno. */
static int kernel_err_to_posix(int kerr) {
    switch (kerr) {
    case ERR_GENERAL:   return EIO;
    case ERR_NOMEM:     return ENOMEM;
    case ERR_INVAL:     return EINVAL;
    case ERR_BADADDR:   return EFAULT;
    case ERR_BUSY:      return EBUSY;
    case ERR_TIMEOUT:   return ETIMEDOUT;
    case ERR_INTR:      return EINTR;
    case ERR_AGAIN:     return EAGAIN;
    case ERR_FAULT:     return EFAULT;
    case ERR_NOSYS:     return ENOSYS;
    case ERR_PERM:      return EPERM;
    case ERR_EXIST:     return EEXIST;
    case ERR_NOENT:     return ENOENT;
    case ERR_IO:        return EIO;
    case ERR_NOSPACE:   return ENOSPC;
    case ERR_NAMETOOLONG: return ENAMETOOLONG;
    case ERR_NOTCONN:   return ENOTCONN;
    case ERR_CONNREFUSED: return ECONNREFUSED;
    case ERR_BADFD:     return EBADF;
    default:            return EINVAL;
    }
}

static inline void smap_enable(void) {
    if (hal_smap_enabled())
        asm volatile("stac" ::: "memory");
}

static inline void smap_disable(void) {
    if (hal_smap_enabled())
        asm volatile("clac" ::: "memory");
}

static int is_user_range_valid(uint64_t addr, size_t len) {
    if (len == 0) return 0;
    uint64_t end = addr + len;
    if (end <= addr) return 0;
    if (addr < USER_VIRT_START) return 0;
    if (end > USER_VIRT_END) return 0;
    return 1;
}

static int is_user_memory_mapped(uint64_t addr, size_t len, int write) {
    uint64_t start_page = addr & ~0xFFFULL;
    uint64_t end_page = (addr + len + 0xFFFULL) & ~0xFFFULL;
    uint64_t cr3 = current_thread && current_thread->cr3
                   ? current_thread->cr3
                   : vmm_get_kernel_pml4();
    for (uint64_t page = start_page; page < end_page; page += PAGE_SIZE) {
        page_entry_t* pte = vmm_walk_pagetable(cr3, page);
        if (!pte) return 0;
        if (!(*pte & PAGE_PRESENT)) return 0;
        if (!(*pte & PAGE_USER)) return 0;
        if (write && !(*pte & PAGE_WRITE)) return 0;
    }
    return 1;
}

int copy_from_user(void* dst, const void* src, size_t n) {
    if (!dst || !src) return ERR_FAULT;
    if (n == 0) return 0;
    if (!is_user_range_valid((uint64_t)src, n)) return ERR_FAULT;
    if (!is_user_memory_mapped((uint64_t)src, n, 0)) return ERR_FAULT;

    cpu_flags_t flags = hal_save_irq();
    smap_enable();
    kmemcpy(dst, src, n);
    smap_disable();
    hal_restore_irq(flags);
    return 0;
}

int check_user_write(const void* dst,size_t n) {
    uint64_t at=(uint64_t)dst;
    return is_user_range_valid(at,n) && is_user_memory_mapped(at,n,1) ? ERR_OK : ERR_FAULT;
}

int copy_to_user(void* dst, const void* src, size_t n) {
    if (!dst || !src) return ERR_FAULT;
    if (n == 0) return 0;
    if (!is_user_range_valid((uint64_t)dst, n)) return ERR_FAULT;
    if (!is_user_memory_mapped((uint64_t)dst, n, 1)) return ERR_FAULT;

    cpu_flags_t flags = hal_save_irq();
    smap_enable();
    kmemcpy(dst, src, n);
    smap_disable();
    hal_restore_irq(flags);
    return 0;
}

int strncpy_from_user(void* dst, const void* src, size_t max) {
    if (!dst || !src || max == 0) return ERR_FAULT;
    if (!is_user_range_valid((uint64_t)src, 1)) return ERR_FAULT;
    if (!is_user_range_valid((uint64_t)src + max - 1, 1)) return ERR_FAULT;

    cpu_flags_t flags = hal_save_irq();
    smap_enable();
    size_t i;
    for (i = 0; i < max; i++) {
        char c = ((volatile const char*)src)[i];
        ((volatile char*)dst)[i] = c;
        if (c == '\0') break;
    }
    smap_disable();
    hal_restore_irq(flags);
    if (i == max) return ERR_NAMETOOLONG;
    return (int)i;
}

static uint64_t sys_exit(int_frame_t* frame) {
    int exit_code = (int)frame->rdi;
    process_exit_current_thread(exit_code);
    return 0;
}

static void drop_fd_node(vfs_node_t** node) { vfs_put_node(*node); }

static uint64_t sys_write(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    const char* buf = (const char*)frame->rsi;
    size_t count = (size_t)frame->rdx;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (s) {
        char kbuf[512];
        size_t written = 0;
        while (count > 0) {
            size_t chunk = count > sizeof(kbuf) ? sizeof(kbuf) : count;
            if (copy_from_user(kbuf, buf + written, chunk) != 0)
                return (uint64_t)(int64_t)ERR_FAULT;
            int ret = sock_send(s, (const uint8_t*)kbuf, chunk);
            if (ret<=0) return written?(uint64_t)written:(uint64_t)(int64_t)ret;
            written += (size_t)ret;
            count -= (size_t)ret;
        }
        return (uint64_t)written;
    }

    char stack_buf[512];
    /* Let the filesystem batch metadata for regular bulk I/O. Keep small
     * writes, terminal fallbacks and low-memory systems on the stack path. */
    size_t capacity = count < 16384 ? count : 16384;
    char* heap_buf = fd > 2 && capacity > sizeof(stack_buf) ? kmalloc(capacity) : NULL;
    char* kbuf = heap_buf ? heap_buf : stack_buf;
    if (!heap_buf) capacity = sizeof(stack_buf);
    size_t written = 0;
    int64_t error = ERR_OK;
    while (written < count) {
        size_t chunk = count - written;
        if (chunk > capacity) chunk = capacity;
        if (copy_from_user(kbuf, buf + written, chunk) != 0) {
            error = ERR_FAULT;
            break;
        }
        int missing;
        int64_t ret=vfs_write_checked(fd,kbuf,chunk,&missing);
        if (ret<=0) {
            /* Only an unbound legacy output may use the kernel console.
             * Reusing fd 1/2 for a real read-only file is not output. */
            if (missing && (fd==1 || fd==2)) {
                kconsole_write(kbuf, chunk);
                written += chunk;
            } else {
                error = ret;
            }
            break;
        }
        written += (size_t)ret;
        if ((uint64_t)ret < chunk) break;
    }
    if (heap_buf) kfree(heap_buf);
    return written ? (uint64_t)written : (uint64_t)error;
}

static uint64_t sys_read(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    char* buf = (char*)frame->rsi;
    size_t count = (size_t)frame->rdx;

    /* Check if this is a socket fd */
    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (s) {
        char kbuf[512];
        size_t read_size = count > sizeof(kbuf) ? sizeof(kbuf) : count;
        int ret = sock_recv(s, (uint8_t*)kbuf, read_size);
        if (ret < 0) return (uint64_t)(int64_t)ret;
        if (copy_to_user(buf, kbuf, (size_t)ret) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
        return (uint64_t)ret;
    }

    char kbuf[512];
    size_t total = 0;
    while (count > 0) {
        size_t chunk = count;
        if (chunk > sizeof(kbuf)) chunk = sizeof(kbuf);
        int64_t ret = vfs_read(fd, kbuf, chunk);
        if (ret < 0) return total ? (uint64_t)total : (uint64_t)ret;
        if (copy_to_user(buf + total, kbuf, (size_t)ret) != 0)
            return total ? (uint64_t)total : (uint64_t)(int64_t)ERR_FAULT;
        total += (size_t)ret;
        count -= (size_t)ret;
        if ((size_t)ret < chunk) break;
    }
    return (uint64_t)total;
}

static uint64_t sys_getpid(int_frame_t* frame) {
    (void)frame;
    if (current_thread && current_thread->proc)
        return current_thread->proc->pid;
    return 0;
}

static uint64_t sys_sbrk(int_frame_t* frame) {
    intptr_t increment=(intptr_t)frame->rdi;
    process_t* proc=current_thread?current_thread->proc:NULL;
    if (!proc || increment<0) return (uint64_t)(int64_t)ERR_INVAL;
    cpu_flags_t vf,pt;
    spinlock_acquire(&proc->vma_lock,&vf);
    spinlock_acquire(&proc->pt_lock,&pt);
    uint64_t old=proc->user_stack_top,result=old;
    if (!increment) goto out;
    if (old<USER_VIRT_START || old>=0x7fff0000ULL ||
        (uint64_t)increment>0x7fff0000ULL-old) {
        result=(uint64_t)(int64_t)ERR_NOMEM;
        goto out;
    }
    uint64_t end=old+(uint64_t)increment;
    uint64_t lo=(old+PAGE_SIZE-1)&PAGE_MASK, hi=(end+PAGE_SIZE-1)&PAGE_MASK;
    for (const vma_t* v=proc->vmas;v && v->start<hi;v=v->next)
        if (v->end>old) { result=(uint64_t)(int64_t)ERR_NOMEM; goto out; }
    for (uint64_t at=lo;at<hi;at+=PAGE_SIZE)
        if (vmm_peek_pte(proc->cr3,at) && *vmm_peek_pte(proc->cr3,at)) {
            result=(uint64_t)(int64_t)ERR_NOMEM;
            goto out;
        }
    uint64_t at;
    for (at=lo;at<hi;at+=PAGE_SIZE) {
        uint64_t page=pmm_alloc_page();
        if (!page) break;
        kmemset((void*)PHYS_TO_VIRT(page),0,PAGE_SIZE);
        if (vmm_map_page(proc->cr3,at,page,PAGE_USER|PAGE_WRITE|PAGE_NX)) {
            pmm_free_page(page);
            break;
        }
    }
    if (at!=hi) {
        while (at>lo) {
            at-=PAGE_SIZE;
            page_entry_t* leaf=vmm_walk_pagetable(proc->cr3,at);
            if (leaf) {
                uint64_t page=*leaf&PAGE_PHYS_MASK;
                vmm_unmap_page(proc->cr3,at);
                pmm_free_page(page);
            }
        }
        result=(uint64_t)(int64_t)ERR_NOMEM;
    } else proc->user_stack_top=end;
out:
    spinlock_release(&proc->pt_lock,pt);
    spinlock_release(&proc->vma_lock,vf);
    return result;
}

static int copy_path_from_user(const char* user_path, char* kernel_buf, size_t max_len) {
    int ret = strncpy_from_user(kernel_buf, user_path, max_len);
    if (ret < 0) return ret;
    kernel_buf[max_len - 1] = '\0';
    return 0;
}

/* Only actual file pathname operands use cwd. Hostnames, IPC names
 * and the stored target of a symbolic link remain literal strings. */
static int copy_file_path_from_user(const char* user,char* out,size_t capacity) {
    int rc=copy_path_from_user(user,out,capacity);
    if (rc) return rc;
    if (!out[0]) return ERR_NOENT;
    if (out[0]=='/') return 0;
    char cwd[256];
    process_t* proc=current_thread?current_thread->proc:NULL;
    if (proc) {
        cpu_flags_t flags;
        spinlock_acquire(&vfs_global_lock,&flags);
        kmemcpy(cwd,proc->cwd,sizeof cwd);
        spinlock_release(&vfs_global_lock,flags);
    } else { cwd[0]='/'; cwd[1]=0; }
    cwd[sizeof cwd-1]=0;
    size_t base=kstrlen(cwd), suffix=kstrlen(out);
    if (!base || cwd[0]!='/') return ERR_INVAL;
    unsigned slash=cwd[base-1]!='/' ? 1 : 0;
    if (base+slash+suffix+1>capacity) return ERR_NAMETOOLONG;
    for (size_t j=suffix+1;j>0;j--) out[base+slash+j-1]=out[j-1];
    kmemcpy(out,cwd,base);
    if (slash) out[base]='/';
    return 0;
}

static uint64_t sys_open(int_frame_t* frame) {
    const char* path = (const char*)frame->rdi;
    int flags = (int)frame->rsi;
    char kernel_path[256];
    int path_error=copy_file_path_from_user(path, kernel_path, sizeof(kernel_path));
    if (path_error) return (uint64_t)(int64_t)path_error;
    int fd = vfs_open(kernel_path, flags);
    if (fd < 0 && fd != ERR_GENERAL) return (uint64_t)(int64_t)fd;
    if (fd < 0) return (uint64_t)(int64_t)ERR_NOENT;
    return (uint64_t)(uint32_t)fd;
}

static uint64_t sys_close(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    if (vfs_close(fd) < 0)
        return (uint64_t)(int64_t)ERR_BADFD;
    return 0;
}

static uint64_t sys_readfile(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    char* buf = (char*)frame->rsi;
    size_t count = (size_t)frame->rdx;
    char kbuf[512];
    size_t total = 0;
    while (count > 0) {
        size_t chunk = count;
        if (chunk > sizeof(kbuf)) chunk = sizeof(kbuf);
        int64_t ret = vfs_read(fd, kbuf, chunk);
        if (ret < 0) return total ? (uint64_t)total : (uint64_t)(int64_t)ERR_IO;
        if (copy_to_user(buf + total, kbuf, (size_t)ret) != 0)
            return total ? (uint64_t)total : (uint64_t)(int64_t)ERR_FAULT;
        total += (size_t)ret;
        count -= (size_t)ret;
        if ((size_t)ret < chunk) break;
    }
    return (uint64_t)total;
}

static uint64_t sys_writefile(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    const char* buf = (const char*)frame->rsi;
    size_t count = (size_t)frame->rdx;
    char kbuf[512];
    size_t written = 0;
    while (count > 0) {
        size_t chunk = count;
        if (chunk > sizeof(kbuf)) chunk = sizeof(kbuf);
        if (copy_from_user(kbuf, buf + written, chunk) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
        int64_t ret = vfs_write(fd, kbuf, chunk);
        if (ret <= 0) return written ? (uint64_t)written : (uint64_t)ret;
        written += (size_t)ret;
        count -= (size_t)ret;
        if ((uint64_t)ret < chunk) break;
    }
    return (uint64_t)written;
}

static int copy_exec_vector(uint64_t list, char** out, int maximum,
                            char* strings, size_t capacity, size_t* used) {
    if (!list) return 0;
    for (int i = 0; i <= maximum; ++i) {
        uint64_t ptr;
        if (copy_from_user(&ptr, (void*)(list + (size_t)i * sizeof ptr), sizeof ptr))
            return ERR_FAULT;
        if (!ptr) return i;
        if (i == maximum || *used >= capacity) return ERR_INVAL;
        out[i] = strings + *used;
        for (;;) {
            char c;
            if (*used >= capacity) return ERR_INVAL;
            if (copy_from_user(&c, (void*)ptr++, 1)) return ERR_FAULT;
            strings[(*used)++] = c;
            if (!c) break;
        }
    }
    return ERR_INVAL;
}

static uint64_t exec_common(int_frame_t* frame, int with_args) {
    const char* path = (const char*)frame->rdi;
    char kernel_path[256], strings[2048];
    int path_error=copy_file_path_from_user(path, kernel_path, sizeof(kernel_path));
    if (path_error) return (uint64_t)(int64_t)path_error;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc || !proc->cr3) return (uint64_t)(int64_t)ERR_INVAL;
    if (proc->thread_count != 1) return (uint64_t)(int64_t)ERR_BUSY;
    char* argv[32], *envp[16];
    size_t bytes = 0;
    int argc = 0, envc = 0;
    if (with_args) {
        argc = copy_exec_vector(frame->rsi, argv, 32, strings, sizeof strings, &bytes);
        if (argc < 0) return (uint64_t)(int64_t)argc;
        envc = copy_exec_vector(frame->rdx, envp, 16, strings, sizeof strings, &bytes);
        if (envc < 0) return (uint64_t)(int64_t)envc;
    }
    if (!argc) { argv[0] = kernel_path; argc = 1; }
    int fd = vfs_open(kernel_path, 0);
    if (fd < 0) return (uint64_t)(int64_t)ERR_NOENT;
    uint64_t sz = (uint64_t)vfs_lseek(fd, 0, VFS_SEEK_END);
    vfs_lseek(fd, 0, VFS_SEEK_SET);
    if (sz == 0 || sz > 1024 * 1024) { vfs_close(fd); return (uint64_t)(int64_t)ERR_INVAL; }
    uint8_t* buf = (uint8_t*)kmalloc(sz);
    if (!buf) { vfs_close(fd); return (uint64_t)(int64_t)ERR_NOMEM; }
    int64_t total = 0;
    while ((uint64_t)total < sz) {
        int64_t r = vfs_read(fd, buf + total, sz - (uint64_t)total);
        if (r <= 0) break;
        total += r;
    }
    vfs_close(fd);
    if ((uint64_t)total < sz) { kfree(buf); return (uint64_t)(int64_t)ERR_IO; }
    process_t* image = kmalloc(sizeof(*image));
    uint64_t new_cr3 = pmm_alloc_page();
    if (!image || !new_cr3) {
        if (image) kfree(image);
        if (new_cr3) pmm_free_page(new_cr3);
        kfree(buf);
        return (uint64_t)(int64_t)ERR_NOMEM;
    }
    uint64_t old_cr3 = proc->cr3;
    uint64_t* old_pml4 = (uint64_t*)PHYS_TO_VIRT(old_cr3);
    uint64_t* new_pml4 = (uint64_t*)PHYS_TO_VIRT(new_cr3);
    kmemset(image, 0, sizeof(*image));
    kmemset(new_pml4, 0, PAGE_SIZE);
    for (int i = 256; i < 512; ++i) new_pml4[i] = old_pml4[i];
    image->cr3 = new_cr3;
    image->pid = proc->pid;
    process_image_start_t start;
    err_t e = process_prepare_image(image, buf, sz, argc, argv, envc, envp, &start);
    kfree(buf);
    if (e != ERR_OK) {
        vmm_free_user_pages(new_cr3);
        pmm_free_page(new_cr3);
        kfree(image);
        return (uint64_t)(int64_t)e;
    }
    /* Commit only after the complete replacement image is ready. */
    new_pml4[255] = (uint64_t)proc->pid;
    cpu_flags_t irq,vf;
    spinlock_acquire(&proc->vma_lock,&vf);
    spinlock_acquire(&proc->pt_lock,&irq);
    vma_t* old_vmas=proc->vmas;
    proc->vmas=NULL;
    proc->cr3 = new_cr3;
    proc->entry_point = image->entry_point;
    proc->user_stack_top = image->user_stack_top;
    proc->mmap_brk = image->mmap_brk;
    proc->user_code_start = image->user_code_start;
    proc->user_code_size = image->user_code_size;
    proc->interpreter_start=image->interpreter_start;
    proc->interpreter_size=image->interpreter_size;
    proc->stack_base=image->stack_base;
    proc->stack_limit=image->stack_limit;
    current_thread->cr3 = new_cr3;
    current_thread->user_stack_page = start.stack_page;
    asm volatile("mov %0, %%cr3" : : "r" (new_cr3) : "memory");
    spinlock_release(&proc->pt_lock,irq);
    spinlock_release(&proc->vma_lock,vf);
    kfree(image);
    old_pml4[255] = 0;
    vmm_free_user_pages(old_cr3);
    pmm_free_page(old_cr3);
    vma_free_list(old_vmas);
    cpu_flags_t sig_flags;
    spinlock_acquire(&proc->signal_lock, &sig_flags);
    for (int sig = 1; sig < NSIG; ++sig) {
        if (proc->signal_actions[sig].sa_handler != SIG_IGN)
            proc->signal_actions[sig] = (sigaction_t){0};
    }
    spinlock_release(&proc->signal_lock, sig_flags);

    /* Check for setuid bit on the executable (unless no_new_privs) */
    if (!proc->no_new_privs) {
        vfs_stat_t ex_st;
        if (vfs_stat(kernel_path, &ex_st) == 0) {
            if (ex_st.mode & S_ISUID) {
                proc->euid = ex_st.uid;
            }
        }
    }

    /* Only a successful exec consumes marked descriptors. The old image
     * and its descriptors remain intact on every earlier failure path. */
    vfs_close_on_exec();
    process_set_launch(proc,kernel_path,argc,argv);
    frame->rip = proc->entry_point;
    frame->rsp = start.rsp;
    frame->rdi = (uint64_t)argc;
    frame->rsi = start.argv;
    frame->rdx = start.envp;
    return 0;
}

static void discard_fork(process_t* child) {
    if (child->cr3) {
        ((uint64_t*)PHYS_TO_VIRT(child->cr3))[255] = 0;
        vmm_free_user_pages(child->cr3);
        pmm_free_page(child->cr3);
        child->cr3 = 0;
    }
    vma_cleanup(child);
    process_release_vfs_refs(child);
    net_ns_release(child->net_ns);
    process_reap(child);
}
static uint64_t sys_execve(int_frame_t* frame) { return exec_common(frame, 0); }
static uint64_t sys_execve_args(int_frame_t* frame) { return exec_common(frame, 1); }

static uint64_t fork_common(int_frame_t* frame, int new_group) {
    thread_t* parent = current_thread;
    process_t* pp = parent ? parent->proc : NULL;
    if (!pp) return (uint64_t)(int64_t)ERR_INVAL;
    if (new_group && pp->service_group) return (uint64_t)(int64_t)ERR_PERM;
    /* Fork limit check */
    if (pp->fork_limit >= 0 && pp->fork_count >= pp->fork_limit) {
        audit_log(AUDIT_FORK_DENIED, "fork limit exceeded");
        return (uint64_t)(int64_t)ERR_PERM;
    }
    process_t* (*create)(const char*, pid_t) =
        new_group ? process_create_service : process_create;
    process_t* cp = create(pp->name, pp->pid);
    if (!cp) {
        /* Idle usually reclaims retired threads. A continuously busy
         * parent can reach allocation pressure before idle runs. */
        sched_reap_zombies();
        cp = create(pp->name, pp->pid);
        if (!cp) return (uint64_t)(int64_t)ERR_NOMEM;
    }
    /* Inherit parent's network namespace */
    if (pp->net_ns && pp->net_ns != &init_net_ns) {
        net_ns_release(cp->net_ns); /* release default from process_create */
        cp->net_ns = pp->net_ns;
        net_ns_retain(cp->net_ns);
    }
    /* Keep VMA backing references before copying any shared leaf PTEs. */
    err_t copied = vma_duplicate(cp);
    if (copied == ERR_OK && pp->cr3 && cp->cr3)
        copied = vmm_duplicate_user_pages(cp->cr3, pp->cr3);
    if (copied != ERR_OK) {
        discard_fork(cp);
        return (uint64_t)(int64_t)copied;
    }
    cp->entry_point = pp->entry_point;
    cp->user_stack_top = pp->user_stack_top;
    cp->user_code_start = pp->user_code_start;
    cp->user_code_size = pp->user_code_size;
    cp->interpreter_start=pp->interpreter_start;
    cp->interpreter_size=pp->interpreter_size;
    cp->stack_base=pp->stack_base;
    cp->stack_limit=pp->stack_limit;
    cp->mmap_brk = pp->mmap_brk;
    thread_t* ct = thread_alloc();
    if (!ct) { sched_reap_zombies(); ct = thread_alloc(); }
    if (!ct) {
        discard_fork(cp);
        return (uint64_t)(int64_t)ERR_NOMEM;
    }
    uint64_t* sp = (uint64_t*)((uint8_t*)ct->kernel_stack + ct->kernel_stack_size);

    /* Build stack top-down: last pushes at lowest address = what switch_context pops first.
     * After switch_context pops 6 callee-saved regs + rets to fork_child_entry,
     * the SP lands on rax=0.  fork_child_entry then pops 15 GP regs (rax..r15),
     * addq $16 (skip vector+error_code), and iretq.
     *
     * Layout from ct->rsp (LOW) upward:
     *   rbp/rbx/r12-r15 = 0  (switch_context pops)
     *   fork_child_entry      (switch_context rets here)
     *   rax=0                 (fork_child_entry pops first)
     *   rbx..r15              (14 more GP regs)
     *   vector, error_code    (skipped by addq $16)
     *   rip, cs, rflags, rsp, ss  (iretq frame, HIGHEST)
     */

    /* 1. iretq frame (highest addresses) */
    *(--sp) = frame->ss;
    *(--sp) = frame->rsp;
    *(--sp) = frame->rflags;
    *(--sp) = frame->cs;
    *(--sp) = frame->rip;

    /* 2. vector + error_code (skipped by fork_child_entry addq $16) */
    *(--sp) = frame->error_code;
    *(--sp) = frame->vector;

    /* 3. GP registers (fork_child_entry pops rax first, then rbx..r15) */
    *(--sp) = frame->r15;
    *(--sp) = frame->r14;
    *(--sp) = frame->r13;
    *(--sp) = frame->r12;
    *(--sp) = frame->r11;
    *(--sp) = frame->r10;
    *(--sp) = frame->r9;
    *(--sp) = frame->r8;
    *(--sp) = frame->rbp;
    *(--sp) = frame->rdi;
    *(--sp) = frame->rsi;
    *(--sp) = frame->rdx;
    *(--sp) = frame->rcx;
    *(--sp) = frame->rbx;
    *(--sp) = 0; /* rax = 0 for child */

    /* 4. switch_context landing: return address + callee-save slots (lowest) */
    *(--sp) = (uint64_t)fork_child_entry;
    *(--sp) = 0; /* r15 for switch_context */
    *(--sp) = 0; /* r14 */
    *(--sp) = 0; /* r13 */
    *(--sp) = 0; /* r12 */
    *(--sp) = 0; /* rbx */
    *(--sp) = 0; /* rbp (closest to sp) */
    ct->id = __sync_fetch_and_add(&next_thread_id, 1);
    ct->rsp = (uint64_t)sp;
    ct->cr3 = cp->cr3;
    ct->state = THREAD_CREATED;
    ct->priority = parent->priority;
    ct->base_priority = parent->base_priority;
    ct->time_slice_remaining = 0;
    ct->proc = cp;
    kstrncpy(ct->name, pp->name, THREAD_NAME_MAX - 1);
    all_threads_add(ct);
    process_link_thread(cp, ct);
    __atomic_store_n(&cp->memory_ready,1,__ATOMIC_RELEASE);
    eventbus_publish(EV_PROCESS_CREATED, cp->pid, pp->pid, 0, 0);
    sched_add_thread(ct);
    pp->fork_count++;
    return cp->pid;
}

static uint64_t sys_sigreturn(int_frame_t* frame) {
    (void)frame;
    /* Restore user context from the sigframe on user stack.
     * rdi points to the sigframe_t pushed by signal delivery.
     * Copy the saved registers back into the interrupt frame.
     */
    sigframe_t sf;
    if (copy_from_user(&sf, (void*)frame->rdi, sizeof(sf)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    /* Only allow a return to ordinary userspace with safe privilege flags. */
    if (sf.cs != USER_CS || sf.ss != USER_DS ||
        !is_user_range_valid(sf.rip, 1) || !is_user_range_valid(sf.rsp, 1))
        return (uint64_t)(int64_t)ERR_INVAL;

    /* Restore all registers from the saved signal frame */
    frame->rax  = sf.rax;
    frame->rbx  = sf.rbx;
    frame->rcx  = sf.rcx;
    frame->rdx  = sf.rdx;
    frame->rsi  = sf.rsi;
    frame->rdi  = sf.rdi;
    frame->rbp  = sf.rbp;
    frame->r8   = sf.r8;
    frame->r9   = sf.r9;
    frame->r10  = sf.r10;
    frame->r11  = sf.r11;
    frame->r12  = sf.r12;
    frame->r13  = sf.r13;
    frame->r14  = sf.r14;
    frame->r15  = sf.r15;
    frame->rip  = sf.rip;
    frame->cs   = sf.cs;
    frame->rflags = (sf.rflags & 0x240CD5ULL) | 0x202ULL;
    frame->rsp  = sf.rsp;
    frame->ss   = sf.ss;

    /* We don't return to user via normal iretq here.
     * The frame is modified in place and the ISR's iretq will use it.
     */
    return 0;
}

static uint64_t sys_getcwd(int_frame_t* frame) {
    char* buf = (char*)frame->rdi;
    size_t size = frame->rsi;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc || !buf) return (uint64_t)(int64_t)ERR_INVAL;

    char cwd[256];
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    size_t len = kstrlen(proc->cwd) + 1;
    kmemcpy(cwd, proc->cwd, len);
    spinlock_release(&vfs_global_lock, irq);
    if (len > size) return (uint64_t)(int64_t)ERR_NOSPACE;
    if (copy_to_user(buf, cwd, len) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    return len;
}

static uint64_t sys_chdir(int_frame_t* frame) {
    char* path = (char*)frame->rdi;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc || !path) return (uint64_t)(int64_t)ERR_INVAL;

    char input[256], kpath[256];
    if (copy_path_from_user(path, input, sizeof(input)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    if (!input[0]) return (uint64_t)(int64_t)ERR_NOENT;
    /* Maintain an absolute logical cwd, including relative cd and dot
     * components. This also gives procfs a stable symlink target. */
    size_t used = 1;
    kpath[0] = '/';
    if (input[0] != '/') {
        cpu_flags_t cwd_irq;
        spinlock_acquire(&vfs_global_lock, &cwd_irq);
        used = kstrlen(proc->cwd);
        kmemcpy(kpath, proc->cwd, used);
        spinlock_release(&vfs_global_lock, cwd_irq);
    }
    if (vfs_strict_directory_checks()) {
        /* Use the same captured path and cwd for the permission walk and
         * logical cwd. Do not reread user memory after validating it. */
        char walked[512];
        const char* check = input;
        if (input[0] != '/') {
            size_t suffix = kstrlen(input);
            if (!used || used + 1 + suffix >= sizeof walked)
                return (uint64_t)(int64_t)ERR_NAMETOOLONG;
            kmemcpy(walked, kpath, used);
            size_t base = used;
            if (walked[base - 1] != '/') walked[base++] = '/';
            kmemcpy(walked + base, input, suffix + 1);
            check = walked;
        }
        vfs_node_t* dir = vfs_find(check);
        if (!dir) return (uint64_t)(int64_t)ERR_NOENT;
        if (vfs_directory_search(dir)) return (uint64_t)(int64_t)ERR_PERM;
    }
    for (const char* it = input; *it;) {
        while (*it == '/') ++it;
        const char* part = it;
        while (*it && *it != '/') ++it;
        size_t n = (size_t)(it - part);
        if (!n || (n == 1 && part[0] == '.')) continue;
        if (n == 2 && part[0] == '.' && part[1] == '.') {
            while (used > 1 && kpath[used - 1] != '/') --used;
            if (used > 1) --used;
            continue;
        }
        if (used + (used > 1) + n >= sizeof(kpath))
            return (uint64_t)(int64_t)ERR_NAMETOOLONG;
        if (used > 1) kpath[used++] = '/';
        kmemcpy(kpath + used, part, n);
        used += n;
    }
    kpath[used] = 0;

    /* Verify the path names a directory. */
    vfs_node_t* dir = vfs_find(kpath);
    if (!dir) return (uint64_t)(int64_t)ERR_NOENT;
    int search = vfs_directory_search(dir);
    if (search) return (uint64_t)(int64_t)search;
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    kstrncpy(proc->cwd, kpath, sizeof(proc->cwd) - 1);
    proc->cwd[sizeof(proc->cwd) - 1] = 0;
    spinlock_release(&vfs_global_lock, irq);
    return 0;
}

static uint64_t sys_dup2(int_frame_t* frame) {
    int target = (int)frame->rsi;
    if (target < 0) return (uint64_t)(int64_t)ERR_BADFD;
    return (uint64_t)(int64_t)vfs_dup_fd((int)frame->rdi, target, 0);
}

static uint64_t sys_clone(int_frame_t* frame) {
    thread_t* parent = current_thread;
    process_t* proc = parent ? parent->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;

    uint64_t flags = frame->rdi;
    uint64_t child_stack_user = frame->rsi;
    (void)flags;

    thread_t* ct = thread_alloc();
    if (!ct) return (uint64_t)(int64_t)ERR_NOMEM;
    uint64_t* sp = (uint64_t*)((uint8_t*)ct->kernel_stack + ct->kernel_stack_size);

    /* 1. iretq frame (highest addresses) */
    *(--sp) = frame->ss;
    *(--sp) = child_stack_user ? child_stack_user : frame->rsp;
    *(--sp) = frame->rflags;
    *(--sp) = frame->cs;
    *(--sp) = frame->rip;

    /* 2. vector + error_code (skipped by fork_child_entry addq $16) */
    *(--sp) = frame->error_code;
    *(--sp) = frame->vector;

    /* 3. GP registers (fork_child_entry pops rax first, then rbx..r15) */
    *(--sp) = frame->r15;
    *(--sp) = frame->r14;
    *(--sp) = frame->r13;
    *(--sp) = frame->r12;
    *(--sp) = frame->r11;
    *(--sp) = frame->r10;
    *(--sp) = frame->r9;
    *(--sp) = frame->r8;
    *(--sp) = frame->rbp;
    *(--sp) = frame->rdi;
    *(--sp) = frame->rsi;
    *(--sp) = frame->rdx;
    *(--sp) = frame->rcx;
    *(--sp) = frame->rbx;
    *(--sp) = 0; /* rax = 0 for child */

    /* 4. switch_context landing: return address + callee-save slots (lowest) */
    *(--sp) = (uint64_t)fork_child_entry;
    *(--sp) = 0; /* r15 for switch_context */
    *(--sp) = 0; /* r14 */
    *(--sp) = 0; /* r13 */
    *(--sp) = 0; /* r12 */
    *(--sp) = 0; /* rbx */
    *(--sp) = 0; /* rbp (closest to sp) */

    ct->id = __sync_fetch_and_add(&next_thread_id, 1);
    ct->rsp = (uint64_t)sp;
    ct->cr3 = proc->cr3; /* Same address space */
    ct->state = THREAD_CREATED;
    ct->priority = parent->priority;
    ct->base_priority = parent->base_priority;
    ct->time_slice_remaining = 0;
    ct->proc = proc;
    kstrncpy(ct->name, proc->name, THREAD_NAME_MAX - 1);
    all_threads_add(ct);
    process_link_thread(proc, ct);
    sched_add_thread(ct);

    return proc->pid; /* Parent returns child PID */
}

static uint64_t sys_fork(int_frame_t* frame) { return fork_common(frame, 0); }
static uint64_t sys_service_fork(int_frame_t* frame) { return fork_common(frame, 1); }

static uint64_t sys_service_group(int_frame_t* frame) {
    if (frame->rsi > OP_SERVICE_FORCE) return (uint64_t)(int64_t)ERR_INVAL;
    process_t* self = current_thread ? current_thread->proc : NULL;
    return (uint64_t)(int64_t)process_service_group(self, (pid_t)frame->rdi, (unsigned)frame->rsi);
}

static uint64_t sys_kill(int_frame_t* frame) {
    pid_t pid = (pid_t)frame->rdi;
    int sig = signal_from_user((int)frame->rsi);
    if (sig < 0 || sig >= NSIG) return (uint64_t)(int64_t)ERR_INVAL;
    process_t* self = current_thread ? current_thread->proc : NULL;
    process_t* p = process_find(pid);
    if (!p || p->exited) return (uint64_t)(int64_t)ERR_NOENT;
    /* A supervisor can request handled shutdown of its own same-user child.
     * Default/forced actions and unrelated targets still require CAP_KILL. */
    sighandler_t handler = p->signal_actions[sig].sa_handler;
    int child_term = self && sig == SIGTERM && p->ppid == self->pid &&
        p->euid == self->euid && handler && handler != SIG_DFL && handler != SIG_IGN;
    if (pid != (self ? self->pid : 0) && !child_term && !cap_check(CAP_KILL))
        return (uint64_t)(int64_t)ERR_PERM;
    if (sig) {
        signal_send(pid, sig);
        signal_process(p);
    }
    return 0;
}

static uint64_t sys_sigaction(int_frame_t* frame) {
    int sig = signal_from_user((int)frame->rdi);
    sigaction_t* new_act = (sigaction_t*)frame->rsi;
    sigaction_t* old_act = (sigaction_t*)frame->rdx;
    if (sig <= 0 || sig >= NSIG) return (uint64_t)(int64_t)ERR_INVAL;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;

    if (old_act) {
        sigaction_t old = proc->signal_actions[sig];
        if (copy_to_user(old_act, &old, sizeof(old)) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
    }
    if (new_act) {
        sigaction_t act;
        if (copy_from_user(&act, new_act, sizeof(act)) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
        proc->signal_actions[sig] = act;
    }
    return 0;
}

static uint64_t sys_service_sigmask(int_frame_t* frame) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (!self || frame->rdi > 2) return (uint64_t)(int64_t)ERR_INVAL;
    uint64_t user = 0;
    if (frame->rsi && copy_from_user(&user, (void*)frame->rsi, sizeof user))
        return (uint64_t)(int64_t)ERR_FAULT;
    uint64_t requested = service_signal_mask(user);
    if (user != service_signal_user_mask(requested)) return (uint64_t)(int64_t)ERR_INVAL;
    if (frame->rdx && (!is_user_range_valid(frame->rdx, sizeof user) ||
                       !is_user_memory_mapped(frame->rdx, sizeof user, 1)))
        return (uint64_t)(int64_t)ERR_FAULT;
    cpu_flags_t irq;
    spinlock_acquire(&self->signal_lock, &irq);
    uint64_t previous = service_signal_user_mask(self->blocked_signals);
    if (frame->rsi) {
        if (frame->rdi == 0) self->blocked_signals |= requested;
        else if (frame->rdi == 1) self->blocked_signals &= ~requested;
        else self->blocked_signals =
            (self->blocked_signals & ~service_signal_mask(~0ULL)) | requested;
    }
    spinlock_release(&self->signal_lock, irq);
    if (frame->rdx && copy_to_user((void*)frame->rdx, &previous, sizeof previous))
        return (uint64_t)(int64_t)ERR_FAULT;
    if (frame->rsi) {
        epoll_signal_source(&self->signal_lock);
        sched_wake_timed(&self->signal_lock);
    }
    /* Deliver custom unblocked signals at the normal syscall return. */
    return 0;
}

static uint64_t sys_signalfd(int_frame_t* frame) {
    uint64_t mask;
    if (copy_from_user(&mask, (void*)frame->rsi, sizeof mask))
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)kernel_signalfd((int)frame->rdi,mask,(int)frame->rdx);
}

static uint64_t sys_mq_open(int_frame_t* frame) {
    char name[33];
    mq_params_t attr;
    if (copy_path_from_user((void*)frame->rdi, name, sizeof name) != 0 ||
        (frame->r10 && copy_from_user(&attr, (void*)frame->r10, sizeof attr)))
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)kernel_mq_open(name, (int)frame->rsi, (uint32_t)frame->rdx,
                                            frame->r10 ? &attr : NULL);
}

static uint64_t sys_mq_unlink(int_frame_t* frame) {
    char name[33];
    if (copy_path_from_user((void*)frame->rdi, name, sizeof name) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)kernel_mq_unlink(name);
}

static uint64_t mq_send_common(int_frame_t* frame, uint64_t timeout) {
    uint8_t data[OP_MQ_MSG_MAX];
    if (frame->rdx > sizeof data || frame->r10 > 31) return (uint64_t)(int64_t)ERR_INVAL;
    if (frame->rdx && copy_from_user(data, (void*)frame->rsi, frame->rdx))
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)kernel_mq_send((int)frame->rdi, data, (unsigned)frame->rdx,
                                            (unsigned)frame->r10, timeout);
}

static uint64_t sys_mq_send(int_frame_t* frame) { return mq_send_common(frame, (uint64_t)-1); }
static uint64_t sys_mq_send_wait(int_frame_t* frame) {
    if (frame->r8 > OP_MQ_MAX_WAIT_MS) return (uint64_t)(int64_t)ERR_INVAL;
    return mq_send_common(frame, frame->r8);
}

static uint64_t mq_receive_common(int_frame_t* frame, uint64_t timeout) {
    uint8_t data[OP_MQ_MSG_MAX];
    unsigned size = frame->rdx > sizeof data ? sizeof data : (unsigned)frame->rdx;
    unsigned priority;
    if (!is_user_range_valid(frame->rsi, size) || !is_user_memory_mapped(frame->rsi, size, 1) ||
        (frame->r10 && (!is_user_range_valid(frame->r10, sizeof priority) ||
                        !is_user_memory_mapped(frame->r10, sizeof priority, 1))))
        return (uint64_t)(int64_t)ERR_FAULT;
    int ret = kernel_mq_receive((int)frame->rdi, data, size, &priority, timeout);
    if (ret >= 0 && ((ret && copy_to_user((void*)frame->rsi, data, (size_t)ret)) ||
                     (frame->r10 && copy_to_user((void*)frame->r10, &priority, sizeof priority))))
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_mq_receive(int_frame_t* frame) { return mq_receive_common(frame, (uint64_t)-1); }
static uint64_t sys_mq_receive_wait(int_frame_t* frame) {
    if (frame->r8 > OP_MQ_MAX_WAIT_MS) return (uint64_t)(int64_t)ERR_INVAL;
    return mq_receive_common(frame, frame->r8);
}
static uint64_t sys_mq_attr(int_frame_t* frame) {
    mq_params_t change, old;
    if ((!frame->rsi && !frame->rdx) ||
        (frame->rsi && copy_from_user(&change, (void*)frame->rsi, sizeof change)) ||
        (frame->rdx && (!is_user_range_valid(frame->rdx, sizeof old) ||
                        !is_user_memory_mapped(frame->rdx, sizeof old, 1))))
        return (uint64_t)(int64_t)ERR_FAULT;
    int ret = kernel_mq_attr((int)frame->rdi, frame->rsi ? &change : NULL, &old);
    if (!ret && frame->rdx && copy_to_user((void*)frame->rdx, &old, sizeof old))
        ret = ERR_FAULT;
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_mq_notify(int_frame_t* frame) {
    if (frame->rsi > 31) return (uint64_t)(int64_t)ERR_INVAL;
    return (uint64_t)(int64_t)kernel_mq_notify((int)frame->rdi, (int)frame->rsi);
}

static uint64_t sys_timerfd_create(int_frame_t* frame) {
    return (uint64_t)(int64_t)kernel_timerfd_create((int)frame->rdi, (int)frame->rsi);
}

static uint64_t sys_timerfd_settime(int_frame_t* frame) {
    if (frame->rsi) return (uint64_t)(int64_t)ERR_INVAL;
    timerfd_spec_t value, old;
    if (copy_from_user(&value, (void*)frame->rdx, sizeof value))
        return (uint64_t)(int64_t)ERR_FAULT;
    if (frame->r10 && (!is_user_range_valid(frame->r10, sizeof old) ||
                       !is_user_memory_mapped(frame->r10, sizeof old, 1)))
        return (uint64_t)(int64_t)ERR_FAULT;
    int ret = kernel_timerfd_control((int)frame->rdi, &value, frame->r10 ? &old : NULL);
    if (!ret && frame->r10 && copy_to_user((void*)frame->r10, &old, sizeof old))
        ret = ERR_FAULT;
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_timerfd_gettime(int_frame_t* frame) {
    timerfd_spec_t value;
    int ret = kernel_timerfd_control((int)frame->rdi, NULL, &value);
    if (!ret && copy_to_user((void*)frame->rsi, &value, sizeof value))
        ret = ERR_FAULT;
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_eventfd(int_frame_t* frame) {
    return (uint64_t)(int64_t)kernel_eventfd((unsigned)frame->rdi, (int)frame->rsi);
}

static uint64_t sys_child_event_next(int_frame_t* frame) {
    pid_t self = process_get_current_pid();
    if (self <= 0) return (uint64_t)(int64_t)ERR_PERM;
    struct child_event event;
    int ret = eventbus_child_next(self, frame->rdi, &event);
    if (ret > 0 && copy_to_user((void*)frame->rsi, &event, sizeof event))
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_system_exit_next(int_frame_t* frame) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (!self || self->pid != 1 || self->euid != 0)
        return (uint64_t)(int64_t)ERR_PERM;
    struct child_event event;
    int ret = eventbus_child_next(0, frame->rdi, &event);
    if (ret > 0 && copy_to_user((void*)frame->rsi, &event, sizeof event))
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_service_event_open(int_frame_t* frame) {
    return (uint64_t)(int64_t)kernel_service_event_open((unsigned)frame->rdi, (unsigned)frame->rsi);
}

static uint64_t sys_waitpid(int_frame_t* frame) {
    int64_t want = (int64_t)frame->rdi;
    int* status = (int*)frame->rsi;
    int options = (int)frame->rdx;
    pid_t self = process_get_current_pid();
    if ((want != -1 && want <= 0) || (options & ~(WNOHANG | WUNTRACED)))
        return (uint64_t)(int64_t)ERR_INVAL;
    if (!self) return (uint64_t)(int64_t)ERR_NOENT;
    for (;;) {
        int code, exited;
        int64_t child = process_wait_peek(self, (pid_t)want, options, &code, &exited);
        if (child < 0) return (uint64_t)child;
        if (child == 0) {
            if (options & WNOHANG) return 0;
            /* Recheck after a short scheduler sleep rather than risking a
             * lost wake between the table lookup and wait-queue enqueue. */
            thread_sleep(5);
            continue;
        }
        if (status && copy_to_user(status, &code, sizeof(code)))
            return (uint64_t)(int64_t)ERR_FAULT;
        if (!exited || process_reap_child(self, (pid_t)child) == ERR_OK)
            return (uint64_t)child;
        /* A concurrent waiter consumed this one. Rescan our own children. */
    }
}

static uint64_t sys_dir_name_at(int_frame_t* frame) {
    char name[OP_DIR_NAME_CAP];
    if (frame->rsi != (uint32_t)frame->rsi) return (uint64_t)(int64_t)ERR_INVAL;
    int ret = vfs_dir_name_at((int)frame->rdi, (uint32_t)frame->rsi, name);
    if (ret == 1 && copy_to_user((void*)frame->rdx, name, kstrlen(name) + 1))
        ret = ERR_FAULT;
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_getppid(int_frame_t* frame) {
    (void)frame;
    if (current_thread && current_thread->proc)
        return current_thread->proc->ppid;
    return 0;
}

static uint64_t sys_yield(int_frame_t* frame) {
    (void)frame;
    thread_yield();
    return 0;
}

static uint64_t sys_sleep(int_frame_t* frame) {
    uint64_t ms = frame->rdi;
    thread_sleep(ms);
    return 0;
}

static uint64_t sys_uptime(int_frame_t* frame) {
    (void)frame;
    uint64_t ticks = hal_timer_get_ticks();
    uint64_t hz = hal_timer_get_hz();
    return ticks * 1000 / hz;
}

static uint64_t sys_reboot(int_frame_t* frame) {
    (void)frame;
    if (!cap_check(CAP_SYS_BOOT)) return (uint64_t)(int64_t)ERR_PERM;
    audit_log(AUDIT_SENSITIVE_CALL, "reboot");
    return (int64_t)init_power_request(OP_POWER_REBOOT);
}

static uint64_t sys_init_power(int_frame_t* frame) {
    if (frame->rdi > OP_INIT_BOOT_READY) return (int64_t)ERR_INVAL;
    return (int64_t)init_power_control((unsigned)frame->rdi);
}

/* This interface is for the root updater, not a raw block device API.
 * Signature and repository policy are checked by the root client;
 * the kernel re-hashes the bytes and firmware authenticates the EFI image. */
static uint64_t sys_os_update_stage(int_frame_t* frame) {
    process_t* p = current_thread ? current_thread->proc : NULL;
    if (!p || p->uid || p->euid || !cap_check(CAP_OS_UPDATE))
        return (int64_t)ERR_PERM;
    const size_t len = (size_t)frame->rsi;
    if (!len || len > OP_UP_SLOT_MAX ||
        !is_user_range_valid(frame->rdi, len))
        return (int64_t)ERR_INVAL;
    uint8_t digest[32];
    if (copy_from_user(digest, (const void*)frame->r10, sizeof(digest)) != ERR_OK)
        return (int64_t)ERR_FAULT;
    audit_log(AUDIT_SENSITIVE_CALL, "os-update-stage");
    return (int64_t)boot_update_stage((const uint8_t*)frame->rdi, len, frame->rdx, digest);
}

static uint64_t sys_pwrdown(int_frame_t* frame) {
    (void)frame;
    if (!cap_check(CAP_SYS_BOOT)) return (uint64_t)(int64_t)ERR_PERM;
    audit_log(AUDIT_SENSITIVE_CALL, "poweroff");
    return (int64_t)init_power_request(OP_POWER_OFF);
}

static uint64_t sys_create(int_frame_t* frame) {
    const char* path = (const char*)frame->rdi;
    char kernel_path[256];
    int path_error=copy_file_path_from_user(path, kernel_path, sizeof(kernel_path));
    if (path_error) return (uint64_t)(int64_t)path_error;
    int r = vfs_create(kernel_path, 0);
    if (r < 0) return (uint64_t)(int64_t)ERR_IO;
    return (uint64_t)r;
}

static uint64_t sys_mkdir(int_frame_t* frame) {
    const char* path = (const char*)frame->rdi;
    char kernel_path[256];
    int path_error=copy_file_path_from_user(path, kernel_path, sizeof(kernel_path));
    if (path_error) return (uint64_t)(int64_t)path_error;
    int r = vfs_mkdir(kernel_path);
    if (r < 0) return (uint64_t)(int64_t)ERR_IO;
    return 0;
}

static uint64_t sys_unlink(int_frame_t* frame) {
    char path[256];
    int path_error=copy_file_path_from_user((const char*)frame->rdi, path, sizeof path);
    if (path_error) return (uint64_t)(int64_t)path_error;
    if (path[0] != '/' || !path[1]) return (uint64_t)(int64_t)ERR_INVAL;
    return (uint64_t)(int64_t)vfs_unlink(path);
}

static uint64_t sys_pipe(int_frame_t* frame) {
    int* fds = (int*)frame->rdi;
    int kfds[2];
    if (pipe_create(kfds) != 0)
        return (uint64_t)(int64_t)ERR_IO;
    if (copy_to_user(fds, kfds, sizeof(kfds)) != 0) {
        vfs_close(kfds[0]);
        vfs_close(kfds[1]);
        return (uint64_t)(int64_t)ERR_FAULT;
    }
    return 0;
}

static uint64_t sys_stat(int_frame_t* frame) {
    const char* path = (const char*)frame->rdi;
    vfs_stat_t* st = (vfs_stat_t*)frame->rsi;
    char kernel_path[256];
    int path_error=copy_file_path_from_user(path, kernel_path, sizeof(kernel_path));
    if (path_error) return (uint64_t)(int64_t)path_error;
    vfs_stat_t kst;
    if (vfs_stat(kernel_path, &kst) != 0)
        return (uint64_t)(int64_t)ERR_NOENT;
    if (st && copy_to_user(st, &kst, sizeof(kst)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    return 0;
}

static uint64_t sys_lseek(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    int64_t offset = (int64_t)frame->rsi;
    int whence = (int)frame->rdx;
    int64_t ret = vfs_lseek(fd, offset, whence);
    if (ret < 0) return (uint64_t)(int64_t)ERR_INVAL;
    return (uint64_t)ret;
}

static uint64_t sys_mmap(int_frame_t* frame) {
    uint64_t addr    = frame->rdi;
    size_t   len     = frame->rsi;
    int      prot    = (int)frame->rdx;
    int      flags   = (int)frame->r10;
    int      fd      = (int)frame->r8;
    uint64_t offset  = frame->r9;

    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;

    if (!len || len>USER_VIRT_END-USER_VIRT_START || (frame->rdx&~7ULL))
        return (uint64_t)(int64_t)ERR_INVAL;
    size_t page_len=(len+PAGE_SIZE-1)&PAGE_MASK;

    int is_anon = (flags & 0x20) != 0; /* MAP_ANONYMOUS */
    vfs_node_t* node __attribute__((cleanup(drop_fd_node)))=NULL;
    int shared_anon=is_anon && (flags&0x01);
    if (shared_anon) {
        if (page_len>OP_SYSV_SHM_LIMIT) return (uint64_t)(int64_t)ERR_INVAL;
        node=shm_create_anonymous(page_len);
        if (!node) return (uint64_t)(int64_t)ERR_NOMEM;
        offset=0;
    }

    if (!is_anon) {
        if (fd<0 || fd>=MAX_FDS) return (uint64_t)(int64_t)ERR_BADFD;
        cpu_flags_t flags_fd;
        spinlock_acquire(&vfs_global_lock,&flags_fd);
        const vfs_fd_t* slot=&vfs_get_fd_table()[fd];
        node=slot->used?slot->node:NULL;
        if (node) __sync_fetch_and_add(&node->refcount,1);
        int acc_mode=slot->flags&3;
        spinlock_release(&vfs_global_lock,flags_fd);
        if (!node) return (uint64_t)(int64_t)ERR_BADFD;
        if (!node->fs || !node->fs->mappable || (node->flags&OP_FILE_DIRECTORY))
            return (uint64_t)(int64_t)ERR_INVAL;
        /* Must be open for reading */
        if (acc_mode == 1) return (uint64_t)(int64_t)ERR_PERM; /* O_WRONLY */
        /* MAP_SHARED + PROT_WRITE needs write permission */
        if ((flags&0x01) && acc_mode!=O_RDWR) {
            if (prot&0x02) return (uint64_t)(int64_t)ERR_PERM;
            flags|=VMA_NO_MAYWRITE;
        } /* not O_RDWR */
        /* Offset must be page-aligned */
        if (offset & 0xFFF) return (uint64_t)(int64_t)ERR_INVAL;
        /* Must have read op */
        if (!node->fs || !node->fs->ops || !node->fs->ops->read)
            return (uint64_t)(int64_t)ERR_PERM;
        /* For MAP_SHARED+PROT_WRITE, need write op */
        if ((flags & 0x01) && (prot & 0x02) &&
            (!node->fs->ops->write))
            return (uint64_t)(int64_t)ERR_PERM;
    }

    uint64_t vaddr;
    vma_t* v = NULL;
    if (flags & 0x10) { /* MAP_FIXED */
        if (addr & 0xFFF) return (uint64_t)(int64_t)ERR_INVAL;
        if (!is_user_range_valid(addr,page_len))
            return (uint64_t)(int64_t)ERR_INVAL;
        /* Atomically replace VMAs (remove + add under single vma_lock) */
        v = vma_replace(proc, addr, page_len, prot, flags, node, offset);
        if (!v) return (uint64_t)(int64_t)ERR_NOMEM;
        vaddr = addr;
        /* Unmap any remaining direct user page mappings. */
        cpu_flags_t freeze;
        spinlock_acquire(&proc->pt_lock,&freeze);
        for (uint64_t p = addr; p < addr + page_len; p += PAGE_SIZE) {
            page_entry_t* pte = vmm_walk_pagetable(proc->cr3, p);
            if (pte && (*pte&PAGE_PRESENT) && (*pte&(PAGE_USER|PAGE_PROT_NONE))) {
                uint64_t phys=*pte&PAGE_PHYS_MASK;
                if (!(*pte & PAGE_FILE_OWNED)) pmm_free_page(phys);
                vmm_unmap_page(proc->cr3, p);
            }
        }
        spinlock_release(&proc->pt_lock,freeze);
    } else {
        v=vma_reserve(proc,0,page_len,prot,flags,node,offset);
        if (!v) return (uint64_t)(int64_t)ERR_NOMEM;
        vaddr=v->start;
    }

    if (is_anon && !shared_anon) {
        /* Private anonymous mappings allocate their own pages. Shared
         * anonymous VMAs fault into their reference-counted backing. */
        uint64_t pgfl=prot?PAGE_USER:PAGE_PROT_NONE;
        if (prot&2) pgfl|=PAGE_WRITE;
        if (!(prot&4)) pgfl|=PAGE_NX;
        {
            cpu_flags_t _ptf_mmap;
            spinlock_acquire(&proc->pt_lock, &_ptf_mmap);
            for (uint64_t p = vaddr; p < vaddr + page_len; p += PAGE_SIZE) {
                page_entry_t* pte = vmm_walk_pagetable(proc->cr3, p);
                if (pte && (*pte & PAGE_PRESENT)) continue;
                uint64_t phys = pmm_alloc_page();
                if (!phys) {
                    spinlock_release(&proc->pt_lock, _ptf_mmap);
                    return (uint64_t)(int64_t)ERR_NOMEM;
                }
                kmemset((void*)PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
                vmm_map_page(proc->cr3, p, phys, pgfl);
            }
            spinlock_release(&proc->pt_lock, _ptf_mmap);
        }
    }
    /* File-backed: demand-paged via page fault handler */

    return vaddr;
}

static uint64_t sys_munmap(int_frame_t* frame) {
    uint64_t addr = frame->rdi;
    size_t   len  = frame->rsi;
    if (!len || len>USER_VIRT_END-USER_VIRT_START || (addr&(PAGE_SIZE-1)) ||
        !is_user_range_valid(addr,(len+PAGE_SIZE-1)&PAGE_MASK))
        return (uint64_t)(int64_t)ERR_INVAL;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;
    return (uint64_t)(int64_t)vma_remove(proc, addr, len);
}

static uint64_t sys_mprotect(int_frame_t* frame) {
    uint64_t addr=frame->rdi;
    size_t len=frame->rsi;
    int prot=(int)frame->rdx;
    if (!len || len>USER_VIRT_END-USER_VIRT_START || (addr&(PAGE_SIZE-1)) || (frame->rdx&~7ULL))
        return (uint64_t)(int64_t)ERR_INVAL;
    size_t span=(len+PAGE_SIZE-1)&PAGE_MASK;
    if (!is_user_range_valid(addr,span)) return (uint64_t)(int64_t)ERR_INVAL;
    process_t* proc=current_thread?current_thread->proc:NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;
    return (uint64_t)(int64_t)vma_protect(proc,addr,addr+span,prot);
}

static uint64_t sys_ioctl(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    uint64_t request = frame->rsi;
    void* argp = (void*)frame->rdx;

    /* Try socket ioctl first */
    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (s) {
        if (request!=FIONBIO) return (uint64_t)(int64_t)ERR_NOSYS;
        int nonblock;
        if (copy_from_user(&nonblock,argp,sizeof nonblock))
            return (uint64_t)(int64_t)ERR_FAULT;
        sock_set_nonblocking(s,nonblock);
        return 0;
    }

    int ret = vfs_ioctl(fd, request, argp);
    if (ret < 0) return (uint64_t)(int64_t)ERR_INVAL;
    return 0;
}

static uint64_t sys_setpgid(int_frame_t* frame) {
    pid_t pid = (pid_t)frame->rdi;
    pid_t pgid = (pid_t)frame->rsi;
    process_t* proc;
    if (pid == 0) {
        proc = current_thread ? current_thread->proc : NULL;
    } else {
        proc = process_find(pid);
    }
    if (!proc) return (uint64_t)(int64_t)ERR_NOENT;
    /* Only allow setting pgid on own process or child */
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (proc != self && proc->ppid != (self ? self->pid : 0))
        return (uint64_t)(int64_t)ERR_PERM;
    if (pgid == 0)
        pgid = proc->pid;
    if (proc->service_group && pgid != proc->service_group)
        return (uint64_t)(int64_t)ERR_PERM;
    proc->pgid = pgid;
    return 0;
}

static uint64_t sys_getpgid(int_frame_t* frame) {
    pid_t pid = (pid_t)frame->rdi;
    process_t* proc;
    if (pid == 0) {
        proc = current_thread ? current_thread->proc : NULL;
    } else {
        proc = process_find(pid);
    }
    if (!proc) return (uint64_t)(int64_t)ERR_NOENT;
    return (uint64_t)proc->pgid;
}

static uint64_t sys_pty_pair(int_frame_t* frame) {
    int* fds = (int*)frame->rdi;
    int kfds[2];
    if (pty_pair_create(kfds) != 0)
        return (uint64_t)(int64_t)ERR_IO;
    if (copy_to_user(fds, kfds, sizeof(kfds)) != 0) {
        vfs_close(kfds[0]);
        vfs_close(kfds[1]);
        return (uint64_t)(int64_t)ERR_FAULT;
    }
    return 0;
}

/* Socket syscalls */

/* Translate user-space AF_* to kernel AF_* */
static int af_from_user(int user_af) {
    switch (user_af) {
    case 1:  return AF_UNIX;   /* user AF_UNIX → kernel AF_UNIX (1) */
    case 2:  return AF_INET;   /* user AF_INET → kernel AF_INET (4) */
    case 10: return AF_INET6;  /* user AF_INET6 → kernel AF_INET6 (6) */
    default: return AF_UNSPEC;
    }
}

static uint64_t sys_socket(int_frame_t* frame) {
    int user_af  = (int)frame->rdi;
    int type     = (int)frame->rsi;
    int protocol = (int)frame->rdx;
    int af = af_from_user(user_af);
    if (af == AF_UNSPEC) return (uint64_t)(int64_t)ERR_INVAL;

    socket_t* s = socket_alloc(af, type, protocol);
    if (!s) return (uint64_t)(int64_t)ERR_NOMEM;

    int fd = sock_register(s);
    if (fd < 0) { socket_release(s); return (uint64_t)(int64_t)ERR_NOSPACE; }

    KDEBUG("[SYSCALL] socket(af=%d type=%d proto=%d) → fd=%d\n", user_af, type, protocol, fd);
    return (uint64_t)fd;
}

static uint64_t sys_bind(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    const sockaddr_t* user_addr = (const sockaddr_t*)frame->rsi;
    socklen_t addrlen = (socklen_t)frame->rdx;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    /* Copy sockaddr from user space */
    uint8_t kaddr_buf[SOCKADDR_MAX];
    sockaddr_t* kaddr = (sockaddr_t*)kaddr_buf;
    if (addrlen > SOCKADDR_MAX) addrlen = SOCKADDR_MAX;
    if (addrlen < sizeof(uint16_t)) return (uint64_t)(int64_t)ERR_INVAL;
    if (copy_from_user(kaddr, user_addr, addrlen) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    int e = sock_bind(s, kaddr, addrlen);
    KDEBUG("[SYSCALL] bind(fd=%d) → %d\n", fd, e);
    return (uint64_t)(int64_t)e;
}

static uint64_t sys_connect(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    const sockaddr_t* user_addr = (const sockaddr_t*)frame->rsi;
    socklen_t addrlen = (socklen_t)frame->rdx;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    uint8_t kaddr_buf[SOCKADDR_MAX];
    sockaddr_t* kaddr = (sockaddr_t*)kaddr_buf;
    if (addrlen > SOCKADDR_MAX) addrlen = SOCKADDR_MAX;
    if (addrlen < sizeof(uint16_t)) return (uint64_t)(int64_t)ERR_INVAL;
    if (copy_from_user(kaddr, user_addr, addrlen) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    KDEBUG("[SYSCALL] connect(fd=%d)\n", fd);
    int e = sock_connect(s, kaddr, addrlen);
    KDEBUG("[SYSCALL] connect → %d\n", e);
    return (uint64_t)(int64_t)e;
}

static uint64_t sys_listen(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    int backlog = (int)frame->rsi;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    int e = sock_listen(s, backlog);
    kprintf("[SYSCALL] listen(fd=%d backlog=%d) → %d\n", fd, backlog, e);
    return (uint64_t)(int64_t)e;
}

static uint64_t sys_accept(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    sockaddr_t* user_addr = (sockaddr_t*)frame->rsi;
    socklen_t* user_addrlen = (socklen_t*)frame->rdx;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    socklen_t addrlen = SOCKADDR_MAX;
    uint8_t kaddr_buf[SOCKADDR_MAX];
    sockaddr_t* kaddr = (sockaddr_t*)kaddr_buf;

    kprintf("[SYSCALL] accept(fd=%d)\n", fd);
    socket_t* client = sock_accept(s, kaddr, &addrlen);
    if (!client) return (uint64_t)(int64_t)ERR_AGAIN;

    int client_fd = sock_register(client);
    if (client_fd < 0) { socket_release(client); return (uint64_t)(int64_t)ERR_NOSPACE; }

    kprintf("[SYSCALL] accept → client_fd=%d\n", client_fd);

    /* Copy peer address back to user */
    if (user_addr && user_addrlen) {
        socklen_t user_len;
        if (copy_from_user(&user_len, user_addrlen, sizeof(user_len)) != 0) {
            sock_unregister(client_fd);
            return (uint64_t)(int64_t)ERR_FAULT;
        }
        socklen_t copy_len = addrlen < user_len ? addrlen : user_len;
        if (copy_to_user(user_addr, kaddr, copy_len) != 0) {
            sock_unregister(client_fd);
            return (uint64_t)(int64_t)ERR_FAULT;
        }
        if (copy_to_user(user_addrlen, &addrlen, sizeof(addrlen)) != 0) {
            sock_unregister(client_fd);
            return (uint64_t)(int64_t)ERR_FAULT;
        }
    }

    return (uint64_t)client_fd;
}

static uint64_t sys_send(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    const uint8_t* buf = (const uint8_t*)frame->rsi;
    uint32_t len = (uint32_t)frame->rdx;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    uint8_t kbuf[2048];
    if (len > sizeof(kbuf)) len = sizeof(kbuf);
    if (copy_from_user(kbuf, buf, len) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    int ret = sock_send(s, kbuf, len);
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_recv(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    uint8_t* buf = (uint8_t*)frame->rsi;
    uint32_t size = (uint32_t)frame->rdx;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    uint8_t kbuf[2048];
    if (size > sizeof(kbuf)) size = sizeof(kbuf);

    int ret = sock_recv(s, kbuf, size);
    if (ret > 0) {
        if (copy_to_user(buf, kbuf, (uint32_t)ret) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
    }
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_sendto(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    const uint8_t* buf = (const uint8_t*)frame->rsi;
    uint32_t len = (uint32_t)frame->rdx;
    (void)frame->r10; /* flags */
    const sockaddr_t* user_dst = (const sockaddr_t*)frame->r8;
    socklen_t addrlen = (socklen_t)frame->r9;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    uint8_t kbuf[2048];
    if (len > sizeof(kbuf)) len = sizeof(kbuf);
    if (copy_from_user(kbuf, buf, len) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    uint8_t kaddr_buf[SOCKADDR_MAX];
    sockaddr_t* kaddr = (sockaddr_t*)kaddr_buf;
    if (addrlen > SOCKADDR_MAX) addrlen = SOCKADDR_MAX;
    if (addrlen < sizeof(uint16_t)) return (uint64_t)(int64_t)ERR_INVAL;
    if (copy_from_user(kaddr, user_dst, addrlen) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    int ret = sock_sendto(s, kbuf, len, kaddr, addrlen);
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_recvfrom(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    uint8_t* buf = (uint8_t*)frame->rsi;
    uint32_t size = (uint32_t)frame->rdx;
    (void)frame->r10; /* flags */
    sockaddr_t* user_src = (sockaddr_t*)frame->r8;
    socklen_t* user_addrlen = (socklen_t*)frame->r9;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    uint8_t kbuf[2048];
    if (size > sizeof(kbuf)) size = sizeof(kbuf);

    socklen_t addrlen = SOCKADDR_MAX;
    uint8_t kaddr_buf[SOCKADDR_MAX];
    sockaddr_t* kaddr = (sockaddr_t*)kaddr_buf;

    int ret = sock_recvfrom(s, kbuf, size, kaddr, &addrlen);
    if (ret > 0) {
        if (copy_to_user(buf, kbuf, (uint32_t)ret) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;

        if (user_src && user_addrlen) {
            socklen_t user_len;
            if (copy_from_user(&user_len, user_addrlen, sizeof(user_len)) != 0)
                return (uint64_t)(int64_t)ERR_FAULT;
            socklen_t copy_len = addrlen < user_len ? addrlen : user_len;
            if (copy_to_user(user_src, kaddr, copy_len) != 0)
                return (uint64_t)(int64_t)ERR_FAULT;
            if (copy_to_user(user_addrlen, &addrlen, sizeof(addrlen)) != 0)
                return (uint64_t)(int64_t)ERR_FAULT;
        }
    }
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_setsockopt(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    int level = (int)frame->rsi;
    int optname = (int)frame->rdx;
    const void* optval = (const void*)frame->r10;
    socklen_t optlen = (socklen_t)frame->r8;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    uint8_t koptval[128];
    if (optlen > sizeof(koptval)) optlen = sizeof(koptval);
    if (optval && copy_from_user(koptval, optval, optlen) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    int ret = sock_setsockopt(s, level, optname, koptval, optlen);
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_getsockopt(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    int level = (int)frame->rsi;
    int optname = (int)frame->rdx;
    void* optval = (void*)frame->r10;
    socklen_t* user_optlen = (socklen_t*)frame->r8;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    socklen_t optlen = 0;
    if (user_optlen && copy_from_user(&optlen, user_optlen, sizeof(optlen)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    uint8_t koptval[128];
    if (optlen > sizeof(koptval)) optlen = sizeof(koptval);

    int ret = sock_getsockopt(s, level, optname, koptval, &optlen);
    if (ret < 0) return (uint64_t)(int64_t)ret;

    if (optval && optlen > 0 && copy_to_user(optval, koptval, optlen) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    if (user_optlen && copy_to_user(user_optlen, &optlen, sizeof(optlen)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_getsockname(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    sockaddr_t* user_addr = (sockaddr_t*)frame->rsi;
    socklen_t* user_len = (socklen_t*)frame->rdx;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    socklen_t len = SOCKADDR_MAX;
    uint8_t kaddr_buf[SOCKADDR_MAX];
    sockaddr_t* kaddr = (sockaddr_t*)kaddr_buf;

    int ret = sock_getsockname(s, kaddr, &len);
    if (ret < 0) return (uint64_t)(int64_t)ret;

    if (user_addr && user_len) {
        socklen_t user_len_val;
        if (copy_from_user(&user_len_val, user_len, sizeof(user_len_val)) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
        socklen_t copy_len = len < user_len_val ? len : user_len_val;
        if (copy_to_user(user_addr, kaddr, copy_len) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
        if (copy_to_user(user_len, &len, sizeof(len)) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
    }
    return 0;
}

static uint64_t sys_getpeername(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    sockaddr_t* user_addr = (sockaddr_t*)frame->rsi;
    socklen_t* user_len = (socklen_t*)frame->rdx;

    vfs_node_t* socket_node __attribute__((cleanup(drop_fd_node)))=NULL;
    socket_t* s=sock_lookup_hold(fd,&socket_node);
    if (!s) return (uint64_t)(int64_t)ERR_BADFD;

    socklen_t len = SOCKADDR_MAX;
    uint8_t kaddr_buf[SOCKADDR_MAX];
    sockaddr_t* kaddr = (sockaddr_t*)kaddr_buf;

    int ret = sock_getpeername(s, kaddr, &len);
    if (ret < 0) return (uint64_t)(int64_t)ret;

    if (user_addr && user_len) {
        socklen_t user_len_val;
        if (copy_from_user(&user_len_val, user_len, sizeof(user_len_val)) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
        socklen_t copy_len = len < user_len_val ? len : user_len_val;
        if (copy_to_user(user_addr, kaddr, copy_len) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
        if (copy_to_user(user_len, &len, sizeof(len)) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
    }
    return 0;
}

/* POSIX pollfd structure (userspace-visible layout) */
struct pollfd {
    int fd;
    short events;
    short revents;
};

static int poll_interrupted(void) {
    process_t* p = current_thread ? current_thread->proc : NULL;
    if (!p) return 0;
    if (process_service_forced(p)) return 1;
    cpu_flags_t irq;
    spinlock_acquire(&p->signal_lock, &irq);
    uint64_t pending = p->pending_signals & ~p->blocked_signals;
    int interrupted = 0;
    for (int sig = 1; sig < NSIG; ++sig) {
        if ((pending & (1ULL << sig)) && p->signal_actions[sig].sa_handler != SIG_IGN) {
            interrupted = 1;
            break;
        }
    }
    spinlock_release(&p->signal_lock, irq);
    return interrupted;
}

static uint64_t sys_poll(int_frame_t* frame) {
    struct pollfd* user_fds = (struct pollfd*)frame->rdi;
    if (frame->rsi > 64) return (uint64_t)(int64_t)ERR_INVAL;
    const unsigned nfds = (unsigned)frame->rsi;
    const int timeout_ms = (int)frame->rdx;
    struct pollfd kfds[64];
    if (nfds && copy_from_user(kfds, user_fds, nfds * sizeof(*kfds)))
        return (uint64_t)(int64_t)ERR_FAULT;

    const int use_hpet = hpet_present;
    const uint64_t units = use_hpet ? 1000000ULL : (tsc_khz ? tsc_khz : 1000000ULL);
    const uint64_t start = use_hpet ? hpet_ns() : rdtsc();
    const uint64_t budget = timeout_ms > 0 ? (uint64_t)timeout_ms * units : 0;
    for (;;) {
        int ready = 0;
        for (unsigned i = 0; i < nfds; ++i) {
            int event = 0;
            int fd = kfds[i].fd;
            if (fd >= 0) {
                int interest = (kfds[i].events & (POLLIN | POLLOUT)) | POLLERR | POLLHUP;
                vfs_poll(fd,interest,&event);
                event &= interest | POLLNVAL;
            }
            /* The ABI is a short; backend poll takes an int*. */
            kfds[i].revents = (short)event;
            if (event) ++ready;
        }
        uint64_t now = use_hpet ? hpet_ns() : rdtsc();
        uint64_t elapsed = now - start;
        if (ready || !timeout_ms || (timeout_ms > 0 && elapsed >= budget)) {
            if (nfds && copy_to_user(user_fds, kfds, nfds * sizeof(*kfds)))
                return (uint64_t)(int64_t)ERR_FAULT;
            return (uint64_t)ready;
        }
        if (poll_interrupted()) return (uint64_t)(int64_t)ERR_INTR;
        uint64_t nap = 10;
        if (timeout_ms > 0) {
            uint64_t left = (budget - elapsed + units - 1) / units;
            if (left < nap) nap = left;
        }
        thread_sleep(nap);
    }
}

static uint64_t sys_clock_gettime(int_frame_t* frame) {
    int clk_id = (int)frame->rdi;
    struct {
        int64_t tv_sec;
        int64_t tv_nsec;
    } ts;
    if (clk_id == 2) {
        uint64_t now;
        int rc = platform_rtc_epoch(&now);
        if (rc) return (uint64_t)(int64_t)rc;
        ts.tv_sec = (int64_t)now;
        ts.tv_nsec = 0;
    } else if (clk_id == 0) {
        uint64_t now = ntp_get_time();
        if (now == 0) return (uint64_t)(int64_t)ERR_NOSYS;
        ts.tv_sec = (int64_t)now;
        ts.tv_nsec = (int64_t)(hal_timer_get_ns() % 1000000000ULL);
    } else {
        uint64_t ns = hpet_present ? hpet_ns() : hal_timer_get_ns();
        ts.tv_sec = (int64_t)(ns / 1000000000ULL);
        ts.tv_nsec = (int64_t)(ns % 1000000000ULL);
    }

    if (copy_to_user((void*)frame->rsi, &ts, sizeof(ts)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    return 0;
}

static uint64_t sys_fcntl(int_frame_t* frame) {
    int fd=(int)frame->rdi, cmd=(int)frame->rsi;
    /* A socket's status flags belong to its shared open object, not the
     * descriptor slot. FIONBIO and duplicated fds see the same value. */
    if (cmd==F_GETFL || cmd==F_SETFL) {
        vfs_node_t* node __attribute__((cleanup(drop_fd_node)))=NULL;
        socket_t* s=sock_lookup_hold(fd,&node);
        if (s) {
            if (cmd==F_GETFL) return O_RDWR|(sock_is_nonblocking(s)?O_NONBLOCK:0);
            sock_set_nonblocking(s,(frame->rdx&O_NONBLOCK)!=0);
            return 0;
        }
    }
    return (uint64_t)(int64_t)vfs_fcntl_fd(fd,cmd,(long)frame->rdx);
}

static uint64_t sys_capget(int_frame_t* frame) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (!self) return (uint64_t)(int64_t)ERR_INVAL;
    pid_t pid = (pid_t)frame->rdi;
    uint64_t* user_caps = (uint64_t*)frame->rsi;
    process_t* p = (pid == 0 || pid == self->pid) ? self : process_find(pid);
    if (!p) return (uint64_t)(int64_t)ERR_NOENT;
    if (user_caps) {
            if (!is_user_range_valid((uint64_t)user_caps, sizeof(uint64_t)))
            return (uint64_t)(int64_t)ERR_FAULT;
        smap_disable();
        *user_caps = p->caps;
        smap_enable();
    }
    return 0;
}

static uint64_t sys_capset(int_frame_t* frame) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (!self) return (uint64_t)(int64_t)ERR_INVAL;
    uint64_t caps = frame->rdi;
    /* Can only drop capabilities, not add them */
    self->caps &= caps;
    return 0;
}

static uint64_t sys_audit_read(int_frame_t* frame) {
    audit_entry_t* user_buf = (audit_entry_t*)frame->rdi;
    size_t count = (size_t)frame->rsi;
    if (!count) return 0;
    if (!is_user_range_valid((uint64_t)user_buf, count * sizeof(audit_entry_t)))
        return (uint64_t)(int64_t)ERR_FAULT;
    if (count > (AUDIT_BUFFER_SIZE / 4))
        count = (AUDIT_BUFFER_SIZE / 4);
    size_t n = 0;
    audit_entry_t tmp;
    for (size_t i = 0; i < count; i++) {
        if (audit_read_next(&tmp) != ERR_OK)
            break;
        smap_disable();
        kmemcpy(&user_buf[i], &tmp, sizeof(audit_entry_t));
        smap_enable();
        n++;
    }
    return n;
}

/* ── UID/GID syscalls ── */
static uint64_t sys_getuid(int_frame_t* frame) {
    (void)frame;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return 0;
    return proc->uid;
}

static uint64_t sys_geteuid(int_frame_t* frame) {
    (void)frame;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return 0;
    return proc->euid;
}

static uint64_t sys_getgid(int_frame_t* frame) {
    (void)frame;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return 0;
    return proc->gid;
}

static uint64_t sys_getegid(int_frame_t* frame) {
    (void)frame;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return 0;
    return proc->egid;
}

static uint64_t sys_setuid(int_frame_t* frame) {
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;
    uid_t uid = (uid_t)frame->rdi;
    /* Only root can set arbitrary uid; non-root can set to euid/ruid */
    if (proc->uid != 0 && uid != proc->uid && uid != proc->euid)
        return (uint64_t)(int64_t)ERR_PERM;
    if (!cap_check(CAP_SYS_SETUID)) return (uint64_t)(int64_t)ERR_PERM;
    proc->uid = proc->euid = uid;
    return 0;
}

static uint64_t sys_setgid(int_frame_t* frame) {
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;
    gid_t gid = (gid_t)frame->rdi;
    if (proc->gid != 0 && gid != proc->gid && gid != proc->egid)
        return (uint64_t)(int64_t)ERR_PERM;
    if (!cap_check(CAP_SYS_SETUID)) return (uint64_t)(int64_t)ERR_PERM;
    proc->gid = proc->egid = gid;
    return 0;
}

/* ── getrandom ── */
static uint64_t sys_getrandom(int_frame_t* frame) {
    void* buf = (void*)frame->rdi;
    size_t count = (size_t)frame->rsi;
    unsigned int flags = (unsigned int)frame->rdx;
    (void)flags;
    if (!count) return 0;
    if (check_user_write(buf, count))
        return (uint64_t)(int64_t)ERR_FAULT;
    /* Use the checked copy path, including SMAP and write protection. */
    uint8_t tmp[64];
    size_t written = 0;
    while (written < count) {
        size_t chunk = count - written;
        if (chunk > sizeof(tmp)) chunk = sizeof(tmp);
        random_get_bytes(tmp, chunk);
        if (copy_to_user((uint8_t*)buf + written, tmp, chunk)) {
            kmemset(tmp, 0, sizeof tmp);
            return written ? written : (uint64_t)(int64_t)ERR_FAULT;
        }
        written += chunk;
    }
    kmemset(tmp, 0, sizeof tmp);
    return written;
}

/* ── Set syscall filter ── */
static uint64_t sys_set_ssf(int_frame_t* frame) {
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;
    const uint64_t* user_mask = (const uint64_t*)frame->rdi;
    size_t count = (size_t)frame->rsi;
    if (!user_mask || count == 0) return (uint64_t)(int64_t)ERR_INVAL;
    if (!is_user_range_valid((uint64_t)user_mask, count * sizeof(uint64_t)))
        return (uint64_t)(int64_t)ERR_FAULT;
    if (count > 4) count = 4;
    /* Read mask from userspace */
    uint64_t kbuf[4];
    smap_disable();
    kmemcpy(kbuf, user_mask, count * sizeof(uint64_t));
    smap_enable();
    /* Can only drop permissions (clear bits), not add them */
    for (size_t i = 0; i < count; i++)
        proc->syscall_mask[i] &= kbuf[i];
    return 0;
}

/* ── socketpair ── */
static uint64_t sys_socketpair(int_frame_t* frame) {
    int domain = (int)frame->rdi;
    int type   = (int)frame->rsi;
    int protocol = (int)frame->rdx;
    int* user_sv = (int*)frame->r10;

    if (domain != 1) return (uint64_t)(int64_t)ERR_INVAL; /* AF_UNIX only */
    if (type != 1)  return (uint64_t)(int64_t)ERR_INVAL;  /* SOCK_STREAM only */
    (void)protocol;

    if (check_user_write(user_sv, 2 * sizeof(int)))
        return (uint64_t)(int64_t)ERR_FAULT;

    int sv[2];
    int ret = unix_socketpair(sv);
    if (ret < 0) return (uint64_t)(int64_t)ret;

    if (copy_to_user(user_sv, sv, sizeof sv)) {
        sock_unregister(sv[0]);
        sock_unregister(sv[1]);
        return (uint64_t)(int64_t)ERR_FAULT;
    }
    return 0;
}

/* ── prctl ── */
static uint64_t sys_prctl(int_frame_t* frame) {
    int option = (int)frame->rdi;
    unsigned long arg2 = frame->rsi;
    (void)frame->rdx; (void)frame->r10; (void)frame->r8; (void)frame->r9;

    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;

    switch (option) {
    case 0: /* PR_SET_NO_NEW_PRIVS (value=1) */
        if (arg2 != 1) return (uint64_t)(int64_t)ERR_INVAL;
        proc->no_new_privs = 1;
        return 0;
    case 1: /* PR_GET_NO_NEW_PRIVS */
        return proc->no_new_privs ? 1 : 0;
    default:
        return (uint64_t)(int64_t)ERR_NOSYS;
    }
}

/* ── secure_boot syscall ── */
static uint64_t sys_veth_move(int_frame_t* frame) {
    int pair_idx = (int)frame->rdi;
    int end_sel  = (int)frame->rsi;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;
    return (uint64_t)(int64_t)veth_end_move(pair_idx, end_sel, proc->net_ns);
}

static uint64_t sys_unshare(int_frame_t* frame) {
    uint64_t flags = frame->rdi;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;

    if (flags & CLONE_NEWNET) {
        net_ns_t* new_ns = net_ns_alloc();
        if (!new_ns) return (uint64_t)(int64_t)ERR_NOMEM;
        kmemcpy(new_ns->name, "netns", 6);
        net_ns_release(proc->net_ns);
        proc->net_ns = new_ns;
        audit_log(AUDIT_NETNS_CREATE, "unshare(CLONE_NEWNET)");
    }

    return ERR_OK;
}

static uint64_t sys_veth_pair(int_frame_t* frame) {
    /* rdi: netconfig_req_t* user_req — pass same struct to get MACs back */
    netconfig_req_t* user_req = (netconfig_req_t*)frame->rdi;
    int idx;
    err_t e = veth_pair_create(&idx);
    if (e != ERR_OK) return (uint64_t)(int64_t)e;

    if (user_req) {
        /* Copy veth MACs back to user */
        netconfig_req_t kresp;
        kmemset(&kresp, 0, sizeof(kresp));
        kresp.op = idx; /* store pair index */
        kmemcpy(kresp.mac, veth_get_mac(idx, 0), 6);
        kmemcpy(kresp.addr6, veth_get_mac(idx, 1), 6); /* reuse addr6 for second MAC */
        if (copy_to_user(user_req, &kresp, sizeof(kresp)) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
    }
    return (uint64_t)(int64_t)idx;
}

static uint64_t sys_netconfig(int_frame_t* frame) {
    netconfig_req_t* user_req = (netconfig_req_t*)frame->rdi;
    netconfig_req_t kreq;
    if (copy_from_user(&kreq, user_req, sizeof(kreq)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    switch (kreq.op) {
    case NETCONFIG_SET_IPV4:
        ipv4_set_addr_prefix(kreq.addr4, kreq.prefix_len);
        return ERR_OK;
    case NETCONFIG_ADD_ROUTE_V4:
        return (uint64_t)(int64_t)route_add_v4(kreq.addr4, kreq.prefix_len, kreq.gw4);
    case NETCONFIG_DEL_ROUTE_V4:
        return (uint64_t)(int64_t)route_del_v4(kreq.addr4, kreq.prefix_len);
    case NETCONFIG_SET_ARP:
        arp_set(kreq.addr4, kreq.mac);
        return ERR_OK;
    case NETCONFIG_DEL_ARP:
        return (uint64_t)(int64_t)arp_del(kreq.addr4);
    case NETCONFIG_SET_IPV6: {
        net_ns_t* ns = get_current_ns();
        kmemcpy(ns->global_ipv6, kreq.addr6, 16);
        kprintf("[NETCONFIG] IPv6 address set\n");
        return ERR_OK;
    }
    case NETCONFIG_ADD_ROUTE_V6:
        return (uint64_t)(int64_t)route_add_v6(kreq.addr6, kreq.prefix_len, kreq.gw6);
    case NETCONFIG_DEL_ROUTE_V6:
        return (uint64_t)(int64_t)route_del_v6(kreq.addr6, kreq.prefix_len);
    case NETCONFIG_SET_NDP:
        ndp_cache_update(kreq.addr6, kreq.mac);
        return ERR_OK;
    case NETCONFIG_DEL_NDP:
        return (uint64_t)(int64_t)ndp_cache_delete(kreq.addr6);
    case NETCONFIG_GET_IPV4: {
        ipv4_addr_t a = ipv4_get_addr();
        netconfig_req_t resp;
        kmemset(&resp, 0, sizeof(resp));
        resp.addr4 = a;
        resp.prefix_len = ipv4_get_prefix_len();
        if (copy_to_user(user_req, &resp, sizeof(resp)) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
        return ERR_OK;
    }
    default:
        return (uint64_t)(int64_t)ERR_INVAL;
    }
}

static uint64_t sys_secure_boot(int_frame_t* frame) {
    int cmd = (int)frame->rdi;
    unsigned long arg = frame->rsi;

    switch (cmd) {
    case 0: /* enable */
        secure_boot_set_enabled(arg ? 1 : 0);
        return 0;
    case 1: /* query */
        return secure_boot_is_enabled() ? 1 : 0;
    default:
        return (uint64_t)(int64_t)ERR_INVAL;
    }
}

/* ── Phase 1-6 gap syscalls ── */

static uint64_t sys_chmod(int_frame_t* frame) {
    const char* path = (const char*)frame->rdi;
    uint32_t mode = (uint32_t)frame->rsi;
    char kpath[256];
    int path_error=copy_file_path_from_user(path, kpath, sizeof(kpath));
    if (path_error) return (uint64_t)(int64_t)path_error;
    return (uint64_t)(int64_t)vfs_chmod(kpath, mode);
}

static uint64_t sys_link(int_frame_t* frame) {
    const char* target = (const char*)frame->rdi;
    const char* linkpath = (const char*)frame->rsi;
    char ktarget[256], klinkpath[256];
    int path_error=copy_file_path_from_user(target,ktarget,sizeof ktarget);
    if (!path_error) path_error=copy_file_path_from_user(linkpath,klinkpath,sizeof klinkpath);
    if (path_error) return (uint64_t)(int64_t)path_error;
    return (uint64_t)(int64_t)vfs_link(ktarget, klinkpath);
}

static uint64_t sys_symlink(int_frame_t* frame) {
    const char* target = (const char*)frame->rdi;
    const char* linkpath = (const char*)frame->rsi;
    char ktarget[256], klinkpath[256];
    int path_error=copy_path_from_user(target,ktarget,sizeof ktarget);
    if (!path_error) path_error=copy_file_path_from_user(linkpath,klinkpath,sizeof klinkpath);
    if (path_error) return (uint64_t)(int64_t)path_error;
    return (uint64_t)(int64_t)vfs_symlink(ktarget, klinkpath);
}

static uint64_t sys_readlink(int_frame_t* frame) {
    const char* path = (const char*)frame->rdi;
    char* user_buf = (char*)frame->rsi;
    uint64_t size = frame->rdx;
    char kpath[256];
    int path_error=copy_file_path_from_user(path, kpath, sizeof(kpath));
    if (path_error) return (uint64_t)(int64_t)path_error;
    if (!user_buf || size == 0) return (uint64_t)(int64_t)ERR_INVAL;
    char kbuf[256];
    int ret = vfs_readlink(kpath, kbuf, sizeof(kbuf));
    if (ret < 0) return (uint64_t)(int64_t)ret;
    if ((uint64_t)ret > size) ret = (int)size;
    if (copy_to_user(user_buf, kbuf, (uint32_t)ret) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)ret;
}

static uint64_t sys_rename_local(int_frame_t* frame) {
    char old_name[64], new_name[64], cwd[256];
    int err = strncpy_from_user(old_name, (const void*)frame->rdi, sizeof old_name);
    if (err < 0) return (uint64_t)(int64_t)err;
    err = strncpy_from_user(new_name, (const void*)frame->rsi, sizeof new_name);
    if (err < 0) return (uint64_t)(int64_t)err;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return (uint64_t)(int64_t)ERR_INVAL;
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    kmemcpy(cwd, proc->cwd, sizeof cwd);
    spinlock_release(&vfs_global_lock, irq);
    cwd[sizeof cwd-1] = 0;
    return (uint64_t)(int64_t)vfs_rename_local(cwd, old_name, new_name);
}

static uint64_t sys_rmdir(int_frame_t* frame) {
    const char* path = (const char*)frame->rdi;
    char kpath[256];
    int path_error=copy_file_path_from_user(path, kpath, sizeof(kpath));
    if (path_error) return (uint64_t)(int64_t)path_error;
    return (uint64_t)(int64_t)vfs_rmdir(kpath);
}

static uint64_t sys_ftruncate(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    uint64_t size = frame->rsi;
    return (uint64_t)(int64_t)vfs_ftruncate(fd, size);
}

static uint64_t sys_dup(int_frame_t* frame) {
    return (uint64_t)(int64_t)vfs_dup_fd((int)frame->rdi, -1, 0);
}

static uint64_t sys_access(int_frame_t* frame) {
    const char* path = (const char*)frame->rdi;
    int mode = (int)frame->rsi;
    char kpath[256];
    int path_error=copy_file_path_from_user(path, kpath, sizeof(kpath));
    if (path_error) return (uint64_t)(int64_t)path_error;

    /* F_OK (0): just check existence */
    vfs_node_t* node = vfs_find(kpath);
    if (!node) return (uint64_t)(int64_t)ERR_NOENT;
    if (mode == 0) return ERR_OK;

    /* R_OK (4), W_OK (2), X_OK (1) */
    int want_write = (mode & 2) ? 1 : 0;
    if (vfs_access_check(node, want_write) != 0)
        return (uint64_t)(int64_t)ERR_PERM;
    return ERR_OK;
}

static uint64_t sys_uname(int_frame_t* frame) {
    void* user_buf = (void*)frame->rdi;
    struct {
        char sysname[65];
        char nodename[65];
        char release[65];
        char version[65];
        char machine[65];
    } uts;
    kmemset(&uts, 0, sizeof(uts));
    kstrncpy(uts.sysname, "OPERtur", sizeof(uts.sysname) - 1);
    kstrncpy(uts.nodename, "oper", sizeof(uts.nodename) - 1);
    kstrncpy(uts.release, OPERTUR_VERSION, sizeof(uts.release) - 1);
    kstrncpy(uts.version, "TRY1", sizeof(uts.version) - 1);
    kstrncpy(uts.machine, "x86_64", sizeof(uts.machine) - 1);
    if (copy_to_user(user_buf, &uts, sizeof(uts)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    return ERR_OK;
}

static uint64_t sys_nanosleep(int_frame_t* frame) {
    const struct {
        int64_t tv_sec;
        int64_t tv_nsec;
    } *user_req = (const void*)frame->rdi;
    void* user_rem = (void*)frame->rsi;
    struct ktimespec { int64_t sec; int64_t nsec; } kreq;
    if (copy_from_user(&kreq, user_req, sizeof(kreq)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    if (kreq.sec < 0 || kreq.nsec < 0 || kreq.nsec >= 1000000000 ||
        (uint64_t)kreq.sec > (((1ULL << 63) - 1) - (uint64_t)kreq.nsec) / 1000000000ULL)
        return (uint64_t)(int64_t)ERR_INVAL;
    uint64_t ns = (uint64_t)kreq.sec * 1000000000ULL + (uint64_t)kreq.nsec;
    process_t* self = current_thread ? current_thread->proc : NULL;
    /* Long sleeps in managed services must return to a safe exit boundary. */
    if (self && self->service_group) {
        while (ns > 100000000 && !process_service_forced(self)) {
            thread_sleep_monotonic(100000000);
            ns -= 100000000;
        }
        if (!process_service_forced(self)) thread_sleep_monotonic(ns);
    } else thread_sleep_monotonic(ns);
    if (user_rem) {
        struct ktimespec remaining;
        kmemset(&remaining, 0, sizeof(remaining));
        if (copy_to_user(user_rem, &remaining, sizeof(remaining)) != 0)
            return (uint64_t)(int64_t)ERR_FAULT;
    }
    return ERR_OK;
}

static uint64_t sys_sync(int_frame_t* frame) {
    (void)frame;
    block_sync();
    return ERR_OK;
}

static uint64_t sys_fsync(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    if (fd < 0 || fd >= VFS_MAX_FDS || !vfs_get_fd_table()[fd].used)
        return (uint64_t)(int64_t)ERR_BADFD;
    return (uint64_t)(int64_t)block_sync();
}

static uint64_t sys_fchmod(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    uint32_t mode = (uint32_t)frame->rsi;
    if (fd < 0 || fd >= VFS_MAX_FDS) return (uint64_t)(int64_t)ERR_BADFD;
    vfs_fd_t* ft = vfs_get_fd_table();
    if (!ft[fd].used) return (uint64_t)(int64_t)ERR_BADFD;
    vfs_node_t* node = ft[fd].node;
    if (!node) return (uint64_t)(int64_t)ERR_BADFD;
    err_t e = ERR_OK;
    if (node->fs && node->fs->ops && node->fs->ops->chmod)
        e = (err_t)node->fs->ops->chmod(node, mode);
    else
        e = ERR_NOSYS;
    return (uint64_t)(int64_t)e;
}

static uint64_t sys_fstat(int_frame_t* frame) {
    int fd = (int)frame->rdi;
    vfs_stat_t* user_st = (vfs_stat_t*)frame->rsi;
    if (fd < 0 || fd >= VFS_MAX_FDS) return (uint64_t)(int64_t)ERR_BADFD;
    vfs_fd_t* ft = vfs_get_fd_table();
    if (!ft[fd].used) return (uint64_t)(int64_t)ERR_BADFD;
    vfs_node_t* node = ft[fd].node;
    if (!node) return (uint64_t)(int64_t)ERR_BADFD;
    vfs_stat_t kst;
    if (node->fs && node->fs->ops && node->fs->ops->stat) {
        int ret = node->fs->ops->stat(node, &kst);
        if (ret < 0) return (uint64_t)(int64_t)ERR_IO;
    } else {
        kmemset(&kst, 0, sizeof(kst));
        kst.size  = node->size;
        kst.inode = node->inode;
        kst.mode  = node->flags;
        kst.flags = node->flags;
    }
    if (copy_to_user(user_st, &kst, sizeof(kst)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    return ERR_OK;
}

static uint64_t sys_mount(int_frame_t* frame) {
    (void)frame;
    return (uint64_t)(int64_t)ERR_NOSYS;
}

static uint64_t sys_umount(int_frame_t* frame) {
    (void)frame;
    return (uint64_t)(int64_t)ERR_NOSYS;
}

static uint64_t sys_lstat(int_frame_t* frame) {
    const char* path = (const char*)frame->rdi;
    vfs_stat_t* user_st = (vfs_stat_t*)frame->rsi;
    char kpath[256];
    int path_error=copy_file_path_from_user(path, kpath, sizeof(kpath));
    if (path_error) return (uint64_t)(int64_t)path_error;
    vfs_node_t* node = vfs_find_nofollow(kpath);
    if (!node) return (uint64_t)(int64_t)ERR_NOENT;
    vfs_stat_t kst;
    if (node->fs && node->fs->ops && node->fs->ops->stat) {
        int ret = node->fs->ops->stat(node, &kst);
        if (ret < 0) return (uint64_t)(int64_t)ERR_IO;
    } else {
        kmemset(&kst, 0, sizeof(kst));
        kst.size  = node->size;
        kst.inode = node->inode;
        kst.mode  = node->flags;
        kst.flags = node->flags;
    }
    if (copy_to_user(user_st, &kst, sizeof(kst)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    return ERR_OK;
}

static uint64_t sys_sched_setaffinity(int_frame_t* frame) {
    pid_t pid = (pid_t)frame->rdi;
    uint64_t mask;
    if (copy_from_user(&mask, (void*)frame->rsi, sizeof(mask)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;

    thread_t* t = NULL;
    if (pid == 0) {
        t = current_thread;
    } else {
        t = sched_find_thread_by_tid((uint64_t)pid);
    }
    if (!t)
        return (uint64_t)(int64_t)ERR_NOENT;

    sched_set_thread_affinity(t, mask);
    return ERR_OK;
}

/* Extern syscall handlers from other modules */
extern uint64_t sys_futex(int_frame_t* frame);
extern uint64_t sys_epoll_create1(int_frame_t* frame);
extern uint64_t sys_epoll_ctl(int_frame_t* frame);
extern uint64_t sys_epoll_wait(int_frame_t* frame);

static uint64_t sys_dns_lookup4_at(int_frame_t* frame) {
    char name[254];
    uint8_t server[4], result[4];
    if (copy_path_from_user((void*)frame->rdi, name, sizeof name) ||
        (frame->rsi && copy_from_user(server, (void*)frame->rsi, sizeof server)) ||
        !is_user_range_valid(frame->rdx, sizeof result) ||
        !is_user_memory_mapped(frame->rdx, sizeof result, 1))
        return (uint64_t)(int64_t)ERR_FAULT;
    if (!frame->r10 || frame->r10 > DNS_LOOKUP_MAX_MS) return (uint64_t)(int64_t)ERR_INVAL;
    int ret = frame->rsi ? dns_lookup4_at(name, server, result, (unsigned)frame->r10)
                         : dns_lookup4(name, result, (unsigned)frame->r10);
    if (!ret && copy_to_user((void*)frame->rdx, result, sizeof result))
        ret = ERR_FAULT;
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_dns_lookup6_at(int_frame_t* frame) {
    char name[254];
    uint8_t server[4], result[16];
    if (copy_path_from_user((void*)frame->rdi, name, sizeof name) ||
        (frame->rsi && copy_from_user(server, (void*)frame->rsi, sizeof server)) ||
        !is_user_range_valid(frame->rdx, sizeof result) ||
        !is_user_memory_mapped(frame->rdx, sizeof result, 1))
        return (uint64_t)(int64_t)ERR_FAULT;
    if (!frame->r10 || frame->r10 > DNS_LOOKUP_MAX_MS) return (uint64_t)(int64_t)ERR_INVAL;
    int ret = frame->rsi ? dns_lookup6_at(name, server, result, (unsigned)frame->r10)
                         : dns_lookup6(name, result, (unsigned)frame->r10);
    if (!ret && copy_to_user((void*)frame->rdx, result, sizeof result))
        ret = ERR_FAULT;
    return (uint64_t)(int64_t)ret;
}

extern int shell_console_claim(process_t* self);
static uint64_t sys_console_claim(int_frame_t* frame) {
    (void)frame;
    return (uint64_t)(int64_t)shell_console_claim(current_thread ? current_thread->proc : NULL);
}
extern int shell_console_foreground(process_t* self, uint64_t pid);
extern int shell_console_enter_user(process_t* self, uint32_t uid, uint32_t gid);

static uint64_t sys_console_enter_user(int_frame_t* frame) {
    if (frame->rdi != (uint32_t)frame->rdi || frame->rsi != (uint32_t)frame->rsi)
        return (uint64_t)(int64_t)ERR_INVAL;
    process_t* self = current_thread ? current_thread->proc : NULL;
    return (uint64_t)(int64_t)shell_console_enter_user(self, (uint32_t)frame->rdi,
                                                       (uint32_t)frame->rsi);
}

extern int shell_console_setup_home(process_t* self, const char* name);
static uint64_t sys_console_setup_home(int_frame_t* frame) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    char name[32];
    if (!self || self->uid || self->euid) return (uint64_t)(int64_t)ERR_PERM;
    /* This operand is an account name, never a filesystem path. */
    int e = copy_path_from_user((const char*)frame->rdi, name, sizeof name);
    if (e) return (uint64_t)(int64_t)e;
    return (uint64_t)(int64_t)shell_console_setup_home(self, name);
}

extern int shell_console_restart(process_t* self);

static uint64_t sys_console_restart(int_frame_t* frame) {
    (void)frame;
    process_t* self = current_thread ? current_thread->proc : NULL;
    return (uint64_t)(int64_t)shell_console_restart(self);
}

static uint64_t sys_console_foreground(int_frame_t* frame) {
    return (uint64_t)(int64_t)shell_console_foreground(current_thread ? current_thread->proc : NULL, frame->rdi);
}

static uint64_t sys_shmget(int_frame_t* f) {
    return (uint64_t)(int64_t)kernel_shmget((int)f->rdi, f->rsi, (int)f->rdx);
}
static uint64_t sys_shmat(int_frame_t* f) {
    return kernel_shmat((int)f->rdi, f->rsi, (int)f->rdx);
}
static uint64_t sys_shmdt(int_frame_t* f) {
    return (uint64_t)(int64_t)kernel_shmdt(f->rdi);
}
static uint64_t sys_shmctl(int_frame_t* f) {
    union {
        struct shmid_ds stat;
        struct shm_limits limits;
        struct shm_permissions perms;
    } info;
    int cmd=(int)f->rsi;
    size_t len=0;
    if (cmd==IPC_STAT || cmd==IPC_SET) len=sizeof info.stat;
    else if (cmd==IPC_GET_PERMS || cmd==IPC_SET_PERMS) len=sizeof info.perms;
    else if (cmd==IPC_INFO) len=sizeof info.limits;
    else if (cmd!=IPC_RMID) return (uint64_t)(int64_t)ERR_INVAL;
    int input=cmd==IPC_SET || cmd==IPC_SET_PERMS;
    if (input && copy_from_user(&info,(const void*)f->rdx,len))
        return (uint64_t)(int64_t)ERR_FAULT;
    int ret=kernel_shmctl((int)f->rdi,cmd,len?&info:NULL);
    if (!ret && len && !input && copy_to_user((void*)f->rdx,&info,len)) ret=ERR_FAULT;
    return (uint64_t)(int64_t)ret;
}

static uint64_t sys_shm_open_wrapper(int_frame_t* frame) {
    const char* uname = (const char*)frame->rdi;
    int oflag = (int)frame->rsi;
    int mode  = (int)frame->rdx;
    char kname[64];
    if (copy_path_from_user(uname, kname, sizeof(kname)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)sys_shm_open(kname, oflag, mode);
}

static uint64_t sys_shm_unlink_wrapper(int_frame_t* frame) {
    const char* uname = (const char*)frame->rdi;
    char kname[64];
    if (copy_path_from_user(uname, kname, sizeof(kname)) != 0)
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)sys_shm_unlink(kname);
}

typedef uint64_t (*syscall_fn)(int_frame_t*);
static uint64_t sys_pkg_writer(int_frame_t* frame) {
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc || proc->euid || proc->exited) return (uint64_t)(int64_t)ERR_PERM;
    if (frame->rdi > PKG_WRITER_CAN_REUSE ||
        (frame->rdi >= PKG_WRITER_CAN_PRUNE && frame->rsi > 0xffffffffULL))
        return (uint64_t)(int64_t)ERR_INVAL;
    return (uint64_t)pkgview_writer(proc->pid, (unsigned)frame->rdi, (unsigned)frame->rsi);
}

static syscall_fn syscall_table[] = {
    sys_exit,      /* 0 */
    sys_write,     /* 1 */
    sys_read,      /* 2 */
    sys_getpid,    /* 3 */
    sys_sbrk,      /* 4 */
    sys_open,      /* 5 */
    sys_close,     /* 6 */
    sys_readfile,  /* 7 */
    sys_writefile, /* 8 */
    sys_execve,    /* 9 */
    sys_fork,      /* 10 */
    sys_waitpid,   /* 11 */
    sys_getppid,   /* 12 */
    sys_yield,     /* 13 */
    sys_sleep,     /* 14 */
    sys_uptime,    /* 15 */
    sys_reboot,    /* 16 */
    sys_pwrdown,   /* 17 */
    sys_create,    /* 18 */
    sys_mkdir,     /* 19 */
    sys_unlink,    /* 20 */
    sys_lseek,     /* 21 */
    sys_stat,      /* 22 */
    sys_pipe,      /* 23 */
    sys_kill,      /* 24 */
    sys_sigaction, /* 25 */
    sys_clone,     /* 26 */
    sys_sigreturn, /* 27 */
    sys_getcwd,    /* 28 */
    sys_chdir,     /* 29 */
    sys_dup2,      /* 30 */
    sys_mmap,      /* 31 */
    sys_munmap,    /* 32 */
    sys_mprotect,  /* 33 */
    sys_ioctl,     /* 34 */
    sys_setpgid,   /* 35 */
    sys_getpgid,   /* 36 */
    sys_pty_pair,  /* 37 */
    sys_socket,    /* 38 */
    sys_bind,      /* 39 */
    sys_connect,   /* 40 */
    sys_listen,    /* 41 */
    sys_accept,    /* 42 */
    sys_send,      /* 43 */
    sys_recv,      /* 44 */
    sys_sendto,    /* 45 */
    sys_recvfrom,  /* 46 */
    sys_setsockopt,     /* 47 */
    sys_getsockopt,     /* 48 */
    sys_clock_gettime,  /* 49 */
    sys_getsockname,    /* 50 */
    sys_getpeername,    /* 51 */
    sys_poll,           /* 52 */
    sys_fcntl,          /* 53 */
    sys_capget,         /* 54 */
    sys_capset,         /* 55 */
    sys_audit_read,     /* 56 */
    sys_getuid,         /* 57 */
    sys_geteuid,        /* 58 */
    sys_getgid,         /* 59 */
    sys_getegid,        /* 60 */
    sys_setuid,         /* 61 */
    sys_setgid,         /* 62 */
    sys_getrandom,      /* 63 */
    sys_set_ssf,        /* 64 */
    sys_socketpair,     /* 65 */
    sys_prctl,          /* 66 */
    sys_secure_boot,    /* 67 */
    sys_unshare,        /* 68 */
    sys_veth_pair,      /* 69 */
    sys_netconfig,      /* 70 */
    sys_veth_move,      /* 71 */
    sys_chmod,          /* 72 */
    sys_link,           /* 73 */
    sys_symlink,        /* 74 */
    sys_readlink,       /* 75 */
    sys_rmdir,          /* 76 */
    sys_ftruncate,      /* 77 */
    sys_dup,            /* 78 */
    sys_access,         /* 79 */
    sys_uname,          /* 80 */
    sys_nanosleep,      /* 81 */
    sys_sync,           /* 82 */
    sys_fsync,          /* 83 */
    sys_fchmod,         /* 84 */
    sys_fstat,          /* 85 */
    sys_lstat,          /* 86 */
    sys_mount,          /* 87 */
    sys_umount,         /* 88 */
    sys_sched_setaffinity, /* 89 */
    sys_futex,             /* 90 */
    sys_epoll_create1,     /* 91 */
    sys_epoll_ctl,         /* 92 */
    sys_epoll_wait,        /* 93 */
    sys_shm_open_wrapper,          /* 94 */
    sys_shm_unlink_wrapper,        /* 95 */
    sys_child_event_next,          /* 96 */
    sys_eventfd,                   /* 97 */
    sys_timerfd_create,            /* 98 */
    sys_timerfd_settime,           /* 99 */
    sys_timerfd_gettime,           /* 100 */
    sys_mq_open,                   /* 101 */
    sys_mq_unlink,                 /* 102 */
    sys_mq_send,                   /* 103 */
    sys_mq_receive,                /* 104 */
    sys_service_sigmask,           /* 105 */
    sys_signalfd,                  /* 106 */
    sys_execve_args,               /* 107 */
    sys_shmget,                    /* 108 */
    sys_shmat,                     /* 109 */
    sys_shmdt,                     /* 110 */
    sys_shmctl,                    /* 111 */
    sys_dns_lookup4_at,            /* 112 */
    sys_dir_name_at,               /* 113 */
    sys_system_exit_next,          /* 114 */
    sys_mq_send_wait,              /* 115 */
    sys_mq_receive_wait,           /* 116 */
    sys_mq_attr,                   /* 117 */
    sys_mq_notify,                 /* 118 */
    sys_service_event_open,        /* 119 */
    sys_dns_lookup6_at,            /* 120 */
    sys_console_claim,             /* 121 */
    sys_console_foreground,        /* 122 */
    sys_service_fork,              /* 123 */
    sys_service_group,             /* 124 */
    sys_init_power,                /* 125 */
    sys_os_update_stage,           /* 126 */
    sys_pkg_writer,                /* 127 */
    sys_console_enter_user,        /* 128 */
    sys_console_restart,           /* 129 */
    sys_rename_local,              /* 130 */
    sys_console_setup_home,        /* 131 */
};

void syscall_init(void) {
    kernel_mq_init();
    timerfd_init();
    kprintf("[SYSCALL] int 0x80 handler registered, %lu syscalls\n", SYSCALL_COUNT);
}

void syscall_handler(int_frame_t* frame) {
    uint64_t num = frame->rax;
    if (num >= SYSCALL_COUNT) {
        frame->rax = (uint64_t)(int64_t)(-ENOSYS);
        return;
    }
    /* Per-process syscall filter check */
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (proc) {
        int idx = num / 64;
        int bit = num % 64;
        if (!(proc->syscall_mask[idx] & (1ULL << bit))) {
            frame->rax = (uint64_t)(int64_t)(-EPERM);
            return;
        }
    }
    int64_t ret = (int64_t)syscall_table[num](frame);
    if (num == SYS_SIGRETURN && ret == 0) return; /* preserve restored rax */
    /* Translate kernel ERR_* to POSIX errno for userspace.
     * Positive return values (fds, byte counts) pass through unchanged. */
    if (ret < 0) {
        int perr = kernel_err_to_posix((int)ret);
        ret = -(int64_t)perr;
    }
    frame->rax = (uint64_t)ret;
}
