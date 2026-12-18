#include "kernel.h"
#include "sync.h"
#include "hal.h"
#include "lockdep.h"

void spinlock_init(spinlock_t* lock, const char* name) {
    lock->lock = 0;
    lock->name = name;
    lock->holder = 0;
}

void spinlock_acquire(spinlock_t* lock, cpu_flags_t* out_flags) {
    cpu_flags_t flags = hal_save_irq();
    if (current_thread && lock->lock && lock->holder == current_thread->id)
        kpanic("RECURSIVE SPINLOCK: '%s' held by thread %x (lock=%p)",
               lock->name ? lock->name : "?", current_thread->id, (void*)lock);
    while (__sync_lock_test_and_set(&lock->lock, 1)) {
        while (lock->lock)
            asm volatile("pause");
    }
    lock->holder = current_thread ? current_thread->id : 0;
    __sync_synchronize();
    lockdep_acquire((void*)lock, lock->name, 0);
    *out_flags = flags;
}

int spinlock_try_acquire(spinlock_t* lock, cpu_flags_t* out_flags) {
    cpu_flags_t flags = hal_save_irq();
    if (__sync_lock_test_and_set(&lock->lock, 1)) {
        hal_restore_irq(flags);
        return 0;
    }
    lock->holder = current_thread ? current_thread->id : 0;
    __sync_synchronize();
    lockdep_acquire((void*)lock, lock->name, 0);
    *out_flags = flags;
    return 1;
}

void spinlock_release(spinlock_t* lock, cpu_flags_t flags) {
    lockdep_release((void*)lock);
    __sync_synchronize();
    lock->holder = 0;
    __sync_lock_release(&lock->lock);
    hal_restore_irq(flags);
}

void mutex_init(mutex_t* m) {
    spinlock_init(&m->state_lock, "mutex-state");
    m->locked = 0;
    m->owner_tid = 0;
    wait_queue_init(&m->wait_queue);
    m->orig_priority = 0;
}

err_t mutex_lock(mutex_t* m, uint64_t timeout_ms) {
    if (!m) return ERR_INVAL;

    const uint64_t forever = (uint64_t)-1;
    int timed = timeout_ms != 0 && timeout_ms != forever;
    if (timed && timeout_ms > ((1ULL << 63) - 1) / 1000000ULL) return ERR_INVAL;
    uint64_t deadline = timed ? hal_timer_get_ns() + timeout_ms * 1000000ULL : 0;
    for (;;) {
        cpu_flags_t flags;
        spinlock_acquire(&m->state_lock, &flags);
        /* A notifier can wake us before expiry, but we may not run (or
         * another contender may take the mutex) until after the deadline. */
        if (timed && sched_deadline_reached(hal_timer_get_ns(), deadline)) {
            spinlock_release(&m->state_lock, flags);
            return ERR_TIMEOUT;
        }
        if (!m->locked) {
            m->locked = 1;
            m->owner_tid = current_thread ? current_thread->id : 0;
            m->orig_priority = current_thread ? current_thread->base_priority : 0;
            spinlock_release(&m->state_lock, flags);
            return ERR_OK;
        }
        if (!timeout_ms || !current_thread) {
            spinlock_release(&m->state_lock, flags);
            return ERR_BUSY;
        }

        sched_boost_lock_owner(m->owner_tid, current_thread->priority);

        /* Both wait paths publish while unlock still needs state_lock. */
        if (timed) {
            err_t result = sched_block_until_unlock(m, deadline, &m->state_lock, flags);
            if (result != ERR_OK) return result;
        } else {
            sched_block_unlock(&m->wait_queue, &m->state_lock, flags);
        }
    }
}

err_t mutex_unlock(mutex_t* m) {
    if (!m) return ERR_INVAL;
    cpu_flags_t flags;
    spinlock_acquire(&m->state_lock, &flags);
    if (!m->locked || (current_thread && m->owner_tid != current_thread->id)) {
        spinlock_release(&m->state_lock, flags);
        return ERR_PERM;
    }

    if (current_thread && current_thread->priority != m->orig_priority)
        sched_set_priority(current_thread, m->orig_priority);

    m->owner_tid = 0;
    m->locked = 0;
    sched_wake_timed(m);
    sched_wake(&m->wait_queue);
    spinlock_release(&m->state_lock, flags);
    return ERR_OK;
}

void condvar_init(condvar_t* cv) {
    spinlock_init(&cv->publication_lock, "condvar-publication");
    wait_queue_init(&cv->wait_queue);
}

void condvar_wait(condvar_t* cv, mutex_t* m) {
    if (!cv || !m || !current_thread) return;
    cpu_flags_t flags;
    spinlock_acquire(&cv->publication_lock, &flags);
    if (mutex_unlock(m) != ERR_OK) {
        spinlock_release(&cv->publication_lock, flags);
        return;
    }
    /* Notify cannot pass publication_lock until the wait is visible. */
    sched_block_unlock(&cv->wait_queue, &cv->publication_lock, flags);
    mutex_lock(m, (uint64_t)-1);
}

void condvar_signal(condvar_t* cv) {
    cpu_flags_t flags;
    spinlock_acquire(&cv->publication_lock, &flags);
    sched_wake_one(&cv->wait_queue);
    spinlock_release(&cv->publication_lock, flags);
}

void condvar_broadcast(condvar_t* cv) {
    cpu_flags_t flags;
    spinlock_acquire(&cv->publication_lock, &flags);
    sched_wake(&cv->wait_queue);
    spinlock_release(&cv->publication_lock, flags);
}

/* ============================================================
 * Read-Write Lock
 * ============================================================ */
void rwlock_init(rwlock_t* rw, const char* name) {
    spinlock_init(&rw->internal, name);
    rw->state = 0;
}

void rwlock_read_acquire(rwlock_t* rw, cpu_flags_t* out_flags) {
    cpu_flags_t flags;
    for (;;) {
        spinlock_acquire(&rw->internal, &flags);
        if (rw->state >= 0) {
            rw->state++;
            spinlock_release(&rw->internal, flags);
            lockdep_acquire((void*)rw, rw->internal.name, 1);
            *out_flags = hal_save_irq();
            return;
        }
        spinlock_release(&rw->internal, flags);
        cpu_relax();
    }
}

void rwlock_read_release(rwlock_t* rw, cpu_flags_t flags) {
    lockdep_release((void*)rw);
    cpu_flags_t tmp;
    spinlock_acquire(&rw->internal, &tmp);
    rw->state--;
    spinlock_release(&rw->internal, tmp);
    hal_restore_irq(flags);
}

void rwlock_write_acquire(rwlock_t* rw, cpu_flags_t* out_flags) {
    cpu_flags_t flags;
    for (;;) {
        spinlock_acquire(&rw->internal, &flags);
        if (rw->state == 0) {
            rw->state = -1;
            spinlock_release(&rw->internal, flags);
            lockdep_acquire((void*)rw, rw->internal.name, 0);
            *out_flags = hal_save_irq();
            return;
        }
        spinlock_release(&rw->internal, flags);
        cpu_relax();
    }
}

void rwlock_write_release(rwlock_t* rw, cpu_flags_t flags) {
    lockdep_release((void*)rw);
    cpu_flags_t tmp;
    spinlock_acquire(&rw->internal, &tmp);
    rw->state = 0;
    spinlock_release(&rw->internal, tmp);
    hal_restore_irq(flags);
}

/* ============================================================
 * Sequence Lock
 * ============================================================ */
void seqlock_init(seqlock_t* sql, const char* name) {
    sql->sequence = 0;
    spinlock_init(&sql->lock, name);
}

uint64_t seqlock_read_begin(seqlock_t* sql) {
    uint64_t seq;
    for (;;) {
        seq = sql->sequence;
        if (!(seq & 1))
            break;
        cpu_relax();
    }
    smp_rmb();
    return seq;
}

int seqlock_read_retry(seqlock_t* sql, uint64_t start) {
    smp_rmb();
    return sql->sequence != start;
}

void seqlock_write_acquire(seqlock_t* sql, cpu_flags_t* out_flags) {
    spinlock_acquire(&sql->lock, out_flags);
    sql->sequence++;
    smp_wmb();
    lockdep_acquire((void*)sql, sql->lock.name, 0);
}

void seqlock_write_release(seqlock_t* sql, cpu_flags_t flags) {
    lockdep_release((void*)sql);
    sql->sequence++;
    smp_wmb();
    spinlock_release(&sql->lock, flags);
}
