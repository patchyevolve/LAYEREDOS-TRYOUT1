#ifndef OPERTUR_SERVICE_EVENT_H
#define OPERTUR_SERVICE_EVENT_H
#ifndef TYPES_H
#include <stdint.h>
#endif

#define OP_EVENT_PROCESS_EXIT  1U
#define OP_EVENT_PROCESS_FORK  2U
#define OP_EVENT_ALLOC_PRESSURE 4U
#define OP_EVENT_FS_NAME        8U
#define OP_EVENT_DEVICE_LINK   16U
#define OP_EVENT_FS_CONTENT    32U
#define OP_EVENT_DEVICE_ATTACH 64U
#define OP_EVENT_DEVICE_DETACH 128U
#define OP_EVENT_POWER_REQUEST 256U
#define OP_EVENT_ACTIVITY      (OP_EVENT_FS_NAME | OP_EVENT_DEVICE_LINK | OP_EVENT_FS_CONTENT | \
                                OP_EVENT_DEVICE_ATTACH | OP_EVENT_DEVICE_DETACH)
#define OP_EVENT_SYSTEM         1U

#define OP_FS_CREATE  1U
#define OP_FS_MKDIR   2U
#define OP_FS_REMOVE  3U
#define OP_FS_RENAME  4U
#define OP_FS_LINK    5U
#define OP_FS_SYMLINK 6U
#define OP_FS_WRITE   7U
#define OP_FS_TRUNCATE 8U
#define OP_DEVICE_ETH0 1U
#define OP_DEVICE_TYPE_USB_ROOT_PORT 1U

struct service_event {
    uint64_t type;          /* zero reports an overrun */
    uint64_t timestamp_ns;
    uint64_t data[6];       /* exit: pid,parent,status; fork: pid,parent
                              pressure: requester PID, failed pages, free pages at delivery
                              power: mode, requester PID (zero if no process context)
                              fs: action,actor,source fingerprint,destination fingerprint
                              content: action,actor,open path fingerprint,bytes written or final length
                              device: type, PCI BDF, one-based port, xHCI speed ID
                              link: device,up(0/1),device status register */
};

#ifndef TYPES_H
/* Opens a nonblocking reader for events published after subscription.
 * Without OP_EVENT_SYSTEM it only sees direct child events.
 * OP_EVENT_SYSTEM requires root PID 1. An overrun record's data[0] reports
 * the count of skipped records for system readers, zero for child-only readers.
 * Activity types require system access and a separate FD from process events.
 * Filesystem paths are FNV-1a 64-bit fingerprints of the supplied byte paths. */
int service_event_open(unsigned mask, unsigned flags);
#endif
#endif
