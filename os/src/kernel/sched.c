#include "kernel.h"
#include "sched.h"
#include "pmm.h"
#include "vmm.h"
#include "kmalloc.h"
#include "hal.h"
#include "hpet.h"
#include "watchdog.h"
#include "eventbus.h"
#include "process.h"
#include "sync.h"
#include "smp.h"
#include "apic.h"
#include "rcu.h"
#include "kernel_invariant.h"

_Static_assert(__builtin_offsetof(thread_t, rsp) == 0 &&
               __builtin_offsetof(thread_t, on_cpu) == 8, "switch_context ABI");

static int thread_on_cpu(const thread_t* t) {
    return __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE);
}

static void claim_thread(thread_t* t) {
    __atomic_store_n(&t->on_cpu, 1, __ATOMIC_RELEASE);
    t->state = THREAD_RUNNING;
}

struct thread_completion {
    spinlock_t lock;
    wait_queue_t waiters;
    unsigned refs;
    int done;
    int exit_code;
};

static void thread_completion_put(thread_completion_t* completion) {
    if (completion &&
        __atomic_sub_fetch(&completion->refs, 1, __ATOMIC_ACQ_REL) == 0)
        kfree(completion);
}

uint64_t next_thread_id = 1;
static uint64_t kernel_cr3 = 0;
static thread_t* idle_thr = NULL;  /* CPU 0 (BSP) idle thread */
static thread_t* all_threads_head = NULL;
static thread_t* all_threads_tail = NULL;
static uint32_t all_threads_count = 0;
static uint64_t sched_switch_count = 0;
static uint64_t sched_yield_count = 0;
volatile int sched_running = 0;
thread_t* current_thread_global = NULL;

static spinlock_t all_threads_lock;
spinlock_t sched_queue_lock;
static spinlock_t monotonic_sleep_lock;
/* One entry per blocked thread, ordered by deadline. All list mutation,
 * wake result selection, and runnable publication use sched_queue_lock. */
static thread_t* timed_wait_head;
static unsigned timed_wait_count;

static inline per_cpu_data_t* sched_pcp(void) {
    return per_cpu_data[smp_cpu_id()];
}

static void sched_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t result[4]) {
    asm volatile("cpuid" : "=a"(result[0]), "=b"(result[1]), "=c"(result[2]), "=d"(result[3])
                 : "a"(leaf), "c"(subleaf));
}

static void sched_capture_identity(cpu_identity_t* id) {
    uint32_t r[4], max_basic, max_ext;
    sched_cpuid(0, 0, r);
    max_basic = r[0];
    kmemcpy(id->vendor, &r[1], 4);
    kmemcpy(id->vendor + 4, &r[3], 4);
    kmemcpy(id->vendor + 8, &r[2], 4);
    id->vendor[12] = 0;
    if (max_basic >= 1) {
        sched_cpuid(1, 0, r);
        id->basic_ecx = r[2];
        id->basic_edx = r[3];
    }
    sched_cpuid(0x80000000, 0, r);
    max_ext = r[0];
    if (max_ext >= 0x80000001) {
        sched_cpuid(0x80000001, 0, r);
        id->extended_edx = r[3];
    }
    if (max_ext >= 0x80000004) {
        for (unsigned i = 0; i < 3; i++) {
            sched_cpuid(0x80000002 + i, 0, r);
            kmemcpy(id->model + 16 * i, r, sizeof r);
        }
        id->model[48] = 0;
        unsigned n = kstrlen(id->model), first = 0;
        while (first < n && id->model[first] == ' ') first++;
        while (n > first && id->model[n-1] == ' ') n--;
        for (unsigned i = first; i < n; i++) {
            unsigned char ch = (unsigned char)id->model[i];
            id->model[i-first] = ch >= 32 && ch < 127 ? (char)ch : '?';
        }
        id->model[n-first] = 0;
    }
    if (max_ext >= 0x80000006) {
        sched_cpuid(0x80000006, 0, r);
        id->l2_kb = r[2] >> 16;
    }
    if (!id->l2_kb && max_basic >= 4) {
        for (unsigned i = 0; i < 16; ++i) {
            sched_cpuid(4, i, r);
            unsigned type = r[0] & 31;
            if (!type) break;
            if (((r[0] >> 5) & 7) != 2 || (type != 1 && type != 3)) continue;
            uint64_t bytes = ((r[1] & 4095) + 1ULL) * (((r[1] >> 12) & 1023) + 1ULL) *
                             ((r[1] >> 22) + 1ULL) * (r[2] + 1ULL);
            id->l2_kb = (unsigned)(bytes / 1024);
            break;
        }
    }
}

/* IRQs are disabled locally at all ownership transitions. Account elapsed
 * guest time instead of timer samples: QEMU secondary CPUs can run using
 * reschedule IPIs with no local periodic scheduling tick. */
static void sched_account_to(per_cpu_data_t* pcp, const thread_t* next) {
    uint64_t seq = __atomic_load_n(&pcp->acct_seq, __ATOMIC_RELAXED);
    unsigned next_idle = next && next == pcp->idle_thread;
    unsigned was_idle = __atomic_load_n(&pcp->acct_idle, __ATOMIC_RELAXED);
    if (seq && next_idle == was_idle) return;
    __atomic_store_n(&pcp->acct_seq, seq + 1, __ATOMIC_SEQ_CST);
    if (!seq) sched_capture_identity(&pcp->identity);
    uint64_t now = hal_timer_get_ns();
    uint64_t from = __atomic_load_n(&pcp->acct_since_ns, __ATOMIC_RELAXED);
    if (seq && now >= from)
        __atomic_fetch_add(was_idle ? &pcp->acct_idle_ns : &pcp->acct_busy_ns,
                           now - from, __ATOMIC_RELAXED);
    __atomic_store_n(&pcp->acct_since_ns, now < from ? from : now, __ATOMIC_RELAXED);
    __atomic_store_n(&pcp->acct_idle, next_idle, __ATOMIC_RELAXED);
    __atomic_store_n(&pcp->acct_seq, seq + 2, __ATOMIC_RELEASE);
}

int sched_read_cpu(int cpu, sched_cpu_stats_t* out) {
    if (cpu < 0 || cpu >= smp_nr_cpus() || !out || !per_cpu_data[cpu] ||
        cpu_state[cpu] != CPU_STATE_ONLINE) return ERR_NOENT;
    per_cpu_data_t* pcp = per_cpu_data[cpu];
    for (unsigned retry = 0; retry < 16; retry++) {
        uint64_t seq = __atomic_load_n(&pcp->acct_seq, __ATOMIC_ACQUIRE);
        if (!seq || (seq & 1U)) continue;
        uint64_t busy = __atomic_load_n(&pcp->acct_busy_ns, __ATOMIC_RELAXED);
        uint64_t idle = __atomic_load_n(&pcp->acct_idle_ns, __ATOMIC_RELAXED);
        uint64_t from = __atomic_load_n(&pcp->acct_since_ns, __ATOMIC_RELAXED);
        unsigned idle_now = __atomic_load_n(&pcp->acct_idle, __ATOMIC_RELAXED);
        uint64_t now = hal_timer_get_ns();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (seq != __atomic_load_n(&pcp->acct_seq, __ATOMIC_RELAXED)) continue;
        if (now >= from) {
            if (idle_now) idle += now - from;
            else busy += now - from;
        }
        out->idle_ns = idle;
        out->busy_ns = busy;
        out->identity = pcp->identity;
        return 0;
    }
    return ERR_AGAIN;
}

/* Called after switch_context returns on the new thread's stack.
 * Finalizes the thread retired by this CPU, transitioning it from
 * THREAD_ZOMBIE to THREAD_TERMINATED so sched_reap_zombies() can
 * safely free its stack (now fully vacated by the context switch). */
static inline void sched_finalize_retiring(void) {
    per_cpu_data_t* pcp = sched_pcp();
    uint64_t retiring = pcp->retiring_thread;
    if (retiring) {
        pcp->retiring_thread = 0;
        ((thread_t*)(uintptr_t)retiring)->state = THREAD_TERMINATED;
    }
}

void all_threads_add(thread_t* t) {
    if (!t) return;
    cpu_flags_t flags;
    spinlock_acquire(&all_threads_lock, &flags);
    if (t->all_next || t->all_prev) { spinlock_release(&all_threads_lock, flags); return; }
    t->all_next = NULL;
    t->all_prev = all_threads_tail;
    if (all_threads_tail)
        all_threads_tail->all_next = t;
    else
        all_threads_head = t;
    all_threads_tail = t;
    all_threads_count++;
    spinlock_release(&all_threads_lock, flags);
}

static void all_threads_remove(thread_t* t) {
    if (t->all_prev)
        t->all_prev->all_next = t->all_next;
    else
        all_threads_head = t->all_next;
    if (t->all_next)
        t->all_next->all_prev = t->all_prev;
    else
        all_threads_tail = t->all_prev;
    t->all_next = NULL;
    t->all_prev = NULL;
    all_threads_count--;
}

void sched_foreach(void (*cb)(thread_t* t, void* ctx), void* ctx) {
    if (!cb) return;
    cpu_flags_t flags;
    spinlock_acquire(&all_threads_lock, &flags);
    thread_t* t = all_threads_head;
    while (t) {
        thread_t* next = t->all_next;
        cb(t, ctx);
        t = next;
    }
    spinlock_release(&all_threads_lock, flags);
}

uint32_t sched_thread_count(void) {
    cpu_flags_t flags;
    spinlock_acquire(&all_threads_lock, &flags);
    uint32_t count = all_threads_count;
    spinlock_release(&all_threads_lock, flags);
    return count;
}

void sched_reap_zombies(void) {
    /* Collect reap candidates under all_threads_lock, then process
     * outside the lock.  This avoids an ABBA deadlock: the guard-page
     * remap calls vmm_flush_tlb_page() which may send a cross-CPU IPI
     * and spin-wait for an ack.  If another CPU holds all_threads_lock
     * with IRQs off (spinlock_acquire disables interrupts), it can
     * never service the IPI → deadlock. */
#define MAX_REAP_BATCH 64
    thread_t* to_reap[MAX_REAP_BATCH];
    int n_reap = 0;

    cpu_flags_t flags;
    spinlock_acquire(&all_threads_lock, &flags);
    thread_t* t = all_threads_head;
    while (t && n_reap < MAX_REAP_BATCH) {
        thread_t* next = t->all_next;
        if (t->state == THREAD_TERMINATED && !thread_on_cpu(t) && t != idle_thr) {
            all_threads_remove(t);
            to_reap[n_reap++] = t;
        }
        t = next;
    }
    spinlock_release(&all_threads_lock, flags);

    /* Process outside the lock — guard-page remap may send TLB IPIs */
    for (int i = 0; i < n_reap; i++) {
        thread_t* rt = to_reap[i];
        if (rt->proc) process_detach_thread(rt);
        /* Safety net: ensure the thread is not on any run queue before
         * freeing its TCB and kernel stack.  If thread_exit() missed the
         * removal (e.g., the thread was stolen by sched_balance_push()),
         * we must dequeue it now — otherwise another CPU's pick_next()
         * will later return the freed TCB → switch_context loads corrupt
         * rsp from the reallocated memory → UAF crash. */
        if (rt->rq_next || rt->rq_prev)
            sched_remove_thread(rt);
        /* Completion is independent of the TCB/stack and may outlive both. */
        thread_completion_t* completion = rt->completion;
        thread_completion_put(completion);
        /* The bootstrap context does not own a PMM stack allocation. */
        if (!rt->block_phys) continue;
        uint64_t base = rt->block_phys;
        uint64_t guard_virt = PHYS_TO_VIRT(base + PAGE_SIZE);
        page_entry_t* guard = vmm_peek_pte(vmm_get_kernel_pml4(), guard_virt);
        if (!guard) {
            kpanic("Missing direct-map PTE for thread stack guard");
            continue;
        }
        *guard = rt->stack_guard_entry;
        vmm_flush_tlb_page(guard_virt);
        uint32_t pages = (rt->kernel_stack_size + PAGE_SIZE - 1) / PAGE_SIZE + 2;
        pmm_free_pages(base, pages);
    }
#undef MAX_REAP_BATCH
}

static int thread_queued_locked(const thread_t* t) {
    if (!t || t->priority < 0 || t->priority > THREAD_MAX_PRIO ||
        t->cpu_queue >= MAX_CPUS || !per_cpu_data[t->cpu_queue]) return 0;
    return t->rq_prev || t->rq_next ||
        per_cpu_data[t->cpu_queue]->rq_heads[t->priority] == t;
}

static int sched_add_thread_to_cpu_locked(thread_t* t, int cpu) {
    if (!t || t->priority < 0 || t->priority > THREAD_MAX_PRIO)
        return 0;
    if (cpu < 0 || cpu >= MAX_CPUS || !per_cpu_data[cpu] || t->timed_wait_key || thread_queued_locked(t))
        return 0;

    per_cpu_data_t* pcp = per_cpu_data[cpu];
    uint32_t prio = t->priority;

    thread_t* tail = (thread_t*)pcp->rq_tails[prio];
    if (tail) {
        tail->rq_next = t;
    } else {
        pcp->rq_heads[prio] = (void*)t;
        pcp->priority_bitmap[prio / 64] |= (1ULL << (prio % 64));
    }
    t->rq_prev = tail;
    t->rq_next = NULL;
    pcp->rq_tails[prio] = (void*)t;
    pcp->rq_counts[prio]++;
    pcp->rq_total++;
    t->cpu_queue = cpu;
    t->state = THREAD_READY;
    return 1;
}

static void sched_add_thread_to_cpu(thread_t* t,int cpu) {
    cpu_flags_t flags;
    spinlock_acquire(&sched_queue_lock,&flags);
    int added=sched_add_thread_to_cpu_locked(t,cpu);
    spinlock_release(&sched_queue_lock,flags);
    /* On emulated APs there may be no tick while another kernel thread
     * is running. A sampled "not idle" state cannot replace the kick. */
    if (added && cpu!=smp_cpu_id() && (cpu==0 || cpu_state[cpu]==CPU_STATE_ONLINE))
        smp_send_reschedule(cpu);
}

void sched_add_thread(thread_t* t) {
    if (!t) return;
    int cpu = smp_cpu_id();
    /* If the thread's affinity doesn't include the current CPU, find
     * the first allowed CPU and place it there.  This ensures threads
     * bound to a specific CPU via sched_set_thread_affinity actually
     * land on the right run queue.
     * If cpu_affinity is 0 (uninitialized / edge case), stay on the
     * current CPU rather than iterating an empty mask. */
    if (t->cpu_affinity != 0 && !(t->cpu_affinity & (1ULL << cpu))) {
        uint64_t mask = t->cpu_affinity;
        for (int c = 0; c < nr_cpus; c++) {
            if (mask & (1ULL << c)) { cpu = c; break; }
        }
    }
    sched_add_thread_to_cpu(t, cpu);
}

/* Place a thread directly on a specific CPU's run queue.
 * The caller must ensure the thread is not already queued. */
void sched_place_thread(thread_t* t, int cpu) {
    if (!t || cpu < 0 || cpu >= MAX_CPUS || !per_cpu_data[cpu])
        return;
    sched_add_thread_to_cpu(t, cpu);
}

static void sched_add_thread_locked(thread_t* t) {
    sched_add_thread_to_cpu_locked(t, smp_cpu_id());
}

static void sched_remove_thread_locked(thread_t* t) {
    if (!t) return;
    int cpu = t->cpu_queue;
    if (cpu < 0 || cpu >= MAX_CPUS || !per_cpu_data[cpu]) {
        return;
    }
    per_cpu_data_t* pcp = per_cpu_data[cpu];
    uint32_t prio = t->priority;

    thread_t* head = (thread_t*)pcp->rq_heads[prio];

    if (t->rq_prev == NULL && t->rq_next == NULL && head != t) {
        return;
    }

    if (t->rq_prev)
        t->rq_prev->rq_next = t->rq_next;
    else
        pcp->rq_heads[prio] = (void*)t->rq_next;

    if (t->rq_next)
        t->rq_next->rq_prev = t->rq_prev;
    else
        pcp->rq_tails[prio] = (void*)t->rq_prev;

    pcp->rq_counts[prio]--;
    pcp->rq_total--;

    if (pcp->rq_counts[prio] == 0)
        pcp->priority_bitmap[prio / 64] &= ~(1ULL << (prio % 64));

    t->rq_next = NULL;
    t->rq_prev = NULL;
}

void sched_remove_thread(thread_t* t) {
    if (!t) return;
    cpu_flags_t flags;
    spinlock_acquire(&sched_queue_lock, &flags);
    sched_remove_thread_locked(t);
    spinlock_release(&sched_queue_lock, flags);
}

/* Choose and claim under the queue lock: another CPU must not age, move,
 * or choose the TCB between removal from the queue and the actual switch. */
static thread_t* take_ready_locked(per_cpu_data_t* from, int cpu) {
    for (int group = 3; group >= 0; --group) {
        uint64_t priorities = from->priority_bitmap[group];
        while (priorities) {
            int bit = 63 - __builtin_clzll(priorities);
            priorities &= ~(1ULL << bit);
            int prio = group * 64 + bit;
            for (thread_t* t = from->rq_heads[prio]; t; t = t->rq_next) {
                if (t->state != THREAD_READY || thread_on_cpu(t) ||
                    (t->cpu_affinity ? !(t->cpu_affinity & (1ULL << cpu))
                                     : from->cpu_id != cpu))
                    continue;
                sched_remove_thread_locked(t);
                t->cpu_queue = cpu;
                claim_thread(t);
                return t;
            }
        }
    }
    return NULL;
}

/* Push one thread from this CPU's queue to an underloaded sibling.
 * Called from sched_timer_tick when this CPU is overloaded.
 * Uses try_acquire so it is safe in ISR context — skips if contended.
 * NOTE: `this_cpu` and `pcp` must come from the CACHED schedule() values. */
static void sched_balance_push(int this_cpu, per_cpu_data_t* pcp) {
    int ncpus = smp_enabled ? nr_cpus : 1;
    if (ncpus < 2) return;
    if (pcp->rq_total <= 1) return;

    /* Compute average load */
    uint32_t total = 0;
    for (int i = 0; i < ncpus; i++) {
        if (per_cpu_data[i])
            total += per_cpu_data[i]->rq_total;
    }
    uint32_t avg = total / ncpus;
    if (pcp->rq_total <= avg + 2) return;

    cpu_flags_t qflags;
    if (!spinlock_try_acquire(&sched_queue_lock,&qflags)) return;

    /* Lower numeric priorities can be moved first. A queue with only
     * pinned/running work at that priority must not hide later work. */
    const uint32_t source_load=pcp->rq_total;
    int low_prio=-1,target=-1;
    thread_t* t=NULL;
    for (int priority=1;priority<=THREAD_MAX_PRIO && !t;priority++) {
        for (thread_t* candidate=pcp->rq_heads[priority];candidate;candidate=candidate->rq_next) {
            if (candidate->state!=THREAD_READY || thread_on_cpu(candidate)) continue;
            uint64_t allowed=candidate->cpu_affinity&~(1ULL<<this_cpu);
            if (!allowed) continue;
            int best=-1;
            uint32_t best_load=0xffffffffU;
            for (int i=0;i<ncpus;i++) {
                if (!(allowed&(1ULL<<i)) || !per_cpu_data[i] ||
                    (i!=0 && cpu_state[i]!=CPU_STATE_ONLINE)) continue;
                uint32_t load=per_cpu_data[i]->rq_total;
                if (load<best_load) { best_load=load; best=i; }
            }
            if (best>=0 && best_load+2<source_load) {
                t=candidate; target=best; low_prio=priority;
                break;
            }
        }
    }

    if (!t) {
        spinlock_release(&sched_queue_lock, qflags);
        return;
    }

    /* Dequeue from local queue — handles both head and middle removal */
    if (t->rq_prev) {
        t->rq_prev->rq_next = t->rq_next;
    } else {
        pcp->rq_heads[low_prio] = (void*)t->rq_next;
    }
    if (t->rq_next) {
        t->rq_next->rq_prev = t->rq_prev;
    } else {
        pcp->rq_tails[low_prio] = (void*)t->rq_prev;
    }
    pcp->rq_counts[low_prio]--;
    pcp->rq_total--;
    if (pcp->rq_counts[low_prio] == 0)
        pcp->priority_bitmap[low_prio / 64] &= ~(1ULL << (low_prio % 64));
    t->rq_next = NULL;
    t->rq_prev = NULL;

    /* Add to target queue */
    per_cpu_data_t* tgt_pcp = per_cpu_data[target];
    uint32_t prio = t->priority;
    thread_t* tail = (thread_t*)tgt_pcp->rq_tails[prio];
    if (tail) {
        tail->rq_next = t;
    } else {
        tgt_pcp->rq_heads[prio] = (void*)t;
        tgt_pcp->priority_bitmap[prio / 64] |= (1ULL << (prio % 64));
    }
    t->rq_prev = tail;
    t->rq_next = NULL;
    tgt_pcp->rq_tails[prio] = (void*)t;
    tgt_pcp->rq_counts[prio]++;
    tgt_pcp->rq_total++;
    t->cpu_queue = target;

    spinlock_release(&sched_queue_lock,qflags);
    smp_send_reschedule(target);
}

static thread_t* pick_next(per_cpu_data_t* pcp) {
    int cpu = pcp->cpu_id;
    int ncpus = smp_enabled ? nr_cpus : 1;
    cpu_flags_t qflags;
    if (!spinlock_try_acquire(&sched_queue_lock,&qflags)) {
        /* A busy queue is not an empty queue. Keep the request pending so
         * an AP without a periodic tick retries instead of going to sleep. */
        __atomic_store_n(&pcp->need_reschedule,1,__ATOMIC_RELEASE);
        return pcp->idle_thread;
    }

    thread_t* next = take_ready_locked(pcp, cpu);
    for (int i = 1; !next && i < ncpus; ++i) {
        int other = (cpu + i) % ncpus;
        if (per_cpu_data[other] && cpu_state[other] == CPU_STATE_ONLINE)
            next = take_ready_locked(per_cpu_data[other], cpu);
    }
    spinlock_release(&sched_queue_lock, qflags);
    return next ? next : pcp->idle_thread;
}

void sched_set_kernel_cr3(uint64_t cr3) {
    kernel_cr3 = cr3;
}

static inline void sched_sync_current(thread_t* old, thread_t* next) {
    (void)old;
    current_thread = next;  /* macro: writes to per-CPU slot when CONFIG_SMP */
}

static inline void sched_check_stack(thread_t* t) {
    if (!t->kernel_stack) return;
    uint64_t rsp;
    asm volatile("mov %%rsp, %0" : "=r"(rsp));
    uint64_t base = (uint64_t)t->kernel_stack;
    uint64_t top = base + t->kernel_stack_size;
    /* Check for UNDERFLOW: if RSP is within 16 KB below the stack base,
     * the thread has overflowed its stack.  If RSP is far below the base
     * (e.g., the thread is running on a bootstrap stack during early init
     * before its own kernel stack is active), just warn — this is normal
     * during thread creation transitions. */
    if (rsp < base) {
        int64_t gap = base - rsp;
        if (gap <= (int64_t)t->kernel_stack_size) {
            kprintf("[SCHED] STACK OVERFLOW on thread '%s' (id=0x%llx): "
                    "rsp=0x%llx stack=[0x%llx-0x%llx) gap=%lld\n",
                    t->name, t->id, rsp, base, top, gap);
            kpanic("Kernel stack overflow detected");
        } else if (gap <= 0x100000) {
            kprintf("[SCHED] WARNING: thread '%s' (id=0x%llx) "
                    "rsp=0x%llx outside stack=[0x%llx-0x%llx) gap=%lld\n",
                    t->name, t->id, rsp, base, top, gap);
        }
    }
    /* Check for near-bottom: within 256 bytes of the base */
    if (rsp >= base && rsp - base < 256) {
        kprintf("[SCHED] WARNING: thread '%s' (id=0x%llx) "
                "has only %llu bytes of stack remaining\n",
                t->name, t->id, rsp - base);
    }
}

void schedule(void) {
    /* Pin the execution context before taking any per-CPU pointers.
     * A timer interrupt here used to be able to move this stack to
     * another CPU while this invocation retained pointers to the old CPU. */
    cpu_flags_t flags = hal_save_irq();
    int sched_cpu = smp_cpu_id();
    /* Diagnostics: validate current_thread's kernel stack.
     * Only runs on first invocation per context switch (before invariant checks). */
    {   uint64_t _rs;
        asm volatile("mov %%rsp, %0" : "=r"(_rs));
        thread_t* _ct = current_thread;
        if (_ct && _ct->kernel_stack &&
            (uint64_t)_ct > 0xFFFF800000000000ULL &&
            (_rs < (uint64_t)_ct->kernel_stack || _rs > (uint64_t)_ct->kernel_stack + _ct->kernel_stack_size)) {
            kprintf("\n[SCHED STACK] rsp=%p cur='%s' id=0x%llx state=%d "
                    "stack=[%p-%p) rq_prev=%p rq_next=%p\n",
                    (void*)_rs, _ct->name, _ct->id, _ct->state,
                    (void*)_ct->kernel_stack,
                    (void*)((uint64_t)_ct->kernel_stack + _ct->kernel_stack_size),
                    _ct->rq_prev, _ct->rq_next);
        }
    }
    if (sched_cpu < 0 || sched_cpu >= MAX_CPUS) {
        static const char _msg[] = "\n[SCHED FATAL] smp_cpu_id=";
        for (const char* _p = _msg; *_p; _p++) kputchar(*_p);
        kputchar('0' + (sched_cpu > 9 ? 0 : (sched_cpu < 0 ? '-' : sched_cpu % 10)));
        kputchar('\n');
        asm volatile("cli; 1: hlt; jmp 1b");
    }
    per_cpu_data_t* pcp = per_cpu_data[sched_cpu];
    if (!pcp || pcp->cpu_id != sched_cpu) {
        kprintf("\n[SCHED FATAL] per_cpu_data[%d]=%p cpu_id=%d\n",
                sched_cpu, (void*)pcp, pcp ? pcp->cpu_id : -1);
        asm volatile("cli; 1: hlt; jmp 1b");
    }

    if (!sched_running || !pcp->cpu_thread) {
        hal_restore_irq(flags);
        return;
    }

    /* A new kernel thread may have bypassed schedule()'s resumed path. */
    sched_finalize_retiring();

    /* Report RCU quiescent state — every context switch is a QS */
    rcu_quiescent_state();

    /* Clear watchdog stuck flag — any context switch proves forward
     * progress, clearing any false-positive NMI stuck detection from
     * boot (before the idle thread was recognized). */
    watchdog_clear_stuck();

    kernel_validate_invariants();

    /* Check for expired sleepers every ~10ms via RDTSC — on KVM SMP,
     * APIC/PIT timer interrupts can stop after AP bring-up, freezing
     * hal_timer_get_ticks().  RDTSC always advances.
     * Uses per-CPU last_check_rdtsc (not a shared static) to avoid
     * races between vCPUs on TCG. */
    {
        uint64_t now = rdtsc();
        uint64_t interval = tsc_khz * 10;
        if (now - pcp->last_check_rdtsc >= interval || pcp->last_check_rdtsc == 0) {
            pcp->last_check_rdtsc = now;
            (void)check_sleepers();
        }
    }

    /* Periodic load balancing (~100ms) via RDTSC */
    {
        uint64_t now = rdtsc();
        if (now - pcp->last_balance_rdtsc > (uint64_t)tsc_khz * 100) {
            pcp->last_balance_rdtsc = now;
            sched_balance_push(sched_cpu, pcp);
        }
    }
    __atomic_store_n(&pcp->need_reschedule,0,__ATOMIC_RELEASE);

    /* Use pcp->cpu_thread directly to avoid redundant smp_cpu_id() calls
     * from the current_thread macro — on TCG with reduced nr_cpus,
     * smp_cpu_id() can return 0 for a CPU whose APIC ID is not in the
     * cpu_info array, causing reads/writes to the wrong per-CPU slot. */
    thread_t* cur = (thread_t*)pcp->cpu_thread;

    sched_check_stack(cur);

    thread_t* next = pick_next(pcp);

    if (next == cur ||
        (next == pcp->idle_thread && cur->state == THREAD_RUNNING &&
         (!cur->cpu_affinity || (cur->cpu_affinity & (1ULL << sched_cpu))))) {
        cur->time_slice_remaining = THREAD_TIME_SLICE;
        hal_restore_irq(flags);
        return;
    }

    if (cur->state == THREAD_RUNNING &&
        cur != (thread_t*)pcp->idle_thread) {
        cur->state = THREAD_READY;
        cur->priority = cur->base_priority;
        cur->age_ticks = 0;
        sched_add_thread(cur);
    }

    /* Validate next pointer — catch UAF / non-canonical before GP */
    if ((uint64_t)next < 0xFFFF800000000000ULL || (uint64_t)next >= 0xFFFFFFFFFFFFF000ULL) {
        kprintf("[SCHED] FATAL: next=%p (non-canonical or NULL) cpu=%d\n", (void*)next, sched_cpu);
        kprintf("[SCHED] cur=%p idle=%p\n", (void*)cur, (void*)pcp->idle_thread);
        kprintf("[SCHED] pcp->rq_heads[0..3]=%p %p %p %p\n",
                (void*)pcp->rq_heads[0], (void*)pcp->rq_heads[1],
                (void*)pcp->rq_heads[2], (void*)pcp->rq_heads[3]);
        kpanic("pick_next returned invalid thread pointer");
    }

    /* Validate next->rsp is within its own kernel stack — catch TCB
     * field corruption (from UAF or stack overflow) before switch_context
     * loads garbage RSP and jumps to a random address. */
    if (next->kernel_stack) {
        uint64_t ns_base = (uint64_t)next->kernel_stack;
        uint64_t ns_top  = ns_base + next->kernel_stack_size;
        if (next->rsp < ns_base || next->rsp >= ns_top) {
            kprintf("[SCHED] FATAL: next='%s' rsp=%p outside stack=[%p-%p) cpu=%d\n",
                    next->name, (void*)next->rsp, (void*)ns_base, (void*)ns_top, sched_cpu);
            kprintf("[SCHED] cur='%s' state=%d idle=%p next->state=%d\n",
                    cur->name, cur->state, (void*)pcp->idle_thread, next->state);
            kpanic("next->rsp corrupted before switch_context");
        }
    }
    uint64_t target_cr3 = next->cr3 ? next->cr3 : kernel_cr3;
    if (target_cr3) {
        asm volatile("mov %0, %%cr3" : : "r"(target_cr3) : "memory");
    }

    thread_t* old = cur;
    sched_account_to(pcp, next);
    pcp->cpu_thread = next;
    claim_thread(next);
    next->time_slice_remaining = THREAD_TIME_SLICE;
    __atomic_fetch_add(&pcp->context_switches, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&sched_switch_count, 1, __ATOMIC_RELAXED);

    uint64_t kstack_top = (uint64_t)next->kernel_stack + next->kernel_stack_size;
    hal_set_kernel_stack(kstack_top);

    switch_context(&old, (thread_t**)&pcp->cpu_thread);

    /* Finalize any thread retired on this CPU — the previous thread's
     * stack is now fully vacated.  This is reached when a preempted or
     * yielded thread is switched back to. */
    sched_finalize_retiring();

    hal_restore_irq(flags);
}

void thread_yield(void) {
    sched_yield_count++;
    cpu_flags_t flags = hal_save_irq();
    current_thread->time_slice_remaining = 0;
    schedule();
    hal_restore_irq(flags);
}

thread_t* thread_alloc(void) {
    uint32_t stack_pages = (THREAD_STACK_SIZE + PAGE_SIZE - 1) / PAGE_SIZE;
    /* Every reclaimable thread has the same contiguous layout:
     * [TCB] [guard] [kernel stack]. PMM must return a contiguous run. */
    uint64_t base = pmm_alloc_pages(stack_pages + 2);
    if (!base) return NULL;

    uint64_t guard_virt = PHYS_TO_VIRT(base + PAGE_SIZE);
    page_entry_t* guard = vmm_peek_pte(vmm_get_kernel_pml4(), guard_virt);
    if (!guard || !(*guard & PAGE_PRESENT)) {
        pmm_free_pages(base, stack_pages + 2);
        return NULL;
    }

    thread_t* tcb = (thread_t*)PHYS_TO_VIRT(base);
    tcb->block_phys = base;
    tcb->kernel_stack = (void*)PHYS_TO_VIRT(base + 2 * PAGE_SIZE);
    tcb->kernel_stack_size = THREAD_STACK_SIZE;
    tcb->stack_guard_entry = *guard;
    *guard = 0;
    vmm_flush_tlb_page(guard_virt);
    tcb->completion = NULL;
    return tcb;
}

static thread_t* thread_create_internal(void (*func)(void*), void* arg,
                                        int priority, const char* name,
                                        thread_completion_t* completion) {
    thread_t* tcb = thread_alloc();
    if (!tcb) return NULL;
    uint64_t* sp = (uint64_t*)((uint8_t*)tcb->kernel_stack + tcb->kernel_stack_size);

    *(--sp) = (uint64_t)thread_trampoline;
    *(--sp) = (uint64_t)func;       /* r15 = func */
    *(--sp) = (uint64_t)arg;        /* r14 = arg */
    *(--sp) = 0;                    /* r13 = 0 (unused callee-saved) */
    *(--sp) = 0;                    /* r12 = 0 (unused callee-saved) */
    *(--sp) = 0;                    /* rbp = 0 (unused callee-saved) */
    *(--sp) = 0;                    /* rbx = 0 (unused callee-saved) */

    tcb->id = __sync_fetch_and_add(&next_thread_id, 1);
    tcb->rsp = (uint64_t)sp;
    tcb->cr3 = 0;
    tcb->state = THREAD_CREATED;
    tcb->base_priority = tcb->priority = (priority < 0 || priority > THREAD_MAX_PRIO) ? THREAD_DEF_PRIO : priority;
    tcb->time_slice_remaining = 0;
    tcb->age_ticks = 0;
    tcb->cpu_affinity = 0xFF;  /* allow all CPUs by default (up to 8) */
    kstrncpy(tcb->name, name ? name : "thread", THREAD_NAME_MAX - 1);
    tcb->completion = completion;

    all_threads_add(tcb);

    return tcb;
}

thread_t* thread_create(void (*func)(void*), void* arg,
                        int priority, const char* name) {
    return thread_create_internal(func, arg, priority, name, NULL);
}

thread_t* thread_create_joinable(void (*func)(void*), void* arg,
                                 int priority, const char* name,
                                 thread_completion_t** out) {
    if (!out || *out || !func) return NULL;
    thread_completion_t* completion = kmalloc(sizeof(*completion));
    if (!completion) return NULL;
    spinlock_init(&completion->lock, "thread-completion");
    wait_queue_init(&completion->waiters);
    completion->done = 0;
    completion->exit_code = 0;
    completion->refs = 2; /* creator and target */
    thread_t* t = thread_create_internal(func, arg, priority, name, completion);
    if (!t) { kfree(completion); return NULL; }
    *out = completion;
    return t;
}

void thread_exit(int exit_code) {
    if (!current_thread) return;

    cpu_flags_t flags = hal_save_irq();
    /* Finalize any prior retiring thread on this CPU first (before
     * publishing a new one).  After the switch_context below,
     * execution continues wherever the target thread was last
     * preempted — NOT at the next line — so the finalize must be
     * called from schedule(), the idle loop, or the next thread_exit. */
    sched_finalize_retiring();

    /* Remove from any run queue before setting ZOMBIE — the thread might
     * have been stolen by sched_balance_push() while READY on another CPU.
     * If it stays in a foreign run queue, that CPU's pick_next() will later
     * return a freed TCB → UAF → crash (wrong RSP restored on context switch). */
    sched_remove_thread(current_thread);
    current_thread->state = THREAD_ZOMBIE;
    thread_completion_t* completion = current_thread->completion;
    if (completion) {
        cpu_flags_t completion_flags;
        spinlock_acquire(&completion->lock, &completion_flags);
        completion->exit_code = exit_code;
        completion->done = 1;
        /* Publish status and wake while holding the same condition lock
         * that join uses to atomically install its waiter. */
        sched_wake(&completion->waiters);
        spinlock_release(&completion->lock, completion_flags);
    }

    per_cpu_data_t* pcp_exit = sched_pcp();
    thread_t* next = pick_next(pcp_exit);
    if (!next) {
        kpanic("No thread to schedule after thread exit!");
    }
    thread_t* old = (thread_t*)pcp_exit->cpu_thread;

    /* Publish the retiring thread before switch_context — the reaper
     * on another CPU won't free the stack until finalize sets TERMINATED
     * (after the context switch has fully vacated the old stack). */
    pcp_exit->retiring_thread = (uint64_t)(uintptr_t)old;

    sched_account_to(pcp_exit, next);
    __atomic_fetch_add(&pcp_exit->context_switches, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&sched_switch_count, 1, __ATOMIC_RELAXED);
    pcp_exit->cpu_thread = next;
    claim_thread(next);
    next->time_slice_remaining = THREAD_TIME_SLICE;

    uint64_t target_cr3 = next->cr3 ? next->cr3 : kernel_cr3;
    if (target_cr3) {
        asm volatile("mov %0, %%cr3" : : "r"(target_cr3) : "memory");
    }

    hal_set_kernel_stack((uint64_t)next->kernel_stack + next->kernel_stack_size);

    sched_check_stack(old);

    /* NOTE: switch_context below NEVER returns here — execution
     * continues wherever the target thread was last saved (e.g., in
     * schedule() after its own switch_context call, or in
     * thread_trampoline for brand-new threads).  The ZOMBIE→TERMINATED
     * transition happens from sched_finalize_retiring() in schedule(),
     * idle_thread(), or the next thread_exit() on this CPU. */
    switch_context(&old, (thread_t**)&pcp_exit->cpu_thread);
    hal_restore_irq(flags);
}

void thread_sleep(uint64_t ms) {
    if (!current_thread) return;
    /* Use RDTSC for the wakeup deadline — this is critical on KVM SMP
     * where the PIT/APIC timer stops delivering interrupts after AP
     * bring-up, causing hal_timer_get_ticks() to freeze.  RDTSC always
     * advances regardless of timer hardware state. */
    uint64_t wake_rdtsc = rdtsc() + ms * tsc_khz;
    cpu_flags_t flags = hal_save_irq();
    current_thread->wakeup_rdtsc = wake_rdtsc;
    current_thread->wakeup_tick = 0;
    current_thread->state = THREAD_SLEEPING;
    current_thread->time_slice_remaining = 0;
    schedule();
    hal_restore_irq(flags);
}

/* Match userspace CLOCK_MONOTONIC when HPET is available. RDTSC is
 * still the escape for systems with no stable independent platform clock. */
void thread_sleep_monotonic(uint64_t ns) {
    if (!ns || !current_thread) return;
    if (!hpet_present) {
        thread_sleep((ns - 1) / 1000000 + 1);
        return;
    }
    const void* key = &current_thread->wakeup_tick;
    uint64_t deadline = hal_timer_get_ns() + ns;
    cpu_flags_t flags;
    spinlock_acquire(&monotonic_sleep_lock, &flags);
    (void)sched_block_until_unlock(key, deadline, &monotonic_sleep_lock, flags);
}

void thread_join_discard(thread_completion_t** handle) {
    if (!handle) return;
    thread_completion_t* completion = *handle;
    *handle = NULL;
    thread_completion_put(completion);
}

err_t thread_join(thread_completion_t** handle, int* exit_code) {
    if (!handle || !*handle || !current_thread) return ERR_INVAL;
    thread_completion_t* completion = *handle;
    if (completion == current_thread->completion) return ERR_INVAL;
    for (;;) {
        cpu_flags_t flags;
        spinlock_acquire(&completion->lock, &flags);
        if (completion->done) {
            int code = completion->exit_code;
            spinlock_release(&completion->lock, flags);
            if (exit_code) *exit_code = code;
            thread_join_discard(handle);
            return ERR_OK;
        }
        sched_block_unlock(&completion->waiters, &completion->lock, flags);
    }
}

void wait_queue_init(wait_queue_t* wq) {
    if (!wq) return;
    wq->waiters = NULL;
    wq->count = 0;
    spinlock_init(&wq->lock, "wq");
}

void sched_block(wait_queue_t* wq) {
    if (!wq || !current_thread) return;

    cpu_flags_t flags;
    spinlock_acquire(&wq->lock, &flags);
    if (current_thread->state == THREAD_READY || current_thread->state == THREAD_RUNNING) {
        sched_remove_thread(current_thread);
    }
    current_thread->state = THREAD_BLOCKED;
    current_thread->wq_next = wq->waiters;
    wq->waiters = current_thread;
    wq->count++;
    spinlock_release(&wq->lock, flags);

    schedule();
}

/* Publish the waiter before releasing the producer's condition lock, so
 * a transition from empty/full cannot lose the corresponding wakeup. */
void sched_block_unlock(wait_queue_t* wq, spinlock_t* condition, cpu_flags_t flags) {
    thread_t* self = current_thread;
    if (!self) {
        spinlock_release(condition, flags);
        return;
    }
    cpu_flags_t queue_flags;
    spinlock_acquire(&wq->lock, &queue_flags);
    if (self->state == THREAD_READY || self->state == THREAD_RUNNING)
        sched_remove_thread(self);
    self->state = THREAD_BLOCKED;
    self->wq_next = wq->waiters;
    wq->waiters = self;
    wq->count++;
    spinlock_release(&wq->lock, queue_flags);
    spinlock_release(condition, 0);
    schedule();
    hal_restore_irq(flags);
}

void sched_wake(wait_queue_t* wq) {
    if (!wq) return;

    cpu_flags_t flags;
    spinlock_acquire(&wq->lock, &flags);
    while (wq->waiters) {
        thread_t* t = wq->waiters;
        wq->waiters = t->wq_next;
        wq->count--;
        t->wq_next = NULL;

        t->state = THREAD_READY;
        t->priority = t->base_priority;
        t->time_slice_remaining = THREAD_TIME_SLICE;
        t->age_ticks = 0;

        sched_add_thread(t);
    }
    spinlock_release(&wq->lock, flags);
}

void sched_wake_one(wait_queue_t* wq) {
    if (!wq) return;

    cpu_flags_t flags;
    spinlock_acquire(&wq->lock, &flags);
    thread_t* t = wq->waiters;
    if (!t) {
        spinlock_release(&wq->lock, flags);
        return;
    }
    wq->waiters = t->wq_next;
    wq->count--;
    t->wq_next = NULL;

    t->state = THREAD_READY;
    t->priority = t->base_priority;
    t->time_slice_remaining = THREAD_TIME_SLICE;
    t->age_ticks = 0;

    sched_add_thread(t);
    spinlock_release(&wq->lock, flags);
}

static void timed_unlink_locked(thread_t** link) {
    thread_t* t = *link;
    *link = t->timed_wait_next;
    t->timed_wait_next = NULL;
    t->timed_wait_key = NULL;
    __atomic_sub_fetch(&timed_wait_count, 1, __ATOMIC_RELAXED);
}

static void timed_cancel_thread_locked(thread_t* t) {
    if (!t->timed_wait_key) return;
    for (thread_t** link = &timed_wait_head; *link; link = &(*link)->timed_wait_next) {
        if (*link != t) continue;
        timed_unlink_locked(link);
        return;
    }
}

err_t sched_block_until_unlock(const void* key, uint64_t deadline,
                               spinlock_t* condition, cpu_flags_t flags) {
    thread_t* self = current_thread;
    if (!self) {
        spinlock_release(condition, flags);
        return ERR_BUSY;
    }
    cpu_flags_t qflags;
    spinlock_acquire(&sched_queue_lock, &qflags);
    if (sched_deadline_reached(hal_timer_get_ns(), deadline)) {
        spinlock_release(&sched_queue_lock, qflags);
        spinlock_release(condition, flags);
        return ERR_TIMEOUT;
    }
    if (self->state == THREAD_READY || self->state == THREAD_RUNNING)
        sched_remove_thread_locked(self);
    self->state = THREAD_BLOCKED;
    self->timed_wait_key = key;
    self->timed_wait_deadline = deadline;
    self->timed_wait_result = ERR_TIMEOUT;
    thread_t** link = &timed_wait_head;
    while (*link && sched_deadline_reached(deadline, (*link)->timed_wait_deadline))
        link = &(*link)->timed_wait_next;
    self->timed_wait_next = *link;
    *link = self;
    __atomic_add_fetch(&timed_wait_count, 1, __ATOMIC_RELAXED);
    spinlock_release(&sched_queue_lock, qflags);
    spinlock_release(condition, 0);
    schedule();
    err_t result = self->timed_wait_result;
    hal_restore_irq(flags);
    return result;
}

/* The key is identity only. Unlink before queueing, so future timer or
 * unlock visits cannot wake this same instance, or retain the old key. */
static void timed_finish_locked(thread_t** link, err_t result, uint64_t* cpu_mask) {
    thread_t* t = *link;
    timed_unlink_locked(link);
    t->timed_wait_result = result;
    if (t->state != THREAD_BLOCKED) return;

    int cpu = -1;
    uint64_t allowed = t->cpu_affinity;
    /* Prefer the previous CPU if it is still online. Hotplug publishes
     * GOING_DOWN before draining its run queue under this same lock. */
    int last = t->cpu_queue;
    if (last < nr_cpus && per_cpu_data[last] &&
        (last == 0 || cpu_state[last] == CPU_STATE_ONLINE) &&
        (!allowed || (allowed & (1ULL << last))))
        cpu = last;
    for (int c = 0; cpu < 0 && c < nr_cpus; ++c) {
        if (per_cpu_data[c] && (c == 0 || cpu_state[c] == CPU_STATE_ONLINE) &&
            (!allowed || (allowed & (1ULL << c))))
            cpu = c;
    }
    /* If all allowed CPUs are parked, preserve affinity and the completed
     * result; the thread can resume when an allowed CPU comes online. */
    for (int c = 0; cpu < 0 && c < nr_cpus; ++c) {
        if (per_cpu_data[c] && (!allowed || (allowed & (1ULL << c))))
            cpu = c;
    }
    if (cpu < 0) cpu = smp_cpu_id();
    t->priority = t->base_priority;
    t->time_slice_remaining = THREAD_TIME_SLICE;
    t->age_ticks = 0;
    sched_add_thread_to_cpu_locked(t, cpu);
    per_cpu_data[cpu]->need_reschedule = 1;
    if (cpu == 0 || cpu_state[cpu] == CPU_STATE_ONLINE)
        *cpu_mask |= 1ULL << cpu;
}

static void timed_kick_cpus(uint64_t mask) {
    mask &= ~(1ULL << smp_cpu_id());
    while (mask) {
        int cpu = __builtin_ctzll(mask);
        mask &= mask - 1;
        smp_send_reschedule(cpu);
    }
}

void sched_wake_timed(const void* key) {
    if (!__atomic_load_n(&timed_wait_count, __ATOMIC_RELAXED)) return;
    cpu_flags_t flags;
    uint64_t cpus = 0;
    spinlock_acquire(&sched_queue_lock, &flags);
    uint64_t now = hal_timer_get_ns();
    thread_t** link = &timed_wait_head;
    while (*link) {
        if ((*link)->timed_wait_key != key) {
            link = &(*link)->timed_wait_next;
            continue;
        }
        err_t result = sched_deadline_reached(now, (*link)->timed_wait_deadline)
            ? ERR_TIMEOUT : ERR_OK;
        timed_finish_locked(link, result, &cpus);
    }
    spinlock_release(&sched_queue_lock, flags);
    timed_kick_cpus(cpus);
}

#ifdef KERNEL_SELF_TEST
unsigned sched_test_timed_waiters(const void* key) {
    unsigned count = 0;
    cpu_flags_t flags;
    spinlock_acquire(&sched_queue_lock, &flags);
    for (thread_t* t = timed_wait_head; t; t = t->timed_wait_next)
        count += t->timed_wait_key == key;
    spinlock_release(&sched_queue_lock, flags);
    return count;
}
#endif

static int check_timed_waiters(void) {
    if (!__atomic_load_n(&timed_wait_count, __ATOMIC_RELAXED)) return 0;
    cpu_flags_t flags;
    if (!spinlock_try_acquire(&sched_queue_lock, &flags)) return 0;
    uint64_t cpus = 0;
    int woken = 0;
    uint64_t now = hal_timer_get_ns();
    while (timed_wait_head && sched_deadline_reached(now, timed_wait_head->timed_wait_deadline)) {
        timed_finish_locked(&timed_wait_head, ERR_TIMEOUT, &cpus);
        ++woken;
    }
    spinlock_release(&sched_queue_lock, flags);
    timed_kick_cpus(cpus);
    return woken;
}

int check_sleepers(void) {
    int woken = check_timed_waiters();
    uint64_t now = hal_timer_get_ticks(), remote=0;

    cpu_flags_t flags;
    if (!spinlock_try_acquire(&all_threads_lock, &flags))
        return woken;  /* Another CPU holds the lock; skip ordinary sleepers. */

    thread_t* t = all_threads_head;
    while (t) {
        thread_t* next = t->all_next;
        /* Wake on RDTSC deadline (primary) or tick deadline (fallback).
         * RDTSC-based wakeup is essential on KVM SMP where PIT/APIC
         * timer interrupts stop after AP bring-up, freezing timer_ticks. */
        int expired = 0;
        if (t->state == THREAD_SLEEPING && t->wakeup_rdtsc > 0 && rdtsc() >= t->wakeup_rdtsc)
            expired = 1;
        if (t->state == THREAD_SLEEPING && t->wakeup_rdtsc == 0 && t->wakeup_tick > 0 && t->wakeup_tick <= now)
            expired = 1;
        if (expired) {
            /* Wake on the CPU where the thread was last running */
            int target_cpu = t->cpu_queue;
            int this_cpu = smp_cpu_id();
            cpu_flags_t qflags;
            if (!spinlock_try_acquire(&sched_queue_lock, &qflags)) {
                /* Contended: try again next tick */
                t = next;
                continue;
            }
            t->state = THREAD_READY;
            t->priority = t->base_priority;
            t->time_slice_remaining = THREAD_TIME_SLICE;
            t->age_ticks = 0;
            if (target_cpu != this_cpu && target_cpu >= 0 && target_cpu < nr_cpus
                && per_cpu_data[target_cpu]) {
                sched_add_thread_to_cpu_locked(t, target_cpu);
                if (target_cpu==0 || cpu_state[target_cpu]==CPU_STATE_ONLINE)
                    remote|=1ULL<<target_cpu;
            } else {
                sched_add_thread_to_cpu_locked(t, this_cpu);
                sched_pcp()->need_reschedule = 1;
            }
            spinlock_release(&sched_queue_lock, qflags);
            woken++;
        }
        t = next;
    }
    spinlock_release(&all_threads_lock,flags);
    timed_kick_cpus(remote);
    return woken;
}

/* Called from ISR assembly — checks if the current CPU needs rescheduling */
int sched_isr_check(void) {
    return __atomic_load_n(&sched_pcp()->need_reschedule,__ATOMIC_ACQUIRE)!=0;
}

static void idle_poll_halt(per_cpu_data_t* pcp) {
    /* Inspect work with IRQs disabled. A remote enqueue publishes work
     * before its IPI, and STI's interrupt shadow covers the HLT instruction. */
    asm volatile("cli" ::: "memory");
    if (__atomic_load_n(&pcp->need_reschedule,__ATOMIC_ACQUIRE)) return;
    int cpu=pcp->cpu_id;
    if ((cpu==0 || cpu_state[cpu]==CPU_STATE_ONLINE) &&
        __atomic_load_n(&pcp->rq_total,__ATOMIC_ACQUIRE)>0) {
        __atomic_store_n(&pcp->need_reschedule,1,__ATOMIC_RELEASE);
        return;
    }
    asm volatile("sti; hlt; cli" ::: "memory");
}

void idle_thread(void* arg) {
    (void)arg;
    int this_cpu = smp_cpu_id();
    int has_mwait = hal_cpu_has_mwait();
    for (;;) {
        /* Finalize any thread retired on this CPU since the last idle
         * iteration.  Catches threads whose context switch ended in
         * thread_trampoline (brand-new threads) where the schedule()
         * after-switch path is not reached. */
        sched_finalize_retiring();
        /* Check if this CPU has been offlined.  If so, park in a HLT loop
         * until the BSP sets cpu_state back to ONLINE and sends a
         * reschedule IPI to wake us. */
        if (this_cpu != 0 && cpu_state[this_cpu] == CPU_STATE_OFFLINE) {
            while (cpu_state[this_cpu] == CPU_STATE_OFFLINE) {
                /* Report RCU QS even while parked */
                rcu_quiescent_state();
                watchdog_clear_stuck();
                { per_cpu_data_t* pcp_ = sched_pcp(); if (pcp_->need_reschedule) schedule(); }
                { per_cpu_data_t* pcp_ = sched_pcp(); idle_poll_halt(pcp_); }
            }
            /* Wake up from park: the BSP set us ONLINE — fall through to
             * normal idle loop. */
        }

        /* APs now also run check_sleepers and sched_reap_zombies
         * (they use all_threads_lock — a proper spinlock — so
         * concurrent access is safe).  watchdog_flush stays on
         * BSP only (uses raw CLI/STI, not SMP-safe).
         * eventbus_dispatch also stays on BSP (CLI/STI lock). */
        if (check_sleepers()) schedule();
        sched_reap_zombies();
        if (this_cpu == 0) {
            watchdog_flush();
        }
        { per_cpu_data_t* pcp_ = sched_pcp(); if (pcp_->need_reschedule) schedule(); }
        /* Report RCU QS on every idle iteration — idle CPUs are always
         * in a quiescent state even when HLTing. */
        rcu_quiescent_state();
        watchdog_clear_stuck();
        per_cpu_data_t* pcp = sched_pcp();
        (void)has_mwait;
        (void)pcp;
        idle_poll_halt(pcp);
    }
}

uint64_t sched_get_switch_count(void) { return __atomic_load_n(&sched_switch_count, __ATOMIC_RELAXED); }
uint64_t sched_get_yield_count(void) { return sched_yield_count; }

void set_current_thread(thread_t* t) {
    cpu_flags_t flags = hal_save_irq();
    per_cpu_data_t* pcp_st = sched_pcp();
    if (t) claim_thread(t);
    sched_account_to(pcp_st, t);
    pcp_st->cpu_thread = t;
    hal_restore_irq(flags);
}

void sched_timer_tick(void) {
    if (!sched_running || !current_thread) return;

    (void)check_sleepers();

    {
        per_cpu_data_t* _pcp = sched_pcp();
        if (++_pcp->aging_counter >= AGING_INTERVAL) {
            _pcp->aging_counter = 0;
            cpu_flags_t aflags, qflags;
            if (spinlock_try_acquire(&all_threads_lock, &aflags)) {
                if (spinlock_try_acquire(&sched_queue_lock, &qflags)) {
                    thread_t* t = all_threads_head;
                    while (t) {
                        thread_t* next = t->all_next;
                        if (t != idle_thr && t->state == THREAD_READY &&
                            !thread_on_cpu(t) && thread_queued_locked(t)) {
                            t->age_ticks++;
                            if (t->age_ticks >= AGING_INTERVAL && t->priority < THREAD_MAX_PRIO) {
                                sched_remove_thread_locked(t);
                                t->priority++;
                                sched_add_thread_locked(t);
                                t->age_ticks = 0;
                            }
                        }
                        t = next;
                    }
                    spinlock_release(&sched_queue_lock, qflags);
                }
                spinlock_release(&all_threads_lock, aflags);
            }
        }
    }

    /* Periodic load balancing: push threads to underloaded CPUs */
    {
        per_cpu_data_t* _pcp = sched_pcp();
        if (++_pcp->balance_counter >= 100) {
            _pcp->balance_counter = 0;
            sched_balance_push(_pcp->cpu_id, _pcp);
        }
    }

    per_cpu_data_t* pcp = sched_pcp();
    current_thread->total_ticks++;
    if (current_thread->time_slice_remaining > 0)
        current_thread->time_slice_remaining--;
    pcp->idle_wake_hint = current_thread->total_ticks;
    if (current_thread->time_slice_remaining == 0)
        pcp->need_reschedule = 1;

    /* AP-targeted IPIs (reschedule + NMI watchdog): only fire after ALL
     * expected APs have signaled ready (ap_ready_count).  Sending IPIs
     * or NMIs to an AP before it is fully booted will crash it — the
     * trampoline runs in 16-bit mode with no NMI handler, and even in
     * 64-bit mode the AP's IDT may not be set up yet. */
    if (smp_enabled && smp_cpu_id() == 0 && ap_ready_count >= nr_cpus - 1) {
        /* Periodic reschedule IPI to APs — skip offline CPUs */
        {
            static uint64_t ap_tick_counter = 0;
            if (++ap_tick_counter >= THREAD_TIME_SLICE) {
                ap_tick_counter = 0;
                for (int c = 1; c < nr_cpus; c++) {
                    if (!per_cpu_data[c]) continue;
                    if (cpu_state[c] != CPU_STATE_ONLINE) continue;
                    uint32_t apic_id = cpu_info[c].apic_id;
                    apic_send_ipi(apic_id, IPI_VEC_RESCHEDULE, APIC_ICR_DELIV_FIXED);
                }
            }
        }

        /* NMI watchdog: BSP periodically broadcasts NMI IPIs for lockup detection.
         * Skipped on QEMU (both TCG and KVM) because the APIC ICR broadcast causes
         * stack corruption on TCG (the NMI delivery to APs running on ap_stacks[]
         * during early boot can overflow the trampoline stack, or the ICR write
         * itself triggers a QEMU internal race). */
        if (!hal_is_qemu())
            watchdog_send_nmis_tick();
    }
}

err_t sched_prepare_ap(int cpu) {
    if (cpu <= 0 || cpu >= nr_cpus || !per_cpu_data[cpu]) return ERR_INVAL;
    thread_t* idle = thread_create(idle_thread, NULL, THREAD_IDLE_PRIO, "idle");
    if (!idle) return ERR_NOMEM;
    idle->cpu_affinity = 1ULL << cpu;
    /* A prepared idle thread is private to its AP and never enqueued. */
    per_cpu_data[cpu]->idle_thread = idle;
    return ERR_OK;
}

err_t sched_init(void) {
    spinlock_init(&all_threads_lock, "all_threads_lock");
    spinlock_init(&sched_queue_lock, "sched_queue_lock");
    spinlock_init(&monotonic_sleep_lock, "monotonic_sleep");
    asm volatile("mov %%cr3, %0" : "=r"(kernel_cr3));
    kprintf("[SCHED] Kernel CR3 = 0x%llx\n", kernel_cr3);

    idle_thr = thread_create(idle_thread, NULL, THREAD_IDLE_PRIO, "idle");
    if (!idle_thr) return ERR_NOMEM;
    idle_thr->state = THREAD_READY;

    if (per_cpu_data[0])
        per_cpu_data[0]->idle_thread = (void*)idle_thr;

    current_thread = thread_create(NULL, NULL, THREAD_DEF_PRIO, "init");
    if (!current_thread) return ERR_NOMEM;
    current_thread->cpu_affinity = 1;  /* pin init to CPU 0 — prevents work-steal */
    current_thread->state = THREAD_RUNNING;
    set_current_thread(current_thread);

    uint64_t kstack_top = (uint64_t)current_thread->kernel_stack + current_thread->kernel_stack_size;
    hal_set_kernel_stack(kstack_top);

    sched_running = 1;

    kprintf("[SCHED] Layer 2 initialized: %d priority levels\n",
            THREAD_MAX_PRIO + 1);
    return ERR_OK;
}

thread_t* sched_find_thread_by_tid(uint64_t tid) {
    if (!tid) return NULL;
    cpu_flags_t flags;
    spinlock_acquire(&all_threads_lock, &flags);
    thread_t* t = all_threads_head;
    while (t) {
        if (t->id == tid) {
            spinlock_release(&all_threads_lock, flags);
            return t;
        }
        t = t->all_next;
    }
    spinlock_release(&all_threads_lock, flags);
    return NULL;
}

/* Keep the owner alive until the priority update completes. Lock order:
 * all_threads_lock -> sched_queue_lock, also used by check_sleepers(). */
void sched_boost_lock_owner(uint64_t tid, int priority) {
    if (!tid) return;
    cpu_flags_t flags;
    spinlock_acquire(&all_threads_lock, &flags);
    for (thread_t* t = all_threads_head; t; t = t->all_next) {
        if (t->id == tid) {
            if (t->priority > priority)
                sched_set_priority(t, priority);
            break;
        }
    }
    spinlock_release(&all_threads_lock, flags);
}

void sched_set_priority(thread_t* t, int priority) {
    if (!t || priority < 0 || priority > THREAD_MAX_PRIO)
        return;
    cpu_flags_t qflags;
    spinlock_acquire(&sched_queue_lock, &qflags);
    if (t->state == THREAD_READY) {
        sched_remove_thread_locked(t);
        t->priority = priority;
        t->base_priority = priority;
        sched_add_thread_locked(t);
    } else {
        t->priority = priority;
        t->base_priority = priority;
    }
    spinlock_release(&sched_queue_lock, qflags);
}

void sched_set_thread_affinity(thread_t* t, uint64_t mask) {
    if (!t) return;
    /* Must allow at least one CPU and only valid bits */
    if (mask == 0) return;
    int ncpus = smp_enabled ? nr_cpus : 1;
    mask &= (1ULL << ncpus) - 1;
    if (mask == 0) return;
    t->cpu_affinity = mask;

    /* If the thread is currently running and no longer allowed on this CPU,
     * set need_reschedule so it gets migrated on the next schedule() call. */
    if (t == current_thread) {
        int this_cpu = smp_cpu_id();
        if (!(mask & (1ULL << this_cpu)))
            sched_pcp()->need_reschedule = 1;
    }
}

thread_t* sched_find_thread(uint64_t id) {
    cpu_flags_t flags;
    spinlock_acquire(&all_threads_lock, &flags);
    thread_t* t = all_threads_head;
    while (t) {
        if (t->id == id) break;
        t = t->all_next;
    }
    spinlock_release(&all_threads_lock, flags);
    return t;
}

int sched_kill_thread(uint64_t id) {
    thread_t* t = sched_find_thread(id);
    if (!t) return -1;
    /* Legacy kill cannot retire a stack or publish a join result. This
     * unused path must not intercept the normal exit of a joinable worker. */
    if (t->completion || t->state == THREAD_ZOMBIE || t->state == THREAD_TERMINATED)
        return -1;
    cpu_flags_t qflags;
    spinlock_acquire(&sched_queue_lock, &qflags);
    if (t->state == THREAD_READY)
        sched_remove_thread_locked(t);
    timed_cancel_thread_locked(t);
    t->state = THREAD_ZOMBIE;
    spinlock_release(&sched_queue_lock, qflags);
    return 0;
}

/* Migrate all threads from one CPU's run queue to another.
 * Called from SMP hotplug path (smp_cpu_offline).
 * Must NOT be called with sched_queue_lock already held. */
int sched_migrate_cpu(int from_cpu, int to_cpu) {
    if (from_cpu == to_cpu) return 0;
    if (!per_cpu_data[from_cpu] || !per_cpu_data[to_cpu]) return 0;

    cpu_flags_t qflags;
    spinlock_acquire(&sched_queue_lock, &qflags);

    per_cpu_data_t* src = per_cpu_data[from_cpu];
    per_cpu_data_t* dst = per_cpu_data[to_cpu];
    int migrated = 0;

    for (int prio = 0; prio <= THREAD_MAX_PRIO; prio++) {
        thread_t* t = (thread_t*)src->rq_heads[prio];
        while (t) {
            thread_t* next = t->rq_next;

            /* Dequeue from source */
            if (t->rq_prev) t->rq_prev->rq_next = t->rq_next;
            else src->rq_heads[prio] = (void*)t->rq_next;

            if (t->rq_next) t->rq_next->rq_prev = t->rq_prev;
            else src->rq_tails[prio] = (void*)t->rq_prev;

            t->rq_next = NULL;
            t->rq_prev = NULL;
            src->rq_counts[prio]--;
            src->rq_total--;

            /* Add to destination */
            uint32_t p = t->priority;
            thread_t* tail = (thread_t*)dst->rq_tails[p];
            if (tail) {
                tail->rq_next = t;
            } else {
                dst->rq_heads[p] = (void*)t;
                dst->priority_bitmap[p / 64] |= (1ULL << (p % 64));
            }
            t->rq_prev = tail;
            t->rq_next = NULL;
            dst->rq_tails[p] = (void*)t;
            dst->rq_counts[p]++;
            dst->rq_total++;
            t->cpu_queue = to_cpu;

            migrated++;
            t = next;
        }
        /* Clear this priority level's bitmap on source */
        if (src->rq_heads[prio] == NULL)
            src->priority_bitmap[prio / 64] &= ~(1ULL << (prio % 64));
    }

    spinlock_release(&sched_queue_lock, qflags);
    return migrated;
}
