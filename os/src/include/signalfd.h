#ifndef OPERTUR_SIGNALFD_H
#define OPERTUR_SIGNALFD_H
#define SFD_NONBLOCK 04000
#ifdef TYPES_H
int kernel_signalfd(uint64_t mask, int flags);
uint64_t service_signal_mask(uint64_t user_mask);
uint64_t service_signal_user_mask(uint64_t kernel_mask);
#else
#include <signal.h>
/* Native subset: create-only signalfd for blocked SIGTERM and SIGCHLD.
 * Only ssi_signo is currently populated. */
struct signalfd_siginfo { unsigned int ssi_signo; unsigned char reserved[124]; };
int signalfd(int fd, const sigset_t* mask, int flags);
#endif
#endif
