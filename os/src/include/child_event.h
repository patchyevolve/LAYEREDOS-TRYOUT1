#ifndef OPERTUR_CHILD_EVENT_H
#define OPERTUR_CHILD_EVENT_H

#ifndef TYPES_H
#include <stdint.h>
#endif

struct child_event {
    uint64_t sequence;
    uint64_t timestamp_ns;
    int64_t pid;
    int64_t exit_status;
};

#ifndef TYPES_H
/* Read the next retained exit of your own direct children. Pass 0 to read
 * from the oldest retained record. Returns 1 for an event, 0 if none.
 * Use waitpid separately to reap; this read does not consume the event. */
int child_event_next(uint64_t after, struct child_event *out);
/* PID 1 only: read retained process exits across the current boot. */
int system_exit_next(uint64_t after, struct child_event *out);
#endif

#endif
