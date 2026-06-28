/**
 * PAL — Windows (Win32) Implementation (instance-based)
 */

#include "pal.h"

#ifdef PAL_WINDOWS

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif

#include <windows.h>
#include <stdlib.h>
#include <string.h>

/* PHMAS integration — include for phmas_malloc/phmas_free */
#include "../../include/phmas/phmas.h"

/* ================================================================
 * PAL Instance
 * ================================================================ */

pal_t* pal_create(void* heap) {
    if (heap) {
        pal_t* p = (pal_t*)phmas_malloc((phmas_t*)heap, sizeof(pal_t));
        if (p) { p->heap = heap; return p; }
    }
    pal_t* p = (pal_t*)calloc(1, sizeof(pal_t));
    if (p) p->heap = NULL;
    return p;
}

void pal_destroy(pal_t* pal) {
    if (!pal) return;
    if (pal->heap) phmas_free((phmas_t*)pal->heap, pal);
    else free(pal);
}

void pal_free(pal_t* pal, void* ptr) {
    if (!ptr) return;
    if (pal && pal->heap) phmas_free((phmas_t*)pal->heap, ptr);
    else free(ptr);
}

static inline void* pal_alloc(pal_t* pal, size_t sz) {
    if (pal && pal->heap) { void* p = phmas_malloc((phmas_t*)pal->heap, sz); if (p) memset(p, 0, sz); return p; }
    return calloc(1, sz);
}
static inline void pal_dealloc(pal_t* pal, void* p) {
    if (pal && pal->heap) phmas_free((phmas_t*)pal->heap, p);
    else free(p);
}

/* ================================================================
 * Thread
 * ================================================================ */

struct pal_thread_t {
    HANDLE handle;
    DWORD  id;
    pal_thread_entry_t entry;
    void*  arg;
    bool   detached;
    pal_t* pal;  /* for deallocation */
};

static DWORD WINAPI pal_thread_proc(LPVOID param) {
    pal_thread_t* t = (pal_thread_t*)param;
    t->entry(t->arg);
    if (t->detached) {
        CloseHandle(t->handle);
        pal_dealloc(t->pal, t);
    }
    return 0;
}

pal_thread_t* pal_thread_create(pal_t* pal, pal_thread_entry_t entry, void* arg, size_t stack_size) {
    pal_thread_t* t = (pal_thread_t*)pal_alloc(pal, sizeof(pal_thread_t));
    if (!t) return NULL;
    t->entry = entry;
    t->arg = arg;
    t->pal = pal;

    t->handle = CreateThread(NULL, (SIZE_T)stack_size, pal_thread_proc, t, 0, &t->id);
    if (!t->handle) { pal_dealloc(pal, t); return NULL; }
    return t;
}

void pal_thread_join(pal_thread_t* thread) {
    if (!thread) return;
    WaitForSingleObject(thread->handle, INFINITE);
    CloseHandle(thread->handle);
    pal_dealloc(thread->pal, thread);
}

void pal_thread_detach(pal_thread_t* thread) {
    if (!thread) return;
    thread->detached = true;
    /* Thread proc self-cleans up when it exits */
}

void pal_thread_yield(void) { SwitchToThread(); }

pal_thread_t* pal_thread_self(pal_t* pal) {
    pal_thread_t* t = (pal_thread_t*)pal_alloc(pal, sizeof(pal_thread_t));
    if (!t) return NULL;
    t->id = GetCurrentThreadId();
    t->handle = GetCurrentThread();
    t->pal = pal;
    return t;
}

/* ================================================================
 * Mutex (SRWLOCK — non-recursive)
 * ================================================================ */

struct pal_mutex_t {
    SRWLOCK srw;
    pal_t*  pal;
};

pal_mutex_t* pal_mutex_create(pal_t* pal) {
    pal_mutex_t* m = (pal_mutex_t*)pal_alloc(pal, sizeof(pal_mutex_t));
    if (!m) return NULL;
    InitializeSRWLock(&m->srw);
    m->pal = pal;
    return m;
}

void pal_mutex_lock(pal_mutex_t* mutex) { if (mutex) AcquireSRWLockExclusive(&mutex->srw); }
int  pal_mutex_trylock(pal_mutex_t* mutex) { return mutex && TryAcquireSRWLockExclusive(&mutex->srw) ? 0 : -1; }
void pal_mutex_unlock(pal_mutex_t* mutex) { if (mutex) ReleaseSRWLockExclusive(&mutex->srw); }

void pal_mutex_destroy(pal_mutex_t* mutex) {
    if (!mutex) return;
    pal_dealloc(mutex->pal, mutex);
}

/* ================================================================
 * Condition Variable
 * ================================================================ */

struct pal_cond_t {
    CONDITION_VARIABLE cv;
    pal_t* pal;
};

pal_cond_t* pal_cond_create(pal_t* pal) {
    pal_cond_t* c = (pal_cond_t*)pal_alloc(pal, sizeof(pal_cond_t));
    if (!c) return NULL;
    InitializeConditionVariable(&c->cv);
    c->pal = pal;
    return c;
}

void pal_cond_wait(pal_cond_t* cond, pal_mutex_t* mutex) {
    if (cond && mutex) SleepConditionVariableSRW(&cond->cv, &mutex->srw, INFINITE, 0);
}
void pal_cond_signal(pal_cond_t* cond) { if (cond) WakeConditionVariable(&cond->cv); }
void pal_cond_broadcast(pal_cond_t* cond) { if (cond) WakeAllConditionVariable(&cond->cv); }

void pal_cond_destroy(pal_cond_t* cond) {
    if (!cond) return;
    pal_dealloc(cond->pal, cond);
}

/* ================================================================
 * Atomics
 * ================================================================ */

uint32_t pal_atomic_load(pal_atomic32_t* a)    { return InterlockedCompareExchange((LONG volatile*)&a->value, 0, 0); }
void     pal_atomic_store(pal_atomic32_t* a, uint32_t val) { InterlockedExchange((LONG volatile*)&a->value, (LONG)val); }
uint32_t pal_atomic_fetch_add(pal_atomic32_t* a, uint32_t val) { return (uint32_t)InterlockedExchangeAdd((LONG volatile*)&a->value, (LONG)val); }
uint32_t pal_atomic_fetch_sub(pal_atomic32_t* a, uint32_t val) { return (uint32_t)InterlockedExchangeAdd((LONG volatile*)&a->value, -(LONG)val); }
int      pal_atomic_cas(pal_atomic32_t* a, uint32_t expected, uint32_t desired) {
    return InterlockedCompareExchange((LONG volatile*)&a->value, (LONG)desired, (LONG)expected) == (LONG)expected ? 1 : 0;
}

/* ================================================================
 * Time
 * ================================================================ */

static double pal_qpc_freq_ms = 0.0, pal_qpc_freq_us = 0.0;
static int    pal_qpc_init = 0;

static void pal_time_init(void) {
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    pal_qpc_freq_ms = (double)freq.QuadPart / 1000.0;
    pal_qpc_freq_us = (double)freq.QuadPart / 1000000.0;
    pal_qpc_init = 1;
}

uint64_t pal_time_ms(void) { if (!pal_qpc_init) pal_time_init(); LARGE_INTEGER c; QueryPerformanceCounter(&c); return (uint64_t)((double)c.QuadPart / pal_qpc_freq_ms); }
uint64_t pal_time_us(void) { if (!pal_qpc_init) pal_time_init(); LARGE_INTEGER c; QueryPerformanceCounter(&c); return (uint64_t)((double)c.QuadPart / pal_qpc_freq_us); }
void pal_sleep_ms(uint32_t ms) { Sleep((DWORD)ms); }

#endif /* PAL_WINDOWS */
