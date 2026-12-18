#include "kernel.h"
#include "tty.h"
#include "process.h"
#include "kmalloc.h"
#include "hal.h"
#include "vfs.h"
#include "net.h"
#include "fcntl.h"

tty_t tty_console;

static int tty_vfs_ioctl(vfs_node_t* node, uint64_t request, void* argp);

/* TTY VFS filesystem — wraps the line-discipline operations */
static int tty_vfs_poll(vfs_node_t* node, int events, int* revents) {
    (void)node;
    tty_t* t = &tty_console;
    int r = 0;
    cpu_flags_t _sf;
    spinlock_acquire(&t->state_lock, &_sf);
    uint32_t lflag = t->lflag;
    spinlock_release(&t->state_lock, _sf);

    if (events & POLLIN) {
        spinlock_acquire(&t->raw_lock, &_sf);
        if (lflag & TTY_ICANON) {
            if (t->line_count > 0) r |= POLLIN;
        } else {
            if (t->raw_head != t->raw_tail) r |= POLLIN;
        }
        spinlock_release(&t->raw_lock, _sf);
    }
    if (events & POLLOUT)
        r |= POLLOUT;
    *revents = r;
    return 0;
}

static vfs_file_ops_t tty_file_ops = {
    .open  = tty_vfs_open,
    .close = tty_vfs_close,
    .read  = tty_vfs_read,
    .write = tty_vfs_write,
    .ioctl = tty_vfs_ioctl,
    .poll  = tty_vfs_poll,
};

static vfs_fs_t tty_fs = {
    .name = "tty",
    .ops  = &tty_file_ops,
};

/* ── Worker (process context) for ISR-detected signals ────────────────── */

static void tty_signal_fg(int sig);
/* Drain deferred control characters in process context. In recovery the
 * kernel console also drains this mailbox while a native session owns the
 * TTY, so foreground delivery does not depend on the global worker running. */
void tty_dispatch_signals(void) {
    tty_t* t = &tty_console;
    for (unsigned n = 0; n < 16; n++) {
        cpu_flags_t flags;
        spinlock_acquire(&t->state_lock, &flags);
        int sig = t->sig_pending;
        uint64_t pgid = t->sig_pgid;
        uint32_t lflag = t->lflag;
        t->sig_pending = 0;
        spinlock_release(&t->state_lock, flags);
        if (sig <= 0) return;
        if (lflag & TTY_ECHO) {
            if (sig == SIGINT) kprintf("^C\n");
            else if (sig == SIGQUIT) kprintf("^\\\n");
            else if (sig == SIGTSTP) kprintf("^Z\n");
        }
        if (pgid) signal_send_pgid((pid_t)pgid, sig);
    }
}

static void tty_signal_worker(void* data) {
    (void)data;
    tty_dispatch_signals();
}

/* Caller holds vfs_global_lock. Every live descriptor owns a reference. */
static void tty_install_stdio(vfs_fd_t* table) {
    vfs_node_t* node=&tty_console.node;
    for (int i=0;i<3;i++) {
        table[i]=(vfs_fd_t){.node=node,.flags=i?O_WRONLY:O_RDONLY,.used=1};
        __sync_fetch_and_add(&node->refcount,1);
    }
}

int tty_bind_stdio(process_t* proc) {
    if (!proc || tty_console.node.fs!=&tty_fs) return ERR_INVAL;
    cpu_flags_t flags;
    spinlock_acquire(&vfs_global_lock,&flags);
    int busy=proc->fds[0].used || proc->fds[1].used || proc->fds[2].used;
    if (!busy) tty_install_stdio(proc->fds);
    spinlock_release(&vfs_global_lock,flags);
    return busy?ERR_BUSY:ERR_OK;
}

void tty_init(void) {
    tty_t* t = &tty_console;

    spinlock_init(&t->raw_lock, "tty_raw");
    spinlock_init(&t->state_lock, "tty_state");
    wait_queue_init(&t->raw_waitq);
    wait_queue_init(&t->canon_waitq);

    /* Initialize termios defaults */
    t->lflag = TTY_ECHO | TTY_ICANON | TTY_ISIG | TTY_ECHOE;
    t->cc[TTY_VINTR]  = TTY_DEF_INTR;
    t->cc[TTY_VQUIT]  = TTY_DEF_QUIT;
    t->cc[TTY_VERASE] = TTY_DEF_ERASE;
    t->cc[TTY_VEOF]   = TTY_DEF_EOF;
    t->cc[TTY_VSUSP]  = TTY_DEF_SUSP;

    /* Job control: default foreground pgid = 0 (kernel) */
    t->fg_pgid = 0;
    t->session = 0;

    /* Signal work item */
    t->sig_pending = 0;
    list_init(&t->sig_work.node);
    t->sig_work.func  = tty_signal_worker;
    t->sig_work.data  = t;
    t->sig_work.state = 2;  /* start as "done" so first schedule works */

    /* Set up the VFS node */
    vfs_node_t* n = &t->node;
    kmemset(n, 0, sizeof(*n));
    kstrncpy(n->name, "ttyS0", VFS_MAX_NAME - 1);
    n->flags = 0;
    n->size  = 0;
    n->fs    = &tty_fs;
    n->private_data = t;

    /* stderr and stdout are real writable descriptors, not exceptions
     * to VFS access checks. Each installed slot holds a TTY reference. */
    vfs_fd_t* ft=vfs_get_fd_table();
    process_t* init_proc=process_find(1);
    cpu_flags_t flags;
    spinlock_acquire(&vfs_global_lock,&flags);
    tty_install_stdio(ft);
    if (init_proc && init_proc->fds!=ft) tty_install_stdio(init_proc->fds);
    spinlock_release(&vfs_global_lock,flags);

    kprintf("[TTY] Console terminal initialised\n");
}

/* ── ISR interface: push byte into raw ring buffer ──────────────────────── */

void tty_input_push(char c) {
    tty_t* t = &tty_console;

    /* ISR context: check for immediate signal delivery to foreground pg */
    cpu_flags_t _sf;
    spinlock_acquire(&t->state_lock, &_sf);
    if ((t->lflag & TTY_ISIG) && t->fg_pgid > 0) {
        int sig = 0;
        if (c == t->cc[TTY_VINTR])  sig = SIGINT;
        else if (c == t->cc[TTY_VQUIT]) sig = SIGQUIT;
        else if (c == t->cc[TTY_VSUSP]) sig = SIGTSTP;
        if (sig) {
            t->sig_pending = sig;
            t->sig_pgid = t->fg_pgid;
            spinlock_release(&t->state_lock, _sf);
            /* The queue coalesces pending posts and preserves one rerun
             * if the worker is still draining the mailbox. */
            work_queue_schedule(&system_wq, &t->sig_work);
            return; /* consume the byte — don't push to buffer */
        }
    }
    spinlock_release(&t->state_lock, _sf);

    /* Normal path: push into raw ring buffer */
    cpu_flags_t _sflags;
    spinlock_acquire(&t->raw_lock, &_sflags);
    int next = (t->raw_head + 1) % TTY_BUF_SIZE;
    if (next != t->raw_tail) {
        t->raw_buf[t->raw_head] = c;
        t->raw_head = next;
    }
    spinlock_release(&t->raw_lock, _sflags);
    /* Wake any waiting reader (shell or canonical) */
    sched_wake(&t->raw_waitq);
}

/* Put the whole three-byte arrow in the raw ring, or none of it.
 * Never send keyboard escape sequences to canonical login or applications.
 * Match the documented raw_lock -> state_lock order. */
void tty_input_history_key(int up) {
    tty_t* t = &tty_console;
    cpu_flags_t raw_flags, state_flags;
    int ready = 0;
    spinlock_acquire(&t->raw_lock, &raw_flags);
    spinlock_acquire(&t->state_lock, &state_flags);
    if (t->fg_pgid && !(t->lflag & TTY_ICANON)) {
        int head = t->raw_head, tail = t->raw_tail;
        int free = (tail - head - 1 + TTY_BUF_SIZE) % TTY_BUF_SIZE;
        if (free >= 3) {
            t->raw_buf[head] = 27;
            t->raw_buf[(head+1) % TTY_BUF_SIZE] = '[';
            t->raw_buf[(head+2) % TTY_BUF_SIZE] = up ? 'A' : 'B';
            __atomic_store_n(&t->raw_head, (head+3) % TTY_BUF_SIZE, __ATOMIC_RELEASE);
            ready = 1;
        }
    }
    spinlock_release(&t->state_lock, state_flags);
    spinlock_release(&t->raw_lock, raw_flags);
    if (ready) sched_wake(&t->raw_waitq);
}

/* ── Raw byte read (for shell – bypasses line discipline) ───────────────── */

char tty_getchar(void) {
    tty_t* t = &tty_console;
    for (;;) {
        cpu_flags_t flags = hal_save_irq();
        if (t->raw_head != t->raw_tail) {
            char c = t->raw_buf[t->raw_tail];
            t->raw_tail = (t->raw_tail + 1) % TTY_BUF_SIZE;
            hal_restore_irq(flags);
            return c;
        }
        /* Interrupts disabled: ISR cannot insert a wakeup
         * between check (above) and block (below). */
        sched_block(&t->raw_waitq);
        hal_restore_irq(flags);
    }
}

/* ── Internal: read one raw byte (used by line discipline) ──────────────── */

static char tty_read_raw_byte(void) {
    return tty_getchar();
}

/* ── Internal: send signal to foreground process group ──────────────────── */

static void tty_signal_fg(int sig) {
    cpu_flags_t _sf;
    spinlock_acquire(&tty_console.state_lock, &_sf);
    uint64_t pgid = tty_console.fg_pgid;
    spinlock_release(&tty_console.state_lock, _sf);
    if (pgid <= 0) return;
    signal_send_pgid((pid_t)pgid, sig);
}

/* ── Line discipline processing (returns when a line is ready) ──────────── */

static int tty_process_canon(char* buf, uint64_t count, uint32_t lflag, const char* cc) {
    tty_t* t = &tty_console;
    int nread = 0;

    for (;;) {
        /* If we already have a complete line and copied some data, return */
        if (t->line_count > 0) {
            cpu_flags_t _sflags;
            spinlock_acquire(&t->raw_lock, &_sflags);
            if (t->line_count > 0) {
                /* Copy from line_buf — the completed line is at the start
                 * of line_buf followed by a '\0'.  After copy we compact
                 * any remaining partial line. */

                /* Find the end of the first completed line */
                int end = 0;
                while (end < t->line_pos && t->line_buf[end] != '\0')
                    end++;

                int to_copy = end;
                if (to_copy > (int)count) to_copy = (int)count;

                /* Copy line to user buffer */
                for (int i = 0; i < to_copy; i++)
                    buf[nread++] = t->line_buf[i];

                /* Remove the completed line from the buffer */
                /* Only skip a terminator that is present. */
                int consumed = end + (end < t->line_pos);
                int remaining = t->line_pos - consumed;
                for (int i = 0; i < remaining; i++)
                    t->line_buf[i] = t->line_buf[consumed + i];
                t->line_pos = remaining;
                t->line_count--;

                spinlock_release(&t->raw_lock, _sflags);
                return nread;
            }
            spinlock_release(&t->raw_lock, _sflags);
        }

        /* Read a raw byte (blocks until available) */
        char c = tty_read_raw_byte();

        /* Check for signal characters */
        if (lflag & TTY_ISIG) {
            if (c == cc[TTY_VINTR]) {
                if (lflag & TTY_ECHO) kprintf("^C\n");
                tty_signal_fg(SIGINT);
                return -1; /* read interrupted */
            }
            if (c == cc[TTY_VQUIT]) {
                if (lflag & TTY_ECHO) kprintf("^\\\n");
                tty_signal_fg(SIGQUIT);
                return -1;
            }
            if (c == cc[TTY_VSUSP]) {
                if (lflag & TTY_ECHO) kprintf("^Z\n");
                tty_signal_fg(SIGTSTP);
                return -1;
            }
        }

        /* Canonical mode processing */
        if (lflag & TTY_ICANON) {
            if ((c == '\b' || c == 127) && t->line_pos > 0) {
                /* Backspace / erase */
                t->line_pos--;
                if (lflag & TTY_ECHOE) {
                    kprintf("\b \b");
                } else if (lflag & TTY_ECHO) {
                    kprintf("\b \b");
                }
                continue;
            }

            if (c == '\r') c = '\n';

            if (c == '\n') {
                /* Regular characters reserve the final byte precisely
                 * so a full line can still be terminated. */
                if (t->line_pos < (int)sizeof(t->line_buf)) {
                    t->line_buf[t->line_pos] = '\0';
                    t->line_pos++;
                }
                t->line_count++;
                if (lflag & TTY_ECHO) kputchar('\n');

                /* A line is ready — next loop iteration will copy it */
                continue;
            }

            if (c == cc[TTY_VEOF]) {
                /* Ctrl-D: return EOF condition */
                if (t->line_pos > 0) {
                    /* If there's partial line data, flush it as if newline */
                    t->line_buf[t->line_pos] = '\0';
                    t->line_pos++;
                    t->line_count++;
                    continue;
                }
                /* Empty line → return 0 (EOF) */
                return 0;
            }

            /* Regular character */
            if (t->line_pos < (int)sizeof(t->line_buf) - 1) {
                t->line_buf[t->line_pos++] = c;
                if (lflag & TTY_ECHO) {
                    if (c < 32 && c != '\t') {
                        kprintf("^%c", (char)('A' + c - 1));
                    } else {
                        kputchar(c);
                    }
                }
            }
            /* If buffer full, we just drop the character */
        } else {
            /* Raw mode: return bytes immediately */
            if (nread < (int)count) {
                buf[nread++] = c;
                if (lflag & TTY_ECHO) kputchar(c);
            }
            if (nread > 0) return nread;
        }
    }
}

/* Enabled before userspace starts in the opt-in login profile. */
static int protected_console; /* under tty_console.state_lock */

void tty_protect_login_console(void) {
    cpu_flags_t flags;
    spinlock_acquire(&tty_console.state_lock, &flags);
    protected_console = 1;
    spinlock_release(&tty_console.state_lock, flags);
}

/* Called only after all prior login processes and readers are gone. Use
 * separate locks: ISR input takes state and raw locks sequentially. */
void tty_reset_login_console(void) {
    tty_t* t = &tty_console;
    cpu_flags_t flags;
    spinlock_acquire(&t->state_lock, &flags);
    t->fg_pgid = 0;
    t->sig_pending = 0;
    t->sig_pgid = 0;
    t->lflag = TTY_ECHO | TTY_ICANON | TTY_ISIG | TTY_ECHOE;
    kmemset(t->cc, 0, sizeof t->cc);
    t->cc[TTY_VINTR] = TTY_DEF_INTR;
    t->cc[TTY_VQUIT] = TTY_DEF_QUIT;
    t->cc[TTY_VERASE] = TTY_DEF_ERASE;
    t->cc[TTY_VEOF] = TTY_DEF_EOF;
    t->cc[TTY_VSUSP] = TTY_DEF_SUSP;
    spinlock_release(&t->state_lock, flags);
    spinlock_acquire(&t->raw_lock, &flags);
    t->raw_head = t->raw_tail = t->line_pos = t->line_count = 0;
    kmemset(t->raw_buf, 0, sizeof t->raw_buf);
    kmemset(t->line_buf, 0, sizeof t->line_buf);
    spinlock_release(&t->raw_lock, flags);
}

/* Caller holds the state lock. The foreground group owns input and echo. */
static int tty_login_foreground(tty_t* t) {
    process_t* proc = current_thread ? current_thread->proc : NULL;
    return !protected_console || !proc || (t->fg_pgid && proc->pgid == t->fg_pgid);
}

/* ── Helper: check if calling process is in background ────────────────── */
static int tty_is_bg(void) {
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (!proc) return 0;
    cpu_flags_t _sf;
    spinlock_acquire(&tty_console.state_lock, &_sf);
    uint64_t fg = tty_console.fg_pgid;
    spinlock_release(&tty_console.state_lock, _sf);
    if (fg <= 0) return 0;
    return (proc->pgid != fg) ? 1 : 0;
}

/* ── VFS operations ─────────────────────────────────────────────────────── */

int tty_vfs_open(vfs_node_t* node) {
    (void)node;
    return 0;
}

int tty_vfs_close(vfs_node_t* node) {
    (void)node;
    return 0;
}

int64_t tty_vfs_read(vfs_node_t* node, void* buf, uint64_t count, uint64_t offset) {
    (void)offset;
    (void)node; /* always uses tty_console */

    tty_t* t = &tty_console;
    cpu_flags_t _sf;
    uint32_t lflag;
    char cc[TTY_CC_NCCS];
    spinlock_acquire(&t->state_lock, &_sf);
    if (!tty_login_foreground(t)) {
        spinlock_release(&t->state_lock, _sf);
        return ERR_PERM;
    }
    lflag = t->lflag;
    kmemcpy(cc, t->cc, TTY_CC_NCCS);
    spinlock_release(&t->state_lock, _sf);

    /* SIGTTIN: background process reading from TTY */
    if (tty_is_bg()) {
        process_t* proc = current_thread ? current_thread->proc : NULL;
        if (proc) {
            signal_send(proc->pid, SIGTTIN);
            signal_process(proc);
            return 0;
        }
    }

    if (lflag & TTY_ICANON) {
        int ret = tty_process_canon((char*)buf, count, lflag, cc);
        if (ret < 0) return 0; /* signal interrupted → return 0 bytes */
        return ret;
    }

    /* Raw mode: copy bytes from raw buffer */
    int nread = 0;
    while (nread < (int)count) {
        char c = tty_read_raw_byte();
        if (lflag & TTY_ISIG) {
            if (c == cc[TTY_VINTR]) {
                tty_signal_fg(SIGINT);
                return nread > 0 ? nread : 0;
            }
            if (c == cc[TTY_VSUSP]) {
                tty_signal_fg(SIGTSTP);
                return nread > 0 ? nread : 0;
            }
            if (c == cc[TTY_VQUIT]) {
                tty_signal_fg(SIGQUIT);
                return nread > 0 ? nread : 0;
            }
        }
        ((char*)buf)[nread++] = c;
        if (lflag & TTY_ECHO) kputchar(c);
    }
    return nread;
}

int64_t tty_vfs_write(vfs_node_t* node, const void* buf, uint64_t count, uint64_t offset) {
    (void)node;
    (void)offset;

    tty_t* t = &tty_console;

    cpu_flags_t _sf;
    spinlock_acquire(&t->state_lock, &_sf);
    uint32_t lflag = t->lflag;
    spinlock_release(&t->state_lock, _sf);

    /* SIGTTOU: background process writing to TTY with TOSTOP */
    if (tty_is_bg() && (lflag & TTY_TOSTOP)) {
        process_t* proc = current_thread ? current_thread->proc : NULL;
        if (proc) {
            signal_send(proc->pid, SIGTTOU);
            signal_process(proc);
            return (int64_t)count; /* consume the write silently */
        }
    }

    kconsole_write(buf, (size_t)count);
    return (int64_t)count;
}

/* ── TTY ioctl ──────────────────────────────────────────────────────────── */

int tty_vfs_ioctl(vfs_node_t* node, uint64_t request, void* argp) {
    (void)node;
    tty_t* t = &tty_console;
    cpu_flags_t _sf;

    switch (request) {
        case TCGETATTR: {
            termios_t ti;
            spinlock_acquire(&t->state_lock, &_sf);
            ti.c_lflag = t->lflag;
            for (int i = 0; i < TTY_CC_NCCS; i++)
                ti.c_cc[i] = t->cc[i];
            spinlock_release(&t->state_lock, _sf);
            if (copy_to_user(argp, &ti, sizeof(ti)) != 0)
                return -1;
            return 0;
        }
        case TCSETATTR: {
            termios_t ti;
            if (copy_from_user(&ti, argp, sizeof(ti)) != 0)
                return -1;
            spinlock_acquire(&t->state_lock, &_sf);
            if (!tty_login_foreground(t)) {
                spinlock_release(&t->state_lock, _sf);
                return ERR_PERM;
            }
            t->lflag = ti.c_lflag;
            for (int i = 0; i < TTY_CC_NCCS; i++)
                t->cc[i] = ti.c_cc[i];
            spinlock_release(&t->state_lock, _sf);
            return 0;
        }
        case TIOCGPGRP: {
            spinlock_acquire(&t->state_lock, &_sf);
            pid_t pgid = (pid_t)t->fg_pgid;
            spinlock_release(&t->state_lock, _sf);
            if (copy_to_user(argp, &pgid, sizeof(pgid)) != 0)
                return -1;
            return 0;
        }
        case TIOCSPGRP: {
            pid_t pgid;
            if (copy_from_user(&pgid, argp, sizeof(pgid)) != 0)
                return -1;
            spinlock_acquire(&t->state_lock, &_sf);
            /* Protected console transfers use the session-owner API. */
            if (protected_console) {
                spinlock_release(&t->state_lock, _sf);
                return ERR_PERM;
            }
            t->fg_pgid = (uint64_t)pgid;
            spinlock_release(&t->state_lock, _sf);
            return 0;
        }
        default:
            return -1;
    }
}

/* ── Job control ────────────────────────────────────────────────────────── */

uint64_t tty_get_fg_pgid(void) {
    cpu_flags_t _sf;
    spinlock_acquire(&tty_console.state_lock, &_sf);
    uint64_t pg = tty_console.fg_pgid;
    spinlock_release(&tty_console.state_lock, _sf);
    return pg;
}

void tty_set_fg_pgid(uint64_t pgid) {
    cpu_flags_t _sf;
    spinlock_acquire(&tty_console.state_lock, &_sf);
    tty_console.fg_pgid = pgid;
    spinlock_release(&tty_console.state_lock, _sf);
}
