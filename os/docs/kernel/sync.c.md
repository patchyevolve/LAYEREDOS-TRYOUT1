# sync.c — Spinlock, Mutex, Condition Variable

**Path:** `os/src/kernel/sync.c`  
**Layer:** Layer 2 (Scheduler) — synchronisation primitives

---

## Purpose

Implements the three synchronisation primitives used throughout the kernel:
spinlocks (interrupt-safe, for short critical sections), mutexes (sleeping,
for longer sections), and condition variables (for producer/consumer
patterns).

---

## Spinlock

### Design

```c
typedef struct spinlock {
    volatile uint64_t lock;        // 0 = free, 1 = held
    const char*       name;        // for diagnostics
    uint64_t          holder;      // thread ID of current holder (or 0)
    cpu_flags_t       saved_flags; // RFLAGS saved by acquire
} spinlock_t;
```

### `spinlock_acquire`

```c
lock->saved_flags = hal_save_irq();   // 1. disable interrupts, save flags
while (__sync_lock_test_and_set(&lock->lock, 1))  // 2. atomic TAS
    while (lock->lock) asm volatile("pause");      // 3. spin with pause
lock->holder = current_thread->id;
__sync_synchronize();                              // 4. full memory barrier
```

**Why disable interrupts?**  
On a uniprocessor system without interrupt disabling, a thread holding a
spinlock can be preempted by the timer ISR.  If the ISR (or a function it
calls) tries to acquire the same spinlock, it will spin forever — deadlock.
Disabling interrupts prevents this: the thread holding the spinlock cannot
be preempted, so it will release the lock before any other code runs.

### `spinlock_release`

```c
__sync_synchronize();           // memory barrier before unlock
lock->holder = 0;
__sync_lock_release(&lock->lock);   // atomic store 0
hal_restore_irq(lock->saved_flags); // restore interrupt state
```

Releasing the lock restores interrupts to the state they were in when
`spinlock_acquire` was called.  If interrupts were disabled before the
acquire, they remain disabled.  This makes spinlocks safe to nest with
`hal_save_irq` / `hal_restore_irq`.

---

## Mutex

### Design

```c
typedef struct mutex {
    spinlock_t   state_lock;    // owner, availability and waiter publication
    volatile int locked;       // 0 = free, 1 = held
    uint64_t     owner_tid;    // thread ID of lock holder
    wait_queue_t wait_queue;   // threads waiting to acquire
    int          orig_priority; // for priority inheritance restore
} mutex_t;
```

Unlike a spinlock, a mutex puts the calling thread to sleep when contended.

### `mutex_lock(m, timeout_ms)`

Acquires `state_lock` to check the deadline and availability, then records
ownership if the lock can be taken. A zero timeout tries once; if it is
held, that returns `ERR_BUSY`. UINT64_MAX selects an indefinite wait.
Either kind of contending waiter may boost the owner's priority. Wait
registration happens before the scheduler releases `state_lock`.

A finite wait registers one absolute monotonic deadline. Unlock and the
scheduler timer remove and complete the same entry under the run-queue
lock, so it becomes runnable once. Expiry does not depend on an unlock.
An early wake is not a handoff: the waiter checks the same deadline
before acquiring or registering again. Finite values above the signed
half-range of the nanosecond counter are rejected so deadlines compare
across wrap. Scheduling can delay when the runnable waiter returns.

### `mutex_unlock(m)`

Rejects unlock of an unheld mutex or unlock by a different thread. Under
`state_lock`, restores the owner's priority, clears ownership, and wakes
the queued finite and indefinite waiters. They compete for ownership
under the state lock.

---

## Condition Variable

### Design

```c
typedef struct condvar {
    spinlock_t   publication_lock;
    wait_queue_t wait_queue;
} condvar_t;
```

### `condvar_wait(cv, m)`

Wait with the predicate mutex held, and recheck the predicate in a loop.
The publication lock serializes signal/broadcast with releasing the mutex
and publishing the waiter. The scheduler drops that lock only after
registration. The waiter reacquires the mutex before returning.

Signal wakes at most one registered waiter; broadcast wakes all registered
waiters. Notifications are not saved when nobody is waiting.

In a `KERNEL_SELF_TEST` build, run `condtest` from the kernel shell. It
runs 64 predicate-barrier rounds using signal, broadcast and mutex
reacquisition with up to three CPUs. Run `mutextimetest` for expiry
without an unlock, a zero-time try, an early unlock, and reuse of the
same mutex with finite and unbounded waiters.

---

## Known issues (from AUDIT.md)

| Issue | Status |
|-------|--------|
| C13 — spinlock doesn't disable interrupts | Fixed: `hal_save_irq` in acquire |
| C21 — mutex_unlock has no ownership check | Fixed |
| condvar_wait signal-loss window | Fixed: serialize waiter publication with notification |
