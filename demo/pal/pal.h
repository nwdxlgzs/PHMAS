/**
 * PAL — Platform Abstraction Layer (instance-based)
 *
 * Unified interface over Win32 and POSIX thread/sync primitives.
 * Instance-based design: pal_create() accepts a PHMAS heap pointer;
 * all PAL allocations (thread/mutex/cond structs) route through it.
 * Pass NULL for heap to fall back to system calloc/free.
 */

#ifndef PAL_H
#define PAL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ================================================================
 * PAL Instance
 * ================================================================ */

typedef struct pal_t {
    void* heap;  /* phmas_t* or NULL for system calloc fallback */
} pal_t;

/** Create a PAL instance. Allocated from heap if non-NULL, else calloc. */
pal_t* pal_create(void* heap);

/** Destroy a PAL instance. Does NOT free threads/mutexes/conds —
 *  those must be destroyed individually before calling this. */
void pal_destroy(pal_t* pal);

/** Free memory that was allocated through this PAL instance. */
void pal_free(pal_t* pal, void* ptr);

/* ================================================================
 * Thread
 * ================================================================ */

typedef struct pal_thread_t pal_thread_t;
typedef void (*pal_thread_entry_t)(void* arg);

pal_thread_t* pal_thread_create(pal_t* pal, pal_thread_entry_t entry, void* arg, size_t stack_size);
void pal_thread_join(pal_thread_t* thread);
void pal_thread_detach(pal_thread_t* thread);
void pal_thread_yield(void);
pal_thread_t* pal_thread_self(pal_t* pal);

/* ================================================================
 * Mutex (non-recursive)
 * ================================================================ */

typedef struct pal_mutex_t pal_mutex_t;

pal_mutex_t* pal_mutex_create(pal_t* pal);
void         pal_mutex_lock(pal_mutex_t* mutex);
int          pal_mutex_trylock(pal_mutex_t* mutex);   /* 0 = success */
void         pal_mutex_unlock(pal_mutex_t* mutex);
void         pal_mutex_destroy(pal_mutex_t* mutex);

/* ================================================================
 * Condition Variable
 * ================================================================ */

typedef struct pal_cond_t pal_cond_t;

pal_cond_t* pal_cond_create(pal_t* pal);
void pal_cond_wait(pal_cond_t* cond, pal_mutex_t* mutex);
void pal_cond_signal(pal_cond_t* cond);
void pal_cond_broadcast(pal_cond_t* cond);
void pal_cond_destroy(pal_cond_t* cond);

/* ================================================================
 * Atomics (stateless — no PAL instance needed)
 * ================================================================ */

typedef struct { volatile uint32_t value; } pal_atomic32_t;

uint32_t pal_atomic_load(pal_atomic32_t* a);
void     pal_atomic_store(pal_atomic32_t* a, uint32_t val);
uint32_t pal_atomic_fetch_add(pal_atomic32_t* a, uint32_t val);
uint32_t pal_atomic_fetch_sub(pal_atomic32_t* a, uint32_t val);
int      pal_atomic_cas(pal_atomic32_t* a, uint32_t expected, uint32_t desired);

static inline uint32_t pal_atomic_inc(pal_atomic32_t* a) { return pal_atomic_fetch_add(a, 1) + 1; }
static inline uint32_t pal_atomic_dec(pal_atomic32_t* a) { return pal_atomic_fetch_sub(a, 1) - 1; }

/* ================================================================
 * Time (stateless — no PAL instance needed)
 * ================================================================ */

uint64_t pal_time_ms(void);
uint64_t pal_time_us(void);
void     pal_sleep_ms(uint32_t ms);

/* ================================================================
 * Platform detection
 * ================================================================ */

#if defined(_WIN32) || defined(_WIN64) || defined(__MINGW32__)
  #define PAL_WINDOWS 1
#elif defined(__APPLE__)
  #define PAL_MACOS 1
#elif defined(__linux__)
  #define PAL_LINUX 1
#else
  #define PAL_GENERIC 1
#endif

#ifdef __cplusplus
}
#endif

#endif /* PAL_H */
