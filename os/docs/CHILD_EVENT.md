# Child-exit events

Native programs can include `<child_event.h>` and call
`child_event_next(after, &event)`. The call returns 1 for an event, 0 when no
new event is retained for that process, and -1 on error. Start with `after=0`,
then pass the last returned sequence. The returned record contains the child
PID, its native exit status, and a monotonic timestamp.

Each process can see exit records only for its direct children; an event does
not reap a child. Use `waitpid` to reap. Reading an event does not remove it, so
multiple readers can keep independent cursors. The kernel retains a bounded
history of 64 recent exit records across all processes. A stale cursor returns
an error; passing zero starts from the oldest retained record. This is a
nonblocking pull API, not a pollable event descriptor or a general system
event subscription interface.

Run `bash tools/run_child_event_gate.sh OUT_DIR` to test exit status, cursor
progress and parent isolation in a disposable installed guest.
