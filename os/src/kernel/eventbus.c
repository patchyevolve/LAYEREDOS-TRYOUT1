#include "epoll.h"
#include "kernel.h"
#include "eventbus.h"
#include "hal.h"
#include "sync.h"
#include "fcntl.h"
#include "kmalloc.h"
#include "net.h"
#include "process.h"
#include "service_event.h"
#include "vfs.h"

#define MAX_SUBSCRIBERS 32
#define MAX_PENDING_EVENTS 64

typedef struct {
    event_type_t      type;
    event_callback_t  callback;
    void*             context;
    int               active;
    unsigned          in_flight;
} subscriber_t;

typedef struct {
    event_t event;
    int     valid;
} pending_event_t;

static subscriber_t subscribers[MAX_SUBSCRIBERS];
static pending_event_t pending_events[MAX_PENDING_EVENTS];
static int queue_head = 0;
static int queue_tail = 0;
static int pending_count = 0;
static spinlock_t eventbus_lock;
static uint64_t event_count = 0;
static int bus_initialized = 0;

#define CHILD_EVENT_CAP 64
static struct {
    uint64_t parent;
    struct child_event record;
} child_log[CHILD_EVENT_CAP];
static uint64_t child_seq;

#define SERVICE_EVENT_CAP 64
static struct service_event service_log[SERVICE_EVENT_CAP];
static uint64_t service_seq;
/* Keep filesystem bursts from evicting process-exit history. */
static struct service_event activity_log[SERVICE_EVENT_CAP];
static uint64_t activity_seq;

struct service_event_reader {
    uint64_t owner, cursor;
    unsigned mask, system;
};

static unsigned service_type(event_type_t type) {
    switch (type) {
    case EV_PROCESS_DIED: return OP_EVENT_PROCESS_EXIT;
    case EV_PROCESS_CREATED: return OP_EVENT_PROCESS_FORK;
    case EV_ALLOC_PRESSURE: return OP_EVENT_ALLOC_PRESSURE;
    case EV_POWER_REQUEST: return OP_EVENT_POWER_REQUEST;
    default: return 0;
    }
}

/* Caller holds the journal lock. Readers do not consume other readers' records. */
static int service_next(struct service_event_reader* reader, struct service_event* out) {
    int activity = !!(reader->mask & OP_EVENT_ACTIVITY);
    uint64_t last = activity ? activity_seq : service_seq;
    const struct service_event* log = activity ? activity_log : service_log;
    uint64_t first = last > SERVICE_EVENT_CAP ? last - SERVICE_EVENT_CAP : 0;
    if (reader->cursor < first) {
        if (out) {
            *out = (struct service_event){.data = {reader->system ? first - reader->cursor : 0}};
            reader->cursor = first;
        }
        return 1;
    }
    for (uint64_t seq = reader->cursor; seq < last; ++seq) {
        const struct service_event* e = &log[seq % SERVICE_EVENT_CAP];
        if (!(reader->mask & e->type) || (!reader->system && reader->owner != e->data[1]))
            continue;
        if (out) {
            *out = *e;
            reader->cursor = seq + 1;
        }
        return 1;
    }
    reader->cursor = last;
    return 0;
}

static int service_reader_allowed(const struct service_event_reader* reader) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    return self && self->pid == reader->owner && (!reader->system || !self->euid);
}

static int64_t service_read(vfs_node_t* node, void* buf, uint64_t count, uint64_t offset) {
    (void)offset;
    if (count < sizeof(struct service_event)) return ERR_INVAL;
    struct service_event_reader* reader = node->private_data;
    if (!service_reader_allowed(reader)) return ERR_PERM;
    struct service_event record;
    cpu_flags_t flags;
    spinlock_acquire(&eventbus_lock, &flags);
    int ret = service_next(reader, &record);
    spinlock_release(&eventbus_lock, flags);
    if (!ret) return ERR_AGAIN;
    kmemcpy(buf, &record, sizeof record);
    return sizeof record;
}

static int service_poll(vfs_node_t* node, int events, int* revents) {
    struct service_event_reader* reader = node->private_data;
    if (!service_reader_allowed(reader)) return ERR_PERM;
    cpu_flags_t flags;
    spinlock_acquire(&eventbus_lock, &flags);
    *revents = service_next(reader, NULL) ? events & POLLIN : 0;
    spinlock_release(&eventbus_lock, flags);
    return 0;
}

static const void* service_poll_source(vfs_node_t* node) {
    const struct service_event_reader* reader=node->private_data;
    return reader->mask&OP_EVENT_ACTIVITY?&activity_seq:&service_seq;
}
static vfs_file_ops_t service_ops={.read=service_read,.poll=service_poll,
                                   .poll_identity=service_poll_source};
static vfs_fs_t service_fs = {.name = "service-events", .ops = &service_ops};

int kernel_service_event_open(unsigned mask, unsigned flags) {
    const unsigned child_types = OP_EVENT_PROCESS_EXIT | OP_EVENT_PROCESS_FORK;
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (!self || (flags == OP_EVENT_SYSTEM && (self->pid != 1 || self->euid))) return ERR_PERM;
    if ((flags & ~OP_EVENT_SYSTEM) || !mask) return ERR_INVAL;
    if (mask & OP_EVENT_ACTIVITY) {
        if (!flags) return ERR_PERM;
        if (mask & ~OP_EVENT_ACTIVITY) return ERR_INVAL;
    } else if (mask & ~(child_types | (flags ? OP_EVENT_ALLOC_PRESSURE|OP_EVENT_POWER_REQUEST : 0))) {
        return ERR_INVAL;
    }
    struct service_event_reader* reader = kmalloc(sizeof(*reader));
    vfs_node_t* node = kmalloc(sizeof(*node));
    if (!reader || !node) {
        if (reader) kfree(reader);
        if (node) kfree(node);
        return ERR_NOMEM;
    }
    cpu_flags_t irq;
    spinlock_acquire(&eventbus_lock, &irq);
    *reader = (struct service_event_reader){self->pid,
        mask & OP_EVENT_ACTIVITY ? activity_seq : service_seq, mask, flags};
    spinlock_release(&eventbus_lock, irq);
    kmemset(node, 0, sizeof(*node));
    node->fs = &service_fs;
    node->private_data = reader;
    node->dynamic = 1;
    node->refcount = 1;
    node->destructor = kfree;
    kstrncpy(node->name, "service-events", VFS_MAX_NAME - 1);
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    for (int i = 3; i < VFS_MAX_FDS; ++i) {
        if (!table[i].used) {
            table[i] = (vfs_fd_t){.node=node, .flags=O_RDONLY | O_NONBLOCK, .used=1};
            spinlock_release(&vfs_global_lock, irq);
            return i;
        }
    }
    spinlock_release(&vfs_global_lock, irq);
    kfree(reader);
    kfree(node);
    return ERR_NOSPACE;
}

void eventbus_publish_activity(unsigned type, uint64_t a1, uint64_t a2,
                               uint64_t a3, uint64_t a4) {
    if (!bus_initialized || !(type & OP_EVENT_ACTIVITY) || (type & ~OP_EVENT_ACTIVITY) ||
        (type & (type - 1)))
        return;
    cpu_flags_t flags;
    spinlock_acquire(&eventbus_lock, &flags);
    activity_log[activity_seq % SERVICE_EVENT_CAP] = (struct service_event){
        .type = type, .timestamp_ns = hal_timer_get_ns(), .data = {a1,a2,a3,a4}
    };
    ++activity_seq;
    spinlock_release(&eventbus_lock, flags);
    epoll_signal_source(&activity_seq);
}

void eventbus_child_exit(uint64_t parent, uint64_t child, int status) {
    if (!bus_initialized) return;
    cpu_flags_t flags;
    spinlock_acquire(&eventbus_lock, &flags);
    uint64_t seq = ++child_seq;
    unsigned slot = (seq - 1) % CHILD_EVENT_CAP;
    child_log[slot].parent = parent;
    child_log[slot].record = (struct child_event){seq, hal_timer_get_ns(), child, status};
    spinlock_release(&eventbus_lock, flags);
    eventbus_publish(EV_PROCESS_DIED, child, parent, (uint64_t)(int64_t)status, 0);
}

int eventbus_child_next(uint64_t parent, uint64_t after, struct child_event *out) {
    if (!bus_initialized) return ERR_NOSYS;
    cpu_flags_t flags;
    spinlock_acquire(&eventbus_lock, &flags);
    uint64_t last = child_seq;
    uint64_t first = last >= CHILD_EVENT_CAP ? last - CHILD_EVENT_CAP + 1 : 1;
    if (after > last || (after && after < first - 1)) {
        spinlock_release(&eventbus_lock, flags);
        return ERR_STALE;
    }
    for (uint64_t seq = after >= first ? after + 1 : first; seq <= last; ++seq) {
        unsigned slot = (seq - 1) % CHILD_EVENT_CAP;
        if (parent == 0 || child_log[slot].parent == parent) {
            *out = child_log[slot].record;
            spinlock_release(&eventbus_lock, flags);
            return 1;
        }
    }
    spinlock_release(&eventbus_lock, flags);
    return 0;
}

err_t eventbus_init(void) {
    kmemset(subscribers, 0, sizeof(subscribers));
    kmemset(pending_events, 0, sizeof(pending_events));
    spinlock_init(&eventbus_lock, "eventbus");
    bus_initialized = 1;
    event_count = 0;
    return ERR_OK;
}

err_t eventbus_publish(event_type_t type, uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4) {
    if (!bus_initialized || type >= EV_MAX) return ERR_INVAL;

    cpu_flags_t _sflags; spinlock_acquire(&eventbus_lock, &_sflags);

    unsigned published = service_type(type);
    if (published) {
        service_log[service_seq % SERVICE_EVENT_CAP] = (struct service_event){
            .type = published, .timestamp_ns = hal_timer_get_ns(), .data = {a1, a2, a3, a4}
        };
        ++service_seq;
    }

    if (pending_count < MAX_PENDING_EVENTS) {
        int idx = queue_tail;
        pending_events[idx].valid = 1;
        pending_events[idx].event.type = type;
        pending_events[idx].event.timestamp_ns = hal_timer_get_ns();
        pending_events[idx].event.arg1 = a1;
        pending_events[idx].event.arg2 = a2;
        pending_events[idx].event.arg3 = a3;
        pending_events[idx].event.arg4 = a4;
        queue_tail = (queue_tail + 1) % MAX_PENDING_EVENTS;
        pending_count++;
    }

    event_count++;
    spinlock_release(&eventbus_lock,_sflags);
    if (published) epoll_signal_source(&service_seq);
    return ERR_OK;
}

static void fire_callbacks(event_t* ev) {
    const event_type_t type = ev->type;
    for (int i = 0; i < MAX_SUBSCRIBERS; i++) {
        cpu_flags_t flags;
        subscriber_t* sub = &subscribers[i];
        spinlock_acquire(&eventbus_lock, &flags);
        if (!sub->active || sub->type != type) {
            spinlock_release(&eventbus_lock, flags);
            continue;
        }
        event_callback_t callback = sub->callback;
        void* context = sub->context;
        ++sub->in_flight;
        spinlock_release(&eventbus_lock, flags);

        callback(ev, context);

        spinlock_acquire(&eventbus_lock, &flags);
        --sub->in_flight;
        spinlock_release(&eventbus_lock, flags);
    }
}

void eventbus_dispatch(void) {
    if (!bus_initialized) return;

    cpu_flags_t _sflags;
    spinlock_acquire(&eventbus_lock, &_sflags);
    int to_process = pending_count;
    spinlock_release(&eventbus_lock, _sflags);

    while (to_process > 0) {
        spinlock_acquire(&eventbus_lock, &_sflags);

        if (pending_count == 0) {
            spinlock_release(&eventbus_lock, _sflags);
            break;
        }

        int idx = queue_head;
        if (!pending_events[idx].valid) {
            spinlock_release(&eventbus_lock, _sflags);
            break;
        }

        event_t ev = pending_events[idx].event;
        pending_events[idx].valid = 0;
        queue_head = (queue_head + 1) % MAX_PENDING_EVENTS;
        pending_count--;
        spinlock_release(&eventbus_lock, _sflags);

        fire_callbacks(&ev);

        to_process--;
    }
}

uint64_t eventbus_count(void) { return event_count; }

err_t eventbus_subscribe(event_type_t type, event_callback_t callback,
                         void* context) {
    if (!bus_initialized || type >= EV_MAX || !callback) return ERR_INVAL;

    cpu_flags_t _sflags; spinlock_acquire(&eventbus_lock, &_sflags);

    subscriber_t* available = NULL;
    for (int i = 0; i < MAX_SUBSCRIBERS; i++) {
        subscriber_t* sub = &subscribers[i];
        if (!sub->callback) {
            if (!available) available = sub;
        } else if (sub->type == type && sub->callback == callback &&
                   sub->context == context) {
            err_t result = sub->active ? ERR_EXIST : ERR_BUSY;
            spinlock_release(&eventbus_lock, _sflags);
            return result;
        }
    }

    if (available)
        *available = (subscriber_t){.type = type, .callback = callback,
                                    .context = context, .active = 1};
    spinlock_release(&eventbus_lock, _sflags);
    return available ? ERR_OK : ERR_NOMEM;
}

err_t eventbus_unsubscribe(event_type_t type, event_callback_t callback,
                           void* context) {
    if (!bus_initialized || type >= EV_MAX || !callback) return ERR_INVAL;

    cpu_flags_t _sflags; spinlock_acquire(&eventbus_lock, &_sflags);

    for (int i = 0; i < MAX_SUBSCRIBERS; i++) {
        subscriber_t* sub = &subscribers[i];
        if (sub->type == type && sub->callback == callback &&
            sub->context == context) {
            sub->active = 0;
            if (sub->in_flight) {
                spinlock_release(&eventbus_lock, _sflags);
                return ERR_BUSY;
            }
            *sub = (subscriber_t){0};
            spinlock_release(&eventbus_lock, _sflags);
            return ERR_OK;
        }
    }

    spinlock_release(&eventbus_lock, _sflags);
    return ERR_NOENT;
}
