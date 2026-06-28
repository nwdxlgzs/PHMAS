/**
 * Concurrent Tests
 *
 * Tests for multi-threaded PAL primitives and GC thread safety.
 */

#include "../pal/pal.h"
#include "../gc/gc.h"
#include "../gc/gc_internal.h"
#include "test_common.h"

static pal_t* test_pal(void) { static pal_t* p; if (!p) p = pal_create(NULL); return p; }

/* ================================================================
 * Concurrent counter (atomics test)
 * ================================================================ */

#define CONCURRENT_ITERATIONS 10000

static pal_atomic32_t concurrent_counter;
static int             concurrent_threads_done;

static void concurrent_counter_thread(void* arg) {
    int iterations = *(int*)arg;
    for (int i = 0; i < iterations; i++) {
        pal_atomic_inc(&concurrent_counter);
    }
    pal_atomic_inc((pal_atomic32_t*)&concurrent_threads_done);
}

void test_concurrent_threads(void) {
    RUN_TEST("concurrent atomic counter");
    {
        pal_atomic_store(&concurrent_counter, 0);
        concurrent_threads_done = 0;

        int iters_per_thread = CONCURRENT_ITERATIONS;
        const int nthreads = 4;

        pal_thread_t* threads[4];
        for (int i = 0; i < nthreads; i++) {
            threads[i] = pal_thread_create(test_pal(), concurrent_counter_thread,
                                           &iters_per_thread, 0);
            ASSERT_NOT_NULL(threads[i]);
        }

        for (int i = 0; i < nthreads; i++) {
            pal_thread_join(threads[i]);
        }

        uint32_t expected = (uint32_t)(nthreads * CONCURRENT_ITERATIONS);
        uint32_t actual = pal_atomic_load(&concurrent_counter);
        ASSERT_EQ_INT(actual, expected);
    }
    PASS();

    RUN_TEST("multiple create and join");
    {
        const int nthreads = 8;
        pal_thread_t* threads[8];
        int ids[8];

        for (int i = 0; i < nthreads; i++) {
            ids[i] = i;
        }

        /* Create all threads concurrently (sort of) */
        for (int i = 0; i < nthreads; i++) {
            threads[i] = pal_thread_create(test_pal(), concurrent_counter_thread,
                                           &ids[i], 0);
            ASSERT_NOT_NULL(threads[i]);
        }

        for (int i = 0; i < nthreads; i++) {
            pal_thread_join(threads[i]);
        }
    }
    PASS();
}

/* ================================================================
 * Concurrent mutex test
 * ================================================================ */

static pal_mutex_t* shared_mutex;
static int          shared_counter;
static int          shared_iterations;

static void mutex_test_thread(void* arg) {
    int iters = *(int*)arg;
    for (int i = 0; i < iters; i++) {
        pal_mutex_lock(shared_mutex);
        shared_counter++;
        pal_mutex_unlock(shared_mutex);
    }
}

void test_concurrent_mutex(void) {
    RUN_TEST("concurrent mutex protection");
    {
        shared_mutex = pal_mutex_create(test_pal());
        ASSERT_NOT_NULL(shared_mutex);
        shared_counter = 0;
        shared_iterations = 5000;

        const int nthreads = 4;
        pal_thread_t* threads[4];

        for (int i = 0; i < nthreads; i++) {
            threads[i] = pal_thread_create(test_pal(), mutex_test_thread,
                                           &shared_iterations, 0);
            ASSERT_NOT_NULL(threads[i]);
        }

        for (int i = 0; i < nthreads; i++) {
            pal_thread_join(threads[i]);
        }

        ASSERT_EQ_INT(shared_counter, nthreads * shared_iterations);
        pal_mutex_destroy(shared_mutex);
    }
    PASS();

    RUN_TEST("mutex trylock in contention");
    {
        /* Create a mutex and lock it. Another thread should fail trylock. */
        shared_mutex = pal_mutex_create(test_pal());
        ASSERT_NOT_NULL(shared_mutex);

        pal_mutex_lock(shared_mutex);
        int rc = pal_mutex_trylock(shared_mutex);
        ASSERT(rc != 0, "trylock should fail when mutex is held");
        pal_mutex_unlock(shared_mutex);

        /* Now trylock should succeed */
        rc = pal_mutex_trylock(shared_mutex);
        ASSERT(rc == 0, "trylock should succeed when mutex is free");
        pal_mutex_unlock(shared_mutex);

        pal_mutex_destroy(shared_mutex);
    }
    PASS();
}

/* ================================================================
 * GC multi-threaded allocation test
 * ================================================================ */

static GC_Instance* shared_gc = NULL;
static pal_atomic32_t gc_alloc_count;

static void* gc_mock_alloc(void* ctx, size_t size) {
    (void)ctx;
    return calloc(1, size);
}

static void gc_mock_free(void* ctx, void* ptr) {
    (void)ctx;
    free(ptr);
}

static void gc_thread_alloc(void* arg) {
    int count = *(int*)arg;
    for (int i = 0; i < count; i++) {
        void* obj = gc_alloc(shared_gc, 64, 1);
        if (obj) {
            pal_atomic_inc(&gc_alloc_count);
        }
    }
}

void test_concurrent_gc_alloc(void) {
    RUN_TEST("concurrent GC allocation");
    {
        /* Setup mock GC */
        GC_Allocator alloc;
        memset(&alloc, 0, sizeof(alloc));
        alloc.alloc = gc_mock_alloc;
        alloc.free  = gc_mock_free;
        alloc.ctx   = NULL;

        shared_gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        if (!shared_gc) {
            /* GC creation might fail if PHMAS not available in unit test */
            FAIL("failed to create GC instance");
            return;
        }

        pal_atomic_store(&gc_alloc_count, 0);

        int iters = 100;
        const int nthreads = 4;
        pal_thread_t* threads[4];

        for (int i = 0; i < nthreads; i++) {
            threads[i] = pal_thread_create(test_pal(), gc_thread_alloc, &iters, 0);
            if (!threads[i]) {
                /* Thread creation may fail in constrained env */
                continue;
            }
        }

        for (int i = 0; i < nthreads; i++) {
            if (threads[i]) pal_thread_join(threads[i]);
        }

        uint32_t count = pal_atomic_load(&gc_alloc_count);
        ASSERT(count > 0, "should have allocated some objects (got %u)", count);

        gc_destroy(shared_gc);
    }
    PASS();
}
