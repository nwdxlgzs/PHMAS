/**
 * PAL — POSIX (Linux / macOS) Implementation (instance-based)
 */

#include "pal.h"

#if defined(PAL_LINUX) || defined(PAL_MACOS)

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 199309L
#endif

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#ifdef PAL_MACOS
#include <mach/mach_time.h>
#endif

#include "../../include/phmas/phmas.h"

/* ================================================================
 * PAL Instance
 * ================================================================ */

pal_t* pal_create(void* heap) {
    if (heap) { pal_t* p = (pal_t*)phmas_malloc((phmas_t*)heap, sizeof(pal_t)); if (p) { p->heap = heap; return p; } }
    pal_t* p = (pal_t*)calloc(1, sizeof(pal_t));
    if (p) p->heap = NULL;
    return p;
}

void pal_destroy(pal_t* pal) {
    if (!pal) return;
    if (pal->heap) phmas_free((phmas_t*)pal->heap, pal); else free(pal);
}

void pal_free(pal_t* pal, void* ptr) {
    if (!ptr) return;
    if (pal && pal->heap) phmas_free((phmas_t*)pal->heap, ptr); else free(ptr);
}

static inline void* pal_alloc(pal_t* pal, size_t sz) {
    if (pal && pal->heap) { void* p = phmas_malloc((phmas_t*)pal->heap, sz); if (p) memset(p, 0, sz); return p; }
    return calloc(1, sz);
}
static inline void pal_dealloc(pal_t* pal, void* p) {
    if (pal && pal->heap) phmas_free((phmas_t*)pal->heap, p); else free(p);
}

/* ================================================================
 * Thread
 * ================================================================ */

struct pal_thread_t {
    pthread_t handle;
    pal_thread_entry_t entry;
    void* arg;
    bool running, detached;
    pal_t* pal;
};

static void* pal_thread_proc(void* param) {
    pal_thread_t* t = (pal_thread_t*)param;
    t->entry(t->arg);
    t->running = false;
    if (t->detached) pal_dealloc(t->pal, t);
    return NULL;
}

pal_thread_t* pal_thread_create(pal_t* pal, pal_thread_entry_t entry, void* arg, size_t stack_size) {
    pal_thread_t* t = (pal_thread_t*)pal_alloc(pal, sizeof(pal_thread_t));
    if (!t) return NULL;
    t->entry = entry; t->arg = arg; t->pal = pal; t->running = true;
    pthread_attr_t attr; pthread_attr_init(&attr);
    if (stack_size > 0) pthread_attr_setstacksize(&attr, stack_size);
    int rc = pthread_create(&t->handle, &attr, pal_thread_proc, t);
    pthread_attr_destroy(&attr);
    if (rc != 0) { pal_dealloc(pal, t); return NULL; }
    return t;
}

void pal_thread_join(pal_thread_t* thread) {
    if (!thread) return;
    pthread_join(thread->handle, NULL);
    pal_dealloc(thread->pal, thread);
}

void pal_thread_detach(pal_thread_t* thread) {
    if (!thread) return;
    thread->detached = true;
    pthread_detach(thread->handle);
}

void pal_thread_yield(void) { sched_yield(); }

pal_thread_t* pal_thread_self(pal_t* pal) {
    pal_thread_t* t = (pal_thread_t*)pal_alloc(pal, sizeof(pal_thread_t));
    if (!t) return NULL;
    t->handle = pthread_self(); t->pal = pal; t->running = true;
    return t;
}

/* ================================================================
 * Mutex
 * ================================================================ */

struct pal_mutex_t { pthread_mutex_t mutex; pal_t* pal; };

pal_mutex_t* pal_mutex_create(pal_t* pal) {
    pal_mutex_t* m = (pal_mutex_t*)pal_alloc(pal, sizeof(pal_mutex_t));
    if (!m) return NULL;
    pthread_mutexattr_t attr; pthread_mutexattr_init(&attr);
#if defined(PTHREAD_MUTEX_NORMAL)
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_NORMAL);
#elif defined(PTHREAD_MUTEX_ERRORCHECK)
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
#endif
    pthread_mutex_init(&m->mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    m->pal = pal;
    return m;
}

void pal_mutex_lock(pal_mutex_t* m) { if (m) pthread_mutex_lock(&m->mutex); }
int  pal_mutex_trylock(pal_mutex_t* m) { return m ? pthread_mutex_trylock(&m->mutex) : -1; }
void pal_mutex_unlock(pal_mutex_t* m) { if (m) pthread_mutex_unlock(&m->mutex); }
void pal_mutex_destroy(pal_mutex_t* m) { if (m) { pthread_mutex_destroy(&m->mutex); pal_dealloc(m->pal, m); } }

/* ================================================================
 * Condition Variable
 * ================================================================ */

struct pal_cond_t { pthread_cond_t cond; pal_t* pal; };

pal_cond_t* pal_cond_create(pal_t* pal) {
    pal_cond_t* c = (pal_cond_t*)pal_alloc(pal, sizeof(pal_cond_t));
    if (!c) return NULL;
    pthread_condattr_t attr; pthread_condattr_init(&attr);
    pthread_cond_init(&c->cond, &attr);
    pthread_condattr_destroy(&attr);
    c->pal = pal;
    return c;
}

void pal_cond_wait(pal_cond_t* c, pal_mutex_t* m) { if (c && m) pthread_cond_wait(&c->cond, &m->mutex); }
void pal_cond_signal(pal_cond_t* c) { if (c) pthread_cond_signal(&c->cond); }
void pal_cond_broadcast(pal_cond_t* c) { if (c) pthread_cond_broadcast(&c->cond); }
void pal_cond_destroy(pal_cond_t* c) { if (c) { pthread_cond_destroy(&c->cond); pal_dealloc(c->pal, c); } }

/* ================================================================
 * Atomics
 * ================================================================ */

uint32_t pal_atomic_load(pal_atomic32_t* a) { return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST); }
void     pal_atomic_store(pal_atomic32_t* a, uint32_t val) { __atomic_store_n(&a->value, val, __ATOMIC_SEQ_CST); }
uint32_t pal_atomic_fetch_add(pal_atomic32_t* a, uint32_t val) { return __atomic_fetch_add(&a->value, val, __ATOMIC_SEQ_CST); }
uint32_t pal_atomic_fetch_sub(pal_atomic32_t* a, uint32_t val) { return __atomic_fetch_sub(&a->value, val, __ATOMIC_SEQ_CST); }
int      pal_atomic_cas(pal_atomic32_t* a, uint32_t expected, uint32_t desired) {
    uint32_t exp = expected; return __atomic_compare_exchange_n(&a->value, &exp, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/* ================================================================
 * Time
 * ================================================================ */

#ifdef PAL_MACOS
uint64_t pal_time_ms(void) { static mach_timebase_info_data_t tbi = {0}; if (!tbi.denom) mach_timebase_info(&tbi); return mach_absolute_time() * tbi.numer / tbi.denom / 1000000; }
uint64_t pal_time_us(void) { static mach_timebase_info_data_t tbi = {0}; if (!tbi.denom) mach_timebase_info(&tbi); return mach_absolute_time() * tbi.numer / tbi.denom / 1000; }
#else
uint64_t pal_time_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000; }
uint64_t pal_time_us(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000; }
#endif

void pal_sleep_ms(uint32_t ms) { struct timespec ts; ts.tv_sec = ms / 1000; ts.tv_nsec = (long)(ms % 1000) * 1000000L; nanosleep(&ts, NULL); }

#endif /* PAL_LINUX || PAL_MACOS */
