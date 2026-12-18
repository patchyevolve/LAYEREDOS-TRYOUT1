#ifndef OPERTUR_EVENTFD_H
#define OPERTUR_EVENTFD_H
#define EFD_SEMAPHORE 1
#define EFD_NONBLOCK 04000
#ifdef TYPES_H
int kernel_eventfd(unsigned int initial, int flags);
#else
/* This native implementation requires EFD_NONBLOCK. */
int eventfd(unsigned int initial, int flags);
#endif
#endif
