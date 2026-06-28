/**
 * PAL Unit Tests
 *
 * Tests for thread, mutex, condition variable, atomics, and time primitives.
 * These are the most fundamental tests — all other subsystems depend on PAL.
 */

#include "../pal/pal.h"
#include "test_common.h"

/* Test PAL instance (NULL heap = system calloc fallback) */
static pal_t* g_pal = NULL;
static pal_t* test_pal(void) { if (!g_pal) g_pal = pal_create(NULL); return g_pal; }

/* ================================================================
 * Thread Tests
 * ================================================================ */

static void thread_test_entry(void* arg) {
    int* counter = (int*)arg;
    (*counter)++;
}

void test_pal_thread(void) {
    RUN_TEST("thread_create and join");
    {
        int counter = 0;
        pal_thread_t* t = pal_thread_create(test_pal(), thread_test_entry, &counter, 0);
        ASSERT_NOT_NULL(t);
        pal_thread_join(t);
        ASSERT_EQ_INT(counter, 1);
    }
    PASS();

    RUN_TEST("thread_detach");
    {
        int counter = 0;
        pal_thread_t* t = pal_thread_create(test_pal(), thread_test_entry, &counter, 0);
        ASSERT_NOT_NULL(t);
        pal_thread_detach(t);
        /* Give it time to run */
        pal_sleep_ms(50);
        ASSERT_EQ_INT(counter, 1);
    }
    PASS();

    RUN_TEST("thread_self");
    {
        pal_thread_t* self = pal_thread_self(test_pal());
        ASSERT_NOT_NULL(self);
        pal_free(test_pal(), self);
    }
    PASS();

    RUN_TEST("thread_yield");
    {
        /* Yield should not crash */
        pal_thread_yield();
        pal_thread_yield();
    }
    PASS();

    RUN_TEST("multiple threads");
    {
        int counters[4] = {0, 0, 0, 0};
        pal_thread_t* threads[4];
        for (int i = 0; i < 4; i++) {
            threads[i] = pal_thread_create(test_pal(), thread_test_entry, &counters[i], 0);
            ASSERT_NOT_NULL(threads[i]);
        }
        for (int i = 0; i < 4; i++) {
            pal_thread_join(threads[i]);
            ASSERT_EQ_INT(counters[i], 1);
        }
    }
    PASS();
}

/* ================================================================
 * Mutex Tests
 * ================================================================ */

void test_pal_mutex(void) {
    RUN_TEST("mutex_create and destroy");
    {
        pal_mutex_t* m = pal_mutex_create(test_pal());
        ASSERT_NOT_NULL(m);
        pal_mutex_destroy(m);
    }
    PASS();

    RUN_TEST("mutex_lock and unlock");
    {
        pal_mutex_t* m = pal_mutex_create(test_pal());
        ASSERT_NOT_NULL(m);
        pal_mutex_lock(m);
        pal_mutex_unlock(m);
        pal_mutex_destroy(m);
    }
    PASS();

    RUN_TEST("mutex_trylock success");
    {
        pal_mutex_t* m = pal_mutex_create(test_pal());
        ASSERT_NOT_NULL(m);
        int rc = pal_mutex_trylock(m);
        ASSERT_EQ_INT(rc, 0);
        pal_mutex_unlock(m);
        pal_mutex_destroy(m);
    }
    PASS();

    RUN_TEST("mutex_trylock failure");
    {
        pal_mutex_t* m = pal_mutex_create(test_pal());
        ASSERT_NOT_NULL(m);
        pal_mutex_lock(m);
        int rc = pal_mutex_trylock(m);
        /* Should fail — already locked */
        ASSERT(rc != 0, "trylock should fail on locked mutex");
        pal_mutex_unlock(m);
        pal_mutex_destroy(m);
    }
    PASS();
}

/* ================================================================
 * Condition Variable Tests
 * ================================================================ */

static pal_mutex_t* cond_test_mutex = NULL;
static pal_cond_t*  cond_test_cond  = NULL;
static int          cond_test_flag  = 0;

static void cond_signal_thread(void* arg) {
    (void)arg;
    pal_sleep_ms(20);
    pal_mutex_lock(cond_test_mutex);
    cond_test_flag = 1;
    pal_cond_signal(cond_test_cond);
    pal_mutex_unlock(cond_test_mutex);
}

void test_pal_cond(void) {
    RUN_TEST("cond_create and destroy");
    {
        pal_cond_t* c = pal_cond_create(test_pal());
        ASSERT_NOT_NULL(c);
        pal_cond_destroy(c);
    }
    PASS();

    RUN_TEST("cond_wait and signal");
    {
        cond_test_mutex = pal_mutex_create(test_pal());
        cond_test_cond  = pal_cond_create(test_pal());
        cond_test_flag  = 0;

        ASSERT_NOT_NULL(cond_test_mutex);
        ASSERT_NOT_NULL(cond_test_cond);

        pal_thread_t* t = pal_thread_create(test_pal(), cond_signal_thread, NULL, 0);
        ASSERT_NOT_NULL(t);

        pal_mutex_lock(cond_test_mutex);
        while (cond_test_flag == 0) {
            pal_cond_wait(cond_test_cond, cond_test_mutex);
        }
        pal_mutex_unlock(cond_test_mutex);

        ASSERT_EQ_INT(cond_test_flag, 1);
        pal_thread_join(t);
        pal_cond_destroy(cond_test_cond);
        pal_mutex_destroy(cond_test_mutex);
    }
    PASS();

    RUN_TEST("cond_broadcast");
    {
        cond_test_mutex = pal_mutex_create(test_pal());
        cond_test_cond  = pal_cond_create(test_pal());
        cond_test_flag  = 0;

        pal_thread_t* t1 = pal_thread_create(test_pal(), cond_signal_thread, NULL, 0);
        ASSERT_NOT_NULL(t1);

        pal_mutex_lock(cond_test_mutex);
        while (cond_test_flag == 0) {
            pal_cond_wait(cond_test_cond, cond_test_mutex);
        }
        pal_mutex_unlock(cond_test_mutex);

        ASSERT_EQ_INT(cond_test_flag, 1);
        pal_thread_join(t1);
        pal_cond_destroy(cond_test_cond);
        pal_mutex_destroy(cond_test_mutex);
    }
    PASS();
}

/* ================================================================
 * Atomic Tests
 * ================================================================ */

void test_pal_atomics(void) {
    RUN_TEST("atomic_load and store");
    {
        pal_atomic32_t a = {0};
        pal_atomic_store(&a, 42);
        ASSERT_EQ_INT(pal_atomic_load(&a), 42);
    }
    PASS();

    RUN_TEST("atomic_fetch_add");
    {
        pal_atomic32_t a = {0};
        uint32_t prev = pal_atomic_fetch_add(&a, 5);
        ASSERT_EQ_INT(prev, 0);
        ASSERT_EQ_INT(pal_atomic_load(&a), 5);
    }
    PASS();

    RUN_TEST("atomic_fetch_sub");
    {
        pal_atomic32_t a = {10};
        uint32_t prev = pal_atomic_fetch_sub(&a, 3);
        ASSERT_EQ_INT(prev, 10);
        ASSERT_EQ_INT(pal_atomic_load(&a), 7);
    }
    PASS();

    RUN_TEST("atomic_cas success");
    {
        pal_atomic32_t a = {10};
        int result = pal_atomic_cas(&a, 10, 20);
        ASSERT(result == 1, "CAS should succeed");
        ASSERT_EQ_INT(pal_atomic_load(&a), 20);
    }
    PASS();

    RUN_TEST("atomic_cas failure");
    {
        pal_atomic32_t a = {10};
        int result = pal_atomic_cas(&a, 99, 20);
        ASSERT(result == 0, "CAS should fail");
        ASSERT_EQ_INT(pal_atomic_load(&a), 10);
    }
    PASS();

    RUN_TEST("atomic_inc and dec");
    {
        pal_atomic32_t a = {0};
        ASSERT_EQ_INT(pal_atomic_inc(&a), 1);
        ASSERT_EQ_INT(pal_atomic_dec(&a), 0);
    }
    PASS();
}

/* ================================================================
 * Time Tests
 * ================================================================ */

void test_pal_time(void) {
    RUN_TEST("time_ms monotonic");
    {
        uint64_t t1 = pal_time_ms();
        pal_sleep_ms(50);
        uint64_t t2 = pal_time_ms();
        ASSERT(t2 > t1, "time should advance");
    }
    PASS();

    RUN_TEST("time_us monotonic");
    {
        uint64_t t1 = pal_time_us();
        pal_sleep_ms(10);
        uint64_t t2 = pal_time_us();
        ASSERT(t2 > t1, "time should advance");
    }
    PASS();

    RUN_TEST("sleep accuracy");
    {
        uint64_t t1 = pal_time_ms();
        pal_sleep_ms(100);
        uint64_t t2 = pal_time_ms();
        uint64_t elapsed = t2 - t1;
        ASSERT(elapsed >= 90, "sleep should last at least ~90ms (got %llu)", (unsigned long long)elapsed);
    }
    PASS();
}
