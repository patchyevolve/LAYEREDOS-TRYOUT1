#ifndef OPERTUR_MQUEUE_H
#define OPERTUR_MQUEUE_H
#define OP_MQ_MSG_MAX 4096
#define OP_MQ_DEPTH_MAX 128
#define OP_MQ_MAX_WAIT_MS 60000U
#ifdef TYPES_H
typedef struct { int64_t flags, maxmsg, msgsize, curmsgs; } mq_params_t;
void kernel_mq_init(void);
int kernel_mq_open(const char* name, int flags, uint32_t mode, const mq_params_t* attr);
int kernel_mq_unlink(const char* name);
int kernel_mq_send(int fd, const void* data, unsigned length, unsigned priority, uint64_t wait_ms);
int kernel_mq_receive(int fd, void* data, unsigned size, unsigned* priority, uint64_t wait_ms);
int kernel_mq_notify(int fd, int user_signal);
void kernel_mq_process_exit(uint64_t pid);
int kernel_mq_attr(int fd, const mq_params_t* change, mq_params_t* old);
#else
#include <sys/types.h>
#include <stddef.h>
#include <signal.h>
typedef int mqd_t;
struct mq_attr { long mq_flags, mq_maxmsg, mq_msgsize, mq_curmsgs; };
/* Owner-only, bounded queue, up to 128 messages and 4096 bytes per
 * message; the default remains 8 messages of 256 bytes. */
mqd_t mq_open(const char* name, int flags, ...);
int mq_unlink(const char* name);
int mq_close(mqd_t fd);
int mq_send(mqd_t fd, const char* message, size_t length, unsigned priority);
ssize_t mq_receive(mqd_t fd, char* message, size_t capacity, unsigned* priority);
/* Signal-only notification; block SIGUSR1 and read it via signalfd. */
int mq_notify(mqd_t fd, const struct sigevent* event);
int mq_getattr(mqd_t fd, struct mq_attr* attr);
int mq_setattr(mqd_t fd, const struct mq_attr* attr, struct mq_attr* old);
/* Native, relative-millisecond extensions; no realtime clock required. */
int mq_send_wait(mqd_t fd, const char* message, size_t length, unsigned priority, unsigned wait_ms);
ssize_t mq_receive_wait(mqd_t fd, char* message, size_t capacity, unsigned* priority, unsigned wait_ms);
#endif
#endif
