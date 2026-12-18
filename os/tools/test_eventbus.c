#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#undef NULL
#undef offsetof
#include "eventbus.h"

/* Only mock the machine-specific services used by these eventbus entry points. */
static pthread_mutex_t bus_lock = PTHREAD_MUTEX_INITIALIZER;
void spinlock_init(spinlock_t* lock, const char* name) { (void)lock; (void)name; }
void spinlock_acquire(spinlock_t* lock, cpu_flags_t* flags) {
    (void)lock;
    *flags = 0;
    assert(pthread_mutex_lock(&bus_lock) == 0);
}
void spinlock_release(spinlock_t* lock, cpu_flags_t flags) {
    (void)lock;
    (void)flags;
    assert(pthread_mutex_unlock(&bus_lock) == 0);
}
uint64_t hal_timer_get_ns(void) { return 123; }
void* kmemset(void* dest, int value, size_t len) { return memset(dest, value, len); }

static int count, entered, proceed;
static pthread_mutex_t barrier_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t barrier_cond = PTHREAD_COND_INITIALIZER;

static void normal_callback(event_t* event, void* ctx) {
    assert(event->type == EV_USER_EVENT && event->arg1 == 42);
    assert(ctx == &count);
    ++*(int*)ctx;
}

static void self_callback(event_t* event, void* ctx) {
    normal_callback(event, ctx);
    assert(eventbus_unsubscribe(EV_USER_EVENT, self_callback, ctx) == ERR_BUSY);
}

static void long_callback(event_t* event, void* ctx) {
    normal_callback(event, ctx);
    assert(pthread_mutex_lock(&barrier_lock) == 0);
    entered = 1;
    assert(pthread_cond_broadcast(&barrier_cond) == 0);
    while (!proceed) assert(pthread_cond_wait(&barrier_cond, &barrier_lock) == 0);
    assert(pthread_mutex_unlock(&barrier_lock) == 0);
}

static void post(void) { assert(eventbus_publish(EV_USER_EVENT, 42, 0, 0, 0) == ERR_OK); }
static void* dispatch(void* ignored) { (void)ignored; eventbus_dispatch(); return NULL; }

int main(void) {
    assert(eventbus_init() == ERR_OK);

    assert(eventbus_subscribe(EV_USER_EVENT, normal_callback, &count) == ERR_OK);
    assert(eventbus_subscribe(EV_USER_EVENT, normal_callback, &count) == ERR_EXIST);
    post(); eventbus_dispatch();
    assert(count == 1);
    assert(eventbus_unsubscribe(EV_USER_EVENT, normal_callback, &count) == ERR_OK);
    post(); eventbus_dispatch();
    assert(count == 1);

    assert(eventbus_subscribe(EV_USER_EVENT, self_callback, &count) == ERR_OK);
    post(); post(); eventbus_dispatch();
    assert(count == 2);
    assert(eventbus_unsubscribe(EV_USER_EVENT, self_callback, &count) == ERR_OK);

    pthread_t worker;
    assert(eventbus_subscribe(EV_USER_EVENT, long_callback, &count) == ERR_OK);
    post();
    assert(pthread_create(&worker, NULL, dispatch, NULL) == 0);
    assert(pthread_mutex_lock(&barrier_lock) == 0);
    while (!entered) assert(pthread_cond_wait(&barrier_cond, &barrier_lock) == 0);
    assert(pthread_mutex_unlock(&barrier_lock) == 0);
    assert(eventbus_unsubscribe(EV_USER_EVENT, long_callback, &count) == ERR_BUSY);
    assert(eventbus_subscribe(EV_USER_EVENT, long_callback, &count) == ERR_BUSY);

    /* A retired callback cannot claim another event; a new subscriber still can. */
    assert(eventbus_subscribe(EV_USER_EVENT, normal_callback, &count) == ERR_OK);
    post(); eventbus_dispatch();
    assert(count == 4);
    assert(eventbus_unsubscribe(EV_USER_EVENT, normal_callback, &count) == ERR_OK);
    assert(pthread_mutex_lock(&barrier_lock) == 0);
    proceed = 1;
    assert(pthread_cond_broadcast(&barrier_cond) == 0);
    assert(pthread_mutex_unlock(&barrier_lock) == 0);
    assert(pthread_join(worker, NULL) == 0);
    assert(eventbus_unsubscribe(EV_USER_EVENT, long_callback, &count) == ERR_OK);
    assert(eventbus_subscribe(EV_USER_EVENT, long_callback, &count) == ERR_OK);
    assert(eventbus_unsubscribe(EV_USER_EVENT, long_callback, &count) == ERR_OK);
    puts("PASS eventbus: delivery, removal, self-removal, concurrent retirement, reuse");
}
