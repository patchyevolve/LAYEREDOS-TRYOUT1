#include "kernel.h"
#include "power_request.h"
#include "init_power.h"
#include "block.h"
#include "boot_update.h"
#include "hal.h"
#include "process.h"
#include "eventbus.h"

static unsigned managed;
static unsigned request;
#define POWER_PUBLISHING 3U

void init_power_enable(void) {
    __atomic_store_n(&managed, 1, __ATOMIC_RELEASE);
}

static int init_power_pending(void) {
    unsigned mode=__atomic_load_n(&request,__ATOMIC_ACQUIRE);
    return mode==POWER_PUBLISHING?0:mode;
}

static err_t finish(unsigned mode) {
    err_t err = block_sync();
    if (err != ERR_OK) {
        kprintf("[POWER] Disk sync failed (%d); staying on\n", (int)err);
        return err;
    }
    kputs("[POWER] Block cache synced\n");
    if (mode == OP_POWER_REBOOT) hal_reboot();
    else hal_poweroff();
    return ERR_IO;
}

err_t init_power_request(unsigned mode) {
    if (mode != OP_POWER_OFF && mode != OP_POWER_REBOOT) return ERR_INVAL;
    if (!__atomic_load_n(&managed, __ATOMIC_ACQUIRE)) return finish(mode);
    if (!process_init_running()) {
        /* Still allow recovery power commands when PID 1 died without
         * leaving managed workers. Never bypass a live tracked group. */
        if (process_services_live()) return ERR_BUSY;
        return finish(mode);
    }
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&request, &expected, POWER_PUBLISHING, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return ERR_BUSY;
    process_t* actor=current_thread?current_thread->proc:NULL;
    (void)eventbus_publish(EV_POWER_REQUEST,mode,actor?actor->pid:0,0,0);
    __atomic_store_n(&request,mode,__ATOMIC_RELEASE);
    return ERR_OK;
}

extern int shell_console_power_authorized(const process_t* self);

int init_power_control(unsigned command) {
    process_t *p = current_thread ? current_thread->proc : NULL;
    if (command == OP_POWER_CONSOLE_OFF || command == OP_POWER_CONSOLE_REBOOT) {
        if (!shell_console_power_authorized(p) ||
            !__atomic_load_n(&managed, __ATOMIC_ACQUIRE))
            return ERR_PERM;
        return init_power_request(command == OP_POWER_CONSOLE_OFF ? OP_POWER_OFF : OP_POWER_REBOOT);
    }
    if (!p || p->euid || (p->pid != 1 && (command != OP_POWER_QUERY || p->ppid != 1)))
        return ERR_PERM;
    if (command == OP_INIT_BOOT_READY) return boot_update_confirm();
    unsigned mode = init_power_pending();
    if (command == OP_POWER_QUERY) return mode;
    if (command != OP_POWER_CANCEL && command != OP_POWER_FINISH) return ERR_INVAL;
    if (!mode) return ERR_INVAL;
    if (command == OP_POWER_CANCEL) {
        kputs("[POWER] Request cancelled; recovery shell remains available\n");
        __atomic_store_n(&request, 0, __ATOMIC_RELEASE);
        return ERR_OK;
    }
    /* An exited supervisor does not prove that its descendants are gone. */
    if (process_services_live()) return ERR_BUSY;
    return finish(mode);
}
