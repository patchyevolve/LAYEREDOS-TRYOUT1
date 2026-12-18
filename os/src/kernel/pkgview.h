#ifndef PKGVIEW_H
#define PKGVIEW_H
#include "types.h"
err_t pkgview_mount(void);
int64_t pkgview_writer(uint64_t pid, unsigned op, unsigned generation);
void pkgview_drop_writer(uint64_t pid);
#endif
