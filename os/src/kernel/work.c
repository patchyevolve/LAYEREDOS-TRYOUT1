#include "work.h"
#include "kernel.h"
#include "hal.h"

work_queue_t system_wq;
/* Only system_wq has delayed work. The queue lock also protects this list,
 * so publishing a deadline and sleeping against it cannot lose a wakeup. */
static list_head_t deferred_list;

err_t work_queue_init(work_queue_t* wq, const char* name) {
    if (!wq || !name) return ERR_INVAL;
    list_init(&wq->items);
    spinlock_init(&wq->lock, name);
    wait_queue_init(&wq->ready);
    wait_queue_init(&wq->completed);
    wq->worker = NULL;
    wq->name = name;
    __atomic_store_n(&wq->initialized, 1, __ATOMIC_RELEASE);
    return ERR_OK;
}

static void kick_worker(work_queue_t* wq) {
    sched_wake_one(&wq->ready);
    sched_wake_timed(wq);
}

static int item_queued(const work_item_t* item) {
    return item->node.next && item->node.next != &item->node;
}

err_t work_queue_schedule(work_queue_t* wq, work_item_t* item) {
    if (!wq || !item || !item->func) return ERR_INVAL;
    if (!__atomic_load_n(&wq->initialized, __ATOMIC_ACQUIRE)) return ERR_NOSYS;
    work_queue_t* expected = NULL;
    if (!__atomic_compare_exchange_n(&item->owner,&expected,wq,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)
        && expected != wq) return ERR_BUSY;
    cpu_flags_t flags;
    spinlock_acquire(&wq->lock, &flags);
    if (!item_queued(item)) {
        /* Pending posts coalesce. A post during a callback queues exactly
         * one more run, rather than losing the new notification. */
        if (item->state != 1) __atomic_store_n(&item->state,0,__ATOMIC_RELEASE);
        list_add_tail(&wq->items, &item->node);
    }
    spinlock_release(&wq->lock, flags);
    kick_worker(wq);
    return ERR_OK;
}

err_t work_flush(work_item_t* item) {
    if (!item) return ERR_INVAL;
    work_queue_t* wq=__atomic_load_n(&item->owner,__ATOMIC_ACQUIRE);
    if (!wq || !wq->worker) return ERR_INVAL;
    if (current_thread==wq->worker) return ERR_BUSY;
    for (;;) {
        cpu_flags_t flags;
        spinlock_acquire(&wq->lock,&flags);
        if (item->state==2) {
            spinlock_release(&wq->lock,flags);
            return ERR_OK;
        }
        sched_block_unlock(&wq->completed,&wq->lock,flags);
    }
}

static void work_worker_thread(void* arg) {
    work_queue_t* wq = arg;
    kprintf("[WORK] Worker thread '%s' started\n", wq->name);
    for (;;) {
        work_item_t* item = NULL;
        work_func_t fn = NULL;
        void* data = NULL;
        cpu_flags_t flags;
        spinlock_acquire(&wq->lock,&flags);
        if (wq == &system_wq && deferred_list.next != &deferred_list) {
            deferred_task_t* task = container_of(deferred_list.next,deferred_task_t,node);
            if (sched_deadline_reached(hal_timer_get_ns(),task->expires)) {
                list_del(&task->node);
                task->active=0;
                fn=task->func;
                data=task->data;
            } else if (wq->items.next == &wq->items) {
                (void)sched_block_until_unlock(wq,task->expires,&wq->lock,flags);
                continue;
            }
        }
        if (!fn && wq->items.next != &wq->items) {
            struct list_head* first=wq->items.next;
            list_del(first);
            item=container_of(first,work_item_t,node);
            __atomic_store_n(&item->state,1,__ATOMIC_RELEASE);
            fn=item->func;
            data=item->data;
        }
        if (!fn) {
            sched_block_unlock(&wq->ready,&wq->lock,flags);
            continue;
        }
        spinlock_release(&wq->lock,flags);
        fn(data);
        if (item) {
            spinlock_acquire(&wq->lock,&flags);
            __atomic_store_n(&item->state,item_queued(item)?0:2,__ATOMIC_RELEASE);
            spinlock_release(&wq->lock,flags);
            sched_wake(&wq->completed);
        }
    }
}

void deferred_task_init(deferred_task_t* task, work_func_t func, void* data) {
    if (!task) return;
    list_init(&task->node);
    task->func=func;
    task->data=data;
    task->expires=0;
    task->active=0;
}

err_t deferred_task_schedule_at(deferred_task_t* task,uint64_t deadline) {
    if (!task || !task->func) return ERR_INVAL;
    if (!__atomic_load_n(&system_wq.initialized,__ATOMIC_ACQUIRE)) return ERR_NOSYS;
    cpu_flags_t flags;
    spinlock_acquire(&system_wq.lock,&flags);
    if (task->active) list_del(&task->node);
    task->expires=deadline;
    task->active=1;
    struct list_head* at=deferred_list.next;
    while (at!=&deferred_list) {
        const deferred_task_t* upcoming=container_of(at,deferred_task_t,node);
        if (!sched_deadline_reached(task->expires,upcoming->expires)) break;
        at=at->next;
    }
    list_add_tail(at,&task->node);
    spinlock_release(&system_wq.lock,flags);
    kick_worker(&system_wq);
    return ERR_OK;
}

err_t deferred_task_schedule(deferred_task_t* task,uint64_t delay_ms) {
    if (delay_ms>((1ULL<<63)-1)/1000000) return ERR_INVAL;
    return deferred_task_schedule_at(task,hal_timer_get_ns()+delay_ms*1000000);
}

void deferred_task_cancel(deferred_task_t* task) {
    if (!task || !__atomic_load_n(&system_wq.initialized,__ATOMIC_ACQUIRE)) return;
    cpu_flags_t flags;
    spinlock_acquire(&system_wq.lock,&flags);
    int active=task->active;
    if (active) {
        list_del(&task->node);
        task->active=0;
    }
    spinlock_release(&system_wq.lock,flags);
    if (active) kick_worker(&system_wq);
}

err_t work_init(void) {
    list_init(&deferred_list);
    err_t err=work_queue_init(&system_wq,"system_wq");
    if (err!=ERR_OK) return err;
    system_wq.worker=thread_create(work_worker_thread,&system_wq,THREAD_DEF_PRIO,"kworker");
    if (!system_wq.worker) {
        __atomic_store_n(&system_wq.initialized,0,__ATOMIC_RELEASE);
        kprintf("[WORK] Failed to create worker thread\n");
        return ERR_NOMEM;
    }
    sched_set_thread_affinity(system_wq.worker,1ULL);
    sched_add_thread(system_wq.worker);
    kprintf("[WORK] System work queue initialized\n");
    return ERR_OK;
}
