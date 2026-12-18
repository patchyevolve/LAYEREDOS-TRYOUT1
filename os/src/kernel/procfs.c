#include "opertur_version.h"
#include "kernel.h"
#include "procfs.h"
#include "vfs.h"
#include "pmm.h"
#include "hal.h"
#include "smp.h"
#include "process.h"
#include "vma.h"
#include "vmm.h"
#include "sched.h"
#include "kmalloc.h"
#include "swap.h"
#include "opertur_build_id.h"

enum procfs_type {
    PROCFS_ROOT,
    PROCFS_CPUINFO,
    PROCFS_MEMINFO,
    PROCFS_UPTIME,
    PROCFS_VERSION,
    PROCFS_STAT,
    PROCFS_SELF,
    PROCFS_MODULES,
    PROCFS_PID_DIR,
    PROCFS_PID_STATUS,
    PROCFS_PID_MAPS,
    PROCFS_PID_CMDLINE,
    PROCFS_PID_CWD,
    PROCFS_PID_ROOT,
    PROCFS_PID_FDS,
    PROCFS_PID_FD_LINK,
    PROCFS_PID_EXE,
    PROCFS_PID_MEM,
};

typedef struct {
    int   type;
    pid_t pid;
    unsigned fd;
} procfs_info_t;

#define PROC_STATIC_FILES 7
static const char* proc_fnames[PROC_STATIC_FILES] = {
    "cpuinfo", "meminfo", "uptime", "version", "stat", "self", "modules"
};
static const int proc_ftypes[PROC_STATIC_FILES] = {
    PROCFS_CPUINFO, PROCFS_MEMINFO, PROCFS_UPTIME,
    PROCFS_VERSION, PROCFS_STAT, PROCFS_SELF, PROCFS_MODULES
};

#define PID_ENTRIES 8
static const char* pid_fnames[PID_ENTRIES] = {
    "status", "maps", "cmdline", "cwd", "root", "fd", "mem", "exe"
};
static const int pid_ftypes[PID_ENTRIES] = {
    PROCFS_PID_STATUS, PROCFS_PID_MAPS, PROCFS_PID_CMDLINE, PROCFS_PID_CWD, PROCFS_PID_ROOT, PROCFS_PID_FDS, PROCFS_PID_MEM, PROCFS_PID_EXE
};

static int fmt(char* buf, int sz, const char* f, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, f);
    int n = kvsnprintf(buf, (size_t)sz, f, ap);
    __builtin_va_end(ap);
    return n;
}

static int gen_cpuinfo(char* b, int sz) {
    static const struct { unsigned word, bit; const char* name; } flags[] = {
        {0,0,"fpu"}, {0,4,"tsc"}, {0,9,"apic"}, {0,15,"cmov"}, {0,23,"mmx"},
        {0,25,"sse"}, {0,26,"sse2"}, {1,0,"sse3"}, {1,9,"ssse3"}, {1,19,"sse4_1"},
        {1,20,"sse4_2"}, {1,23,"popcnt"}, {1,25,"aes"}, {1,26,"xsave"},
        {1,28,"avx"}, {1,30,"rdrand"}, {2,20,"nx"}, {2,29,"lm"}
    };
    int off = 0;
    for (int i = 0; i < smp_nr_cpus() && off < sz - 320; i++) {
        sched_cpu_stats_t stat;
        if (sched_read_cpu(i, &stat)) continue;
        cpu_identity_t* id = &stat.identity;
        off += fmt(b + off, sz - off, "processor\t: %d\nvendor_id\t: %s\nmodel name\t: %s\n",
                   i, id->vendor, id->model[0] ? id->model : "brand string unavailable");
        if (id->l2_kb)
            off += fmt(b + off, sz - off, "L2 cache\t: %u kB\n", id->l2_kb);
        off += fmt(b + off, sz - off, "flags\t\t:");
        const uint32_t words[] = {id->basic_edx, id->basic_ecx, id->extended_edx};
        for (unsigned f = 0; f < sizeof flags / sizeof flags[0]; f++)
            if (words[flags[f].word] & (1U << flags[f].bit))
                off += fmt(b + off, sz - off, " %s", flags[f].name);
        off += fmt(b + off, sz - off, "\n\n");
    }
    return off;
}

static int gen_meminfo(char* b, int sz) {
    uint64_t total_pg = pmm_total_pages();
    uint64_t free_pg  = pmm_free_pages_count();
    uint64_t total_kb = total_pg * 4;
    uint64_t free_kb  = free_pg * 4;
    uint64_t used_kb = total_kb - free_kb;
    int slots = swap_total_slots(), used = swap_used_slots();
    return fmt(b, sz, "MemTotal:\t%8lu kB\nMemFree:\t%8lu kB\nMemUsed:\t%8lu kB\n"
               "SwapTotal:\t%d kB\nSwapFree:\t%d kB\n",
               total_kb, free_kb, used_kb, slots * 4, (slots - used) * 4);
}

static int gen_uptime(char* b, int sz) {
    uint64_t now = hal_timer_get_ns(), idle = 0;
    for (int i = 0; i < smp_nr_cpus(); ++i) {
        sched_cpu_stats_t stat;
        if (!sched_read_cpu(i, &stat)) idle += stat.idle_ns;
    }
    return fmt(b, sz, "%lu.%02lu %lu.%02lu\n",
               now / 1000000000, (now/10000000) % 100,
               idle / 1000000000, (idle/10000000) % 100);
}

static int gen_version(char* b, int sz) {
    return fmt(b, sz, "OPERtur/TRY1 OS v" OPERTUR_VERSION " (x86-64, %d CPU)\n"
               "Source revision: " OPERTUR_SOURCE_REV "\n", smp_nr_cpus());
}

static void count_live(process_t* p, void* ctx) {
    if (!__atomic_load_n(&p->exited, __ATOMIC_ACQUIRE)) ++*(unsigned*)ctx;
}

static int gen_stat(char* b, int sz) {
    /* The aggregate line uses centiseconds. Non-idle time combines user
     * and kernel execution; we do not yet classify individual tick modes. */
    char lines[MAX_CPUS * 82];
    int written = 0;
    uint64_t busy = 0, idle = 0, intr = 0, switches = 0;
    for (int i = 0; i < smp_nr_cpus() && written < (int)sizeof lines - 82; i++) {
        sched_cpu_stats_t stat;
        if (sched_read_cpu(i, &stat)) continue;
        per_cpu_data_t* pcp = per_cpu_data[i];
        busy += stat.busy_ns;
        idle += stat.idle_ns;
        intr += __atomic_load_n(&pcp->irq_count, __ATOMIC_RELAXED);
        switches += __atomic_load_n(&pcp->context_switches, __ATOMIC_RELAXED);
        written += fmt(lines + written, sizeof lines - written, "cpu%d 0 0 %lu %lu\n",
                       i, stat.busy_ns / 10000000, stat.idle_ns / 10000000);
    }
    if (!written) lines[0] = 0;
    unsigned live = 0;
    process_iterate(count_live, &live);
    return fmt(b, sz, "cpu 0 0 %lu %lu\n%sintr %lu\nctxt %lu\nprocesses_live %u\n",
               busy / 10000000, idle / 10000000, lines, intr, switches, live);
}

typedef struct {
    char* buffer;
    int capacity;
    int kind;
    unsigned fd;
} proc_snapshot_t;

typedef struct {
    const process_t* proc;
    const vma_t* cursor;
    const vma_t* printed;
    char* buffer;
    int capacity,used;
    uint64_t virtual, resident, swapped;
} maps_writer_t;

static int write_map(maps_writer_t* map,uint64_t start,uint64_t end,unsigned mode,
                     uint64_t file_offset,const char* label) {
    if (!map->buffer) return 0;
    int remaining=map->capacity-map->used;
    if (remaining<192) return 1;
    char perm[4]={mode&1?'r':'-',mode&2?'w':'-',mode&4?'x':'-',0};
    int n=fmt(map->buffer+map->used,remaining,"%016lx-%016lx %s %08lx %s\n",
              start,end,perm,file_offset,label);
    if (n<0 || n>=remaining) return 1;
    map->used+=n;
    return 0;
}

static int write_vma(maps_writer_t* map,const vma_t* v) {
    if (map->printed==v) return 0;
    map->printed=v;
    return write_map(map,v->start,v->end,v->prot,v->file_offset,v->node?v->node->name:"");
}

/* Emit only resident/substituted extents outside the VMA list. The ELF
 * label identifies the image, not a backing file offset for a copied page. */
static int write_native(maps_writer_t* m,uint64_t start,uint64_t end,unsigned flags) {
    m->virtual+=end-start;
    if (!m->buffer) return 0;
    const process_t* p=m->proc;
    const struct {uint64_t start,end;const char* label;} labels[]={
        {p->user_code_start,p->user_code_start+p->user_code_size,
         p->exe_path[0]?p->exe_path:"[embedded image]"},
        {p->interpreter_start,p->interpreter_start+p->interpreter_size,"[interpreter]"},
        {p->stack_base,p->stack_limit,"[stack]"},
        {p->stack_limit,p->user_stack_top,"[heap]"},
        {SIGNAL_TRAMPOLINE_ADDR,SIGNAL_TRAMPOLINE_ADDR+PAGE_SIZE,"[signal]"}
    };
    for (uint64_t at=start;at<end;) {
        uint64_t stop=end;
        const char* name="[native]";
        for (unsigned i=0;i<sizeof labels/sizeof labels[0];i++) {
            if (labels[i].start>=labels[i].end) continue;
            if (at>=labels[i].start && at<labels[i].end) {
                name=labels[i].label;
                if (labels[i].end<stop) stop=labels[i].end;
            } else if (labels[i].start>at && labels[i].start<stop) {
                stop=labels[i].start;
            }
        }
        unsigned mode=(flags&VMM_VIEW_READ?1:0)+(flags&VMM_VIEW_WRITE?2:0)+(flags&VMM_VIEW_EXEC?4:0);
        if (write_map(m,at,stop,mode,0,name)) return 1;
        at=stop;
    }
    return 0;
}

static int collect_user_extent(uint64_t start,uint64_t end,unsigned flags,void* data) {
    maps_writer_t* m=data;
    if (flags&VMM_VIEW_RESIDENT) m->resident+=end-start;
    else m->swapped+=end-start;
    const vma_t* v=m->cursor;
    while (v && v->end<=start) {
        if (write_vma(m,v)) return 1;
        v=v->next;
    }
    uint64_t pos=start;
    while (v && v->start<end) {
        if (v->start>pos && write_native(m,pos,v->start,flags)) return 1;
        if (write_vma(m,v)) return 1;
        if (v->end>pos) pos=v->end;
        if (v->end>end) break;
        v=v->next;
    }
    m->cursor=v;
    return pos<end ? write_native(m,pos,end,flags) : 0;
}

static void read_maps(const process_t* subject,maps_writer_t* map) {
    if (__atomic_load_n(&subject->exited,__ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&subject->memory_ready,__ATOMIC_ACQUIRE)) return;
    /* process_lock -> vma_lock -> pt_lock. Exec replaces both together;
     * exit must pass process_lock after publishing exited before freeing. */
    process_t* p=(process_t*)subject;
    cpu_flags_t vf,pt;
    spinlock_acquire(&p->vma_lock,&vf);
    spinlock_acquire(&p->pt_lock,&pt);
    map->cursor=p->vmas;
    if (!map->buffer) {
        uint64_t end=0;
        for (const vma_t* v=p->vmas;v;v=v->next) {
            uint64_t start=v->start>end?v->start:end;
            if (start<v->end) { map->virtual+=v->end-start; end=v->end; }
        }
    }
    int stop=p->cr3?vmm_user_ranges(p->cr3,collect_user_extent,map):0;
    for (const vma_t* v=map->cursor;map->buffer && v && !stop;v=v->next) stop=write_vma(map,v);
    spinlock_release(&p->pt_lock,pt);
    spinlock_release(&p->vma_lock,vf);
}

/* process_inspect holds process_lock, so a thread cannot disappear
 * during this observational (not scheduling) snapshot. */
static const char* proc_state(const process_t* subject) {
    if (__atomic_load_n(&subject->exited,__ATOMIC_ACQUIRE)) return "Z (zombie)";
    if (__atomic_load_n(&subject->flags,__ATOMIC_RELAXED)&PROC_FLAG_STOPPED)
        return "T (stopped)";
    const list_head_t* head=&subject->threads;
    int sleeping=0;
    for (const list_head_t* at=head->next;at!=head;at=at->next) {
        const thread_t* thread=container_of(at,thread_t,threads_node);
        thread_state_t state=__atomic_load_n(&thread->state,__ATOMIC_RELAXED);
        if (state==THREAD_READY || state==THREAD_RUNNING) return "R (running)";
        if (state==THREAD_BLOCKED || state==THREAD_SLEEPING) sleeping=1;
    }
    return sleeping?"S (sleeping)":"I (inactive)";
}

static int inspect_process(const process_t* subject, void* opaque) {
    proc_snapshot_t* ctx = opaque;
    char* b = ctx->buffer;
    int sz = ctx->capacity;
    if (ctx->kind == PROCFS_PID_STATUS) {
        maps_writer_t m={.proc=subject};
        read_maps(subject,&m);
        return fmt(b, sz,
            "Name:\t%s\nPid:\t%lu\nPPid:\t%lu\nState:\t%s\n"
            "Uid:\t%lu\t%lu\nGid:\t%lu\t%lu\n"
            "Threads:\t%d\nVmSize:\t%lu kB\nVmRSS:\t%lu kB\nVmSwap:\t%lu kB\n",
            subject->name, subject->pid, subject->ppid,
            proc_state(subject),
            subject->uid, subject->euid, subject->gid, subject->egid,
            subject->thread_count,m.virtual/1024,m.resident/1024,m.swapped/1024);
    }
    const process_t* caller = current_thread ? current_thread->proc : NULL;
    if (caller && caller->euid && caller->euid != subject->euid) return ERR_PERM;
    if (ctx->kind==PROCFS_PID_FDS || ctx->kind==PROCFS_PID_FD_LINK) {
        int result=ERR_NOENT;
        cpu_flags_t lock;
        spinlock_acquire(&vfs_global_lock,&lock);
        if (ctx->kind==PROCFS_PID_FDS) {
            unsigned pos=0;
            for (unsigned j=0;j<MAX_FDS;j++) {
                if (subject->fds[j].used && pos++==ctx->fd) { result=(int)j; break; }
            }
        } else if (ctx->fd<MAX_FDS && subject->fds[ctx->fd].used) {
            const vfs_fd_t* f=&subject->fds[ctx->fd];
            const char* label=vfs_path_label_text(f->path_label);
            if (!b) result=0;
            else if (label) {
                size_t len=kstrlen(label);
                if (len<(unsigned)sz) {
                    kmemcpy(b,label,len+1);
                    result=(int)len;
                } else result=ERR_NOSPACE;
            } else if (sz>=VFS_MAX_NAME+12) {
                result=fmt(b,sz,"%s:[%u]",f->node?f->node->name:"descriptor",ctx->fd);
            } else result=ERR_NOSPACE;
        }
        spinlock_release(&vfs_global_lock,lock);
        return result;
    }

    if (ctx->kind==PROCFS_PID_CMDLINE) {
        if (subject->cmdline_size>(unsigned)sz) return ERR_NOSPACE;
        kmemcpy(b,subject->cmdline,subject->cmdline_size);
        return (int)subject->cmdline_size;
    }
    if (ctx->kind==PROCFS_PID_EXE) {
        size_t len=kstrlen(subject->exe_path);
        if (!len) return ERR_NOENT;
        if (!b) return 0;
        if (len>=(unsigned)sz) return ERR_NOSPACE;
        kmemcpy(b,subject->exe_path,len+1);
        return (int)len;
    }
    if (ctx->kind == PROCFS_PID_ROOT) return fmt(b, sz, "/");
    cpu_flags_t irq;
    if (ctx->kind == PROCFS_PID_CWD) {
        spinlock_acquire(&vfs_global_lock, &irq);
        int n = fmt(b, sz, "%s", subject->cwd);
        spinlock_release(&vfs_global_lock, irq);
        return n;
    }
    maps_writer_t map={.proc=subject,.buffer=b,.capacity=sz};
    read_maps(subject,&map);
    return map.used;
}

static int gen_pid_snapshot(char* b, int sz, int type, pid_t pid) {
    proc_snapshot_t ctx = {.buffer=b, .capacity=sz, .kind=type};
    return process_inspect(pid, inspect_process, &ctx);
}

static int gen_fd_snapshot(const procfs_info_t* info,int kind,unsigned fd,char* b,int sz) {
    proc_snapshot_t ctx={.buffer=b,.capacity=sz,.kind=kind,.fd=fd};
    return process_inspect(info->pid,inspect_process,&ctx);
}

static int gen_content(char* buf, int sz, int type, pid_t pid) {
    switch (type) {
        case PROCFS_CPUINFO:    return gen_cpuinfo(buf, sz);
        case PROCFS_MEMINFO:    return gen_meminfo(buf, sz);
        case PROCFS_UPTIME:     return gen_uptime(buf, sz);
        case PROCFS_VERSION:    return gen_version(buf, sz);
        case PROCFS_STAT:       return gen_stat(buf, sz);
        case PROCFS_PID_STATUS:
        case PROCFS_PID_MAPS:
        case PROCFS_PID_CMDLINE:
            return gen_pid_snapshot(buf, sz, type, pid);
        default: return 0;
    }
}

static vfs_node_t* alloc_child(vfs_fs_t* fs, const char* name, int flags,
                                int type, pid_t pid)
{
    vfs_node_t* n = kmalloc(sizeof(vfs_node_t));
    if (!n) return NULL;
    kmemset(n, 0, sizeof(vfs_node_t));
    kstrncpy(n->name, name, VFS_MAX_NAME - 1);
    n->flags = flags;
    n->fs = fs;
    procfs_info_t* info = kmalloc(sizeof(procfs_info_t));
    if (!info) { kfree(n); return NULL; }
    info->type = type;
    info->pid  = pid;
    info->fd   = 0;
    n->private_data = info;
    n->destructor = kfree;
    if (type==PROCFS_PID_MEM) n->size=0x80000000ULL;
    n->uid = 0;
    n->gid = 0;
    return n;
}

static int procfs_vfs_open(vfs_node_t* node) {
    const procfs_info_t* info=node->private_data;
    if (info && info->type==PROCFS_PID_MEM && info->pid!=process_get_current_pid())
        return ERR_PERM;
    return 0;
}

static int procfs_vfs_close(vfs_node_t* node) {
    (void)node;
    return 0;
}

/* Self-only and read-only, including when the file descriptor is inherited.
 * Read only a present user page; no target fault, swap-in or supervisor read.
 * The file position is the guest virtual address. A hole ends a partial read. */
static int64_t procfs_read_self_mem(const procfs_info_t* info,void* out,uint64_t count,uint64_t offset) {
    process_t* p=current_thread?current_thread->proc:NULL;
    if (!p || p->pid!=info->pid) return ERR_PERM;
    if (!count) return 0;
    if (offset<0x40000000ULL || offset>=0x80000000ULL) return ERR_FAULT;
    if (count>0x80000000ULL-offset) count=0x80000000ULL-offset;
    cpu_flags_t pt,vf;
    spinlock_acquire(&p->vma_lock,&vf);
    spinlock_acquire(&p->pt_lock,&pt);
    uint64_t copied=0;
    const vma_t* v=p->vmas;
    while (copied<count) {
        uint64_t at=offset+copied,phys;
        while (v && v->end<=at) v=v->next;
        if (v && v->start<=at && !(v->prot&1)) break;
        if (vmm_user_page_phys(p->cr3,at,&phys)) break;
        uint64_t page_left=PAGE_SIZE-(at&(PAGE_SIZE-1));
        uint64_t n=count-copied<page_left ? count-copied : page_left;
        kmemcpy((char*)out+copied,(const void*)PHYS_TO_VIRT(phys),n);
        copied+=n;
    }
    spinlock_release(&p->pt_lock,pt);
    spinlock_release(&p->vma_lock,vf);
    return copied ? (int64_t)copied : ERR_FAULT;
}

static int64_t procfs_vfs_read(vfs_node_t* node, void* buf,
                                uint64_t count, uint64_t offset)
{
    procfs_info_t* info = (procfs_info_t*)node->private_data;
    if (!info) return -1;
    if (info->type==PROCFS_PID_MEM) return procfs_read_self_mem(info,buf,count,offset);
    enum { PROC_SNAPSHOT_BYTES = 16384 };
    if (offset >= PROC_SNAPSHOT_BYTES || !count) return 0;
    char* tmp = kmalloc(PROC_SNAPSHOT_BYTES);
    if (!tmp) return ERR_NOMEM;
    int len = gen_content(tmp, PROC_SNAPSHOT_BYTES, info->type, info->pid);
    int64_t result = len < 0 ? len : 0;
    if (len > 0 && offset < (uint64_t)len) {
        uint64_t avail = (uint64_t)len - offset;
        if (count > avail) count = avail;
        kmemcpy(buf, tmp + offset, count);
        result = (int64_t)count;
    }
    kfree(tmp);
    return result;
}

static int64_t procfs_vfs_write(vfs_node_t* node, const void* buf,
                                 uint64_t count, uint64_t offset)
{
    (void)node; (void)buf; (void)count; (void)offset;
    return -1;
}

/* Collect only an identity under the process table lock. Allocating
 * the synthetic node may need memory reclaim and must be done afterward. */
struct cb_ctx {
    uint32_t skip;
    pid_t pid;
};

static void pid_dir_cb(process_t* p, void* arg) {
    struct cb_ctx* ctx = arg;
    if (ctx->pid) return;
    if (ctx->skip) { ctx->skip--; return; }
    ctx->pid = p->pid;
}

static int procfs_vfs_readdir_root(vfs_node_t* node, uint32_t index,
                                    vfs_node_t** out)
{
    if (index < PROC_STATIC_FILES) {
        int type = proc_ftypes[index];
        const char* name = proc_fnames[index];
        int flags = (type == PROCFS_SELF) ? VFS_FLAG_SYMLINK : 0;
        *out = alloc_child(node->fs, name, flags, type, 0);
        return *out ? 0 : -1;
    }
    struct cb_ctx ctx={.skip=index-PROC_STATIC_FILES,.pid=0};
    process_iterate(pid_dir_cb,&ctx);
    if (!ctx.pid) return ERR_NOENT;
    char pname[24];
    fmt(pname,sizeof pname,"%lu",ctx.pid);
    *out=alloc_child(node->fs,pname,OP_FILE_DIRECTORY,PROCFS_PID_DIR,ctx.pid);
    return *out ? ERR_OK : ERR_NOMEM;
}

static int procfs_vfs_readdir_pid(vfs_node_t* node, uint32_t index,
                                   vfs_node_t** out)
{
    procfs_info_t* info = (procfs_info_t*)node->private_data;
    if (!info) return -1;
    if (index < PID_ENTRIES) {
        int type = pid_ftypes[index];
        if (type==PROCFS_PID_EXE &&
            gen_pid_snapshot(NULL,0,PROCFS_PID_EXE,info->pid)<0) return ERR_NOENT;
        int flags = (type == PROCFS_PID_CWD || type == PROCFS_PID_ROOT || type == PROCFS_PID_EXE)
                    ? VFS_FLAG_SYMLINK : (type == PROCFS_PID_FDS ? OP_FILE_DIRECTORY : 0);
        *out = alloc_child(node->fs, pid_fnames[index], flags,
                           pid_ftypes[index], info->pid);
        return *out ? 0 : -1;
    }
    return -1;
}

static int procfs_vfs_readdir(vfs_node_t* node, uint32_t index,
                               vfs_node_t** out)
{
    procfs_info_t* info = (procfs_info_t*)node->private_data;
    if (!info) return -1;
    switch (info->type) {
        case PROCFS_ROOT:    return procfs_vfs_readdir_root(node, index, out);
        case PROCFS_PID_DIR: return procfs_vfs_readdir_pid(node, index, out);
        case PROCFS_PID_FDS: {
            int fd=gen_fd_snapshot(info,PROCFS_PID_FDS,index,NULL,0);
            if (fd<0) return fd;
            char name[16];
            fmt(name,sizeof name,"%d",fd);
            *out=alloc_child(node->fs,name,VFS_FLAG_SYMLINK,PROCFS_PID_FD_LINK,info->pid);
            if (!*out) return ERR_NOMEM;
            ((procfs_info_t*)(*out)->private_data)->fd=(unsigned)fd;
            return 0;
        }
        default: return -1;
    }
}

static int procfs_vfs_create(vfs_node_t* dir, const char* name, int is_dir) {
    (void)dir; (void)name; (void)is_dir;
    return -1;
}

static int procfs_vfs_unlink(vfs_node_t* dir, const char* name) {
    (void)dir; (void)name;
    return -1;
}

static int procfs_vfs_stat(vfs_node_t* node, vfs_stat_t* st) {
    procfs_info_t* info = (procfs_info_t*)node->private_data;
    if (info && info->type==PROCFS_PID_FD_LINK) {
        int result=gen_fd_snapshot(info,PROCFS_PID_FD_LINK,info->fd,NULL,0);
        if (result<0) return result;
    }
    if (info && info->type==PROCFS_PID_EXE) {
        int result=gen_pid_snapshot(NULL,0,PROCFS_PID_EXE,info->pid);
        if (result<0) return result;
    }
    st->size = node->size;
    st->inode = info ? ((uint64_t)info->pid<<16) | ((unsigned)info->type<<8) | info->fd : 0;
    st->mode  = 0444;
    if (node->flags & 1) st->mode = 0555;
    st->flags = node->flags;
    st->atime = 0;
    st->mtime = 0;
    st->ctime = 0;
    st->fs_flags = 0;
    st->uid  = node->uid;
    st->gid  = node->gid;
    return 0;
}

static int procfs_vfs_truncate(vfs_node_t* node, uint64_t size) {
    (void)node; (void)size;
    return ERR_PERM;
}

static int procfs_vfs_chmod(vfs_node_t* node, uint32_t mode) {
    (void)node; (void)mode;
    return ERR_PERM;
}

static int procfs_vfs_lock(vfs_node_t* node) {
    (void)node;
    return ERR_PERM;
}

static int procfs_vfs_unlock(vfs_node_t* node) {
    (void)node;
    return ERR_PERM;
}

static int procfs_vfs_rename(vfs_node_t* old_dir, const char* old_name,
                              vfs_node_t* new_dir, const char* new_name)
{
    (void)old_dir; (void)old_name; (void)new_dir; (void)new_name;
    return -1;
}

static int procfs_vfs_link(vfs_node_t* dir, const char* name, vfs_node_t* target) {
    (void)dir; (void)name; (void)target;
    return -1;
}

static int procfs_vfs_symlink(vfs_node_t* dir, const char* name, const char* target) {
    (void)dir; (void)name; (void)target;
    return -1;
}

static int procfs_vfs_readlink(vfs_node_t* node, char* buf, uint64_t size) {
    procfs_info_t* info = (procfs_info_t*)node->private_data;
    if (!info || !size || size > 0x7fffffff) return ERR_INVAL;
    if (info->type==PROCFS_PID_FD_LINK)
        return gen_fd_snapshot(info,PROCFS_PID_FD_LINK,info->fd,buf,(int)size);
    if (info->type == PROCFS_PID_CWD || info->type == PROCFS_PID_ROOT || info->type==PROCFS_PID_EXE)
        return gen_pid_snapshot(buf, (int)size, info->type, info->pid);
    if (info->type != PROCFS_SELF) return ERR_INVAL;
    pid_t pid = process_get_current_pid();
    return fmt(buf, (int)size, "/proc/%lu", pid);
}

static int procfs_vfs_ioctl(vfs_node_t* node, uint64_t request, void* argp) {
    (void)node; (void)request; (void)argp;
    return -1;
}

static vfs_file_ops_t procfs_ops = {
    .open     = procfs_vfs_open,
    .close    = procfs_vfs_close,
    .read     = procfs_vfs_read,
    .write    = procfs_vfs_write,
    .readdir  = procfs_vfs_readdir,
    .create   = procfs_vfs_create,
    .unlink   = procfs_vfs_unlink,
    .rename   = procfs_vfs_rename,
    .link     = procfs_vfs_link,
    .stat     = procfs_vfs_stat,
    .truncate = procfs_vfs_truncate,
    .chmod    = procfs_vfs_chmod,
    .lock     = procfs_vfs_lock,
    .unlock   = procfs_vfs_unlock,
    .symlink  = procfs_vfs_symlink,
    .readlink = procfs_vfs_readlink,
    .ioctl    = procfs_vfs_ioctl,
};

typedef struct {
    vfs_fs_t vfs_fs;
    vfs_node_t root_node;
    procfs_info_t root_info;
} procfs_fs_t;

static procfs_fs_t* procfs_fs = NULL;

err_t procfs_mount(void) {
    procfs_fs = kmalloc(sizeof(procfs_fs_t));
    if (!procfs_fs) return ERR_NOMEM;
    kmemset(procfs_fs, 0, sizeof(procfs_fs_t));

    kstrncpy(procfs_fs->vfs_fs.name, "procfs", sizeof(procfs_fs->vfs_fs.name) - 1);
    procfs_fs->vfs_fs.root = &procfs_fs->root_node;
    procfs_fs->vfs_fs.ops = &procfs_ops;
    procfs_fs->vfs_fs.read_only = 1;

    procfs_fs->root_info.type = PROCFS_ROOT;
    procfs_fs->root_info.pid  = 0;

    kmemset(&procfs_fs->root_node, 0, sizeof(procfs_fs->root_node));
    kstrncpy(procfs_fs->root_node.name, "/", VFS_MAX_NAME - 1);
    procfs_fs->root_node.flags = 1;
    procfs_fs->root_node.size = 0;
    procfs_fs->root_node.fs = &procfs_fs->vfs_fs;
    procfs_fs->root_node.private_data = &procfs_fs->root_info;

    err_t e = vfs_mount("/proc", &procfs_fs->vfs_fs);
    if (e) { kfree(procfs_fs); procfs_fs = NULL; return e; }

    kprintf("[PROCFS] Mounted at /proc\n");
    return ERR_OK;
}
