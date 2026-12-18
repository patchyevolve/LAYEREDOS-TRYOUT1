#ifndef EVENTBUS_H
#define EVENTBUS_H

#include "types.h"
#include "child_event.h"

typedef enum {
    EV_NONE = 0,
    EV_PAGE_FAULT,
    EV_PROCESS_DIED,
    EV_PROCESS_CREATED,
    EV_DEVICE_READY,
    EV_DEVICE_FAILED,
    EV_ALLOC_PRESSURE,
    EV_WATCHDOG,
    EV_MODE_CHANGE,
    EV_TIMER_SKEW,
    EV_USER_EVENT,
    EV_POWER_REQUEST,
    EV_MAX
} event_type_t;

typedef struct {
    event_type_t type;
    uint64_t     timestamp_ns;
    uint64_t     arg1;
    uint64_t     arg2;
    uint64_t     arg3;
    uint64_t     arg4;
} event_t;

typedef void (*event_callback_t)(event_t* event, void* context);

err_t eventbus_init(void);
int kernel_service_event_open(unsigned mask, unsigned flags);
void eventbus_publish_activity(unsigned type, uint64_t a1, uint64_t a2,
                               uint64_t a3, uint64_t a4);
void eventbus_child_exit(uint64_t parent, uint64_t child, int status);
/* A zero parent means system-wide; only privileged kernel callers may use it. */
int eventbus_child_next(uint64_t parent, uint64_t after, struct child_event *out);
err_t eventbus_publish(event_type_t type, uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4);
void  eventbus_dispatch(void);
uint64_t eventbus_count(void);
/* A (type, callback, context) tuple has one registration. An identical
 * active registration returns ERR_EXIST; a retiring one returns ERR_BUSY. */
err_t eventbus_subscribe(event_type_t type, event_callback_t callback,
                         void* context);
/* ERR_OK: nobody is using this registration; its context/code may be freed.
 * ERR_BUSY: new invocations are disabled but previously claimed callbacks
 * may still run. Do not free code/context; retry outside the callback until
 * ERR_OK. Self-unsubscribe returns ERR_BUSY, never waits; arrange a later
 * retry. The retired slot stays reserved until that retry succeeds.
 * Owners must serialize registration and teardown for an identical tuple. */
err_t eventbus_unsubscribe(event_type_t type, event_callback_t callback,
                           void* context);

#endif
