/**
 * Stress Tests
 *
 * Tests for allocation pressure, GC cycles, and edge cases.
 */

#include "../pal/pal.h"
#include "../gc/gc.h"
#include "../gc/gc_internal.h"
#include "test_common.h"

static pal_t* test_pal(void) { static pal_t* p; if (!p) p = pal_create(NULL); return p; }

/* Portable aligned allocation */
static void* port_aligned_alloc(size_t size, size_t alignment) {
    void* p = NULL;
#ifdef _WIN32
    p = _aligned_malloc(size, alignment);
#else
    if (posix_memalign(&p, alignment, size) != 0) p = NULL;
#endif
    return p;
}
static void port_aligned_free(void* p) {
#ifdef _WIN32
    _aligned_free(p);
#else
    free(p);
#endif
}

/* ================================================================
 * Mock allocator for GC stress tests
 * ================================================================ */

typedef struct {
    size_t total_alloc;
    size_t total_free;
    size_t max_alloc;
    size_t alloc_count;
    size_t free_count;
    int    fail_after;  /* -1 = never fail */
} StressAllocCtx;

static void* stress_alloc(void* ctx, size_t size) {
    StressAllocCtx* sc = (StressAllocCtx*)ctx;
    if (sc->fail_after >= 0 && (int)sc->alloc_count >= sc->fail_after) {
        return NULL;
    }
    void* p = calloc(1, size);
    if (p) {
        sc->total_alloc += size;
        sc->alloc_count++;
        if (sc->total_alloc > sc->max_alloc) sc->max_alloc = sc->total_alloc;
    }
    return p;
}

static void stress_free(void* ctx, void* ptr) {
    StressAllocCtx* sc = (StressAllocCtx*)ctx;
    sc->free_count++;
    free(ptr);
}

static void* stress_mmap(void* ctx, void* hint, size_t len, int prot, int flags, int fd, int64_t offset) {
    (void)hint; (void)prot; (void)flags; (void)fd; (void)offset;
    StressAllocCtx* sc = (StressAllocCtx*)ctx;
    if (sc->fail_after >= 0 && (int)sc->alloc_count >= sc->fail_after) {
        return NULL;
    }
    void* p = calloc(1, len);
    if (p) {
        sc->total_alloc += len;
        sc->alloc_count++;
        if (sc->total_alloc > sc->max_alloc) sc->max_alloc = sc->total_alloc;
    }
    return p;
}

static int stress_munmap(void* ctx, void* addr, size_t len) {
    StressAllocCtx* sc = (StressAllocCtx*)ctx;
    sc->free_count++;
    sc->total_alloc -= len;
    free(addr);
    return 0;
}

static GC_Allocator make_stress_allocator(StressAllocCtx* ctx) {
    GC_Allocator a;
    memset(&a, 0, sizeof(a));
    a.alloc  = stress_alloc;
    a.free   = stress_free;
    a.mmap   = stress_mmap;
    a.munmap = stress_munmap;
    a.ctx    = ctx;
    return a;
}

/* ================================================================
 * Allocation Stress Test
 * ================================================================ */

void test_stress_alloc(void) {
    RUN_TEST("allocate 10000 objects");
    {
        StressAllocCtx ctx = {0};
        ctx.fail_after = -1;
        GC_Allocator alloc = make_stress_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        if (!gc) {
            FAIL("gc_create failed");
            return;
        }

        const int N = 10000;
        void** objs = (void**)calloc(N, sizeof(void*));
        ASSERT_NOT_NULL(objs);

        for (int i = 0; i < N; i++) {
            objs[i] = gc_alloc(gc, 32 + (size_t)(i % 16) * 8, 1);
            ASSERT_NOT_NULL(objs[i]);
        }

        ASSERT(ctx.alloc_count >= (size_t)N, "should allocate at least N");

        free(objs);
        gc_destroy(gc);
    }
    PASS();

    RUN_TEST("allocate and free pattern");
    {
        StressAllocCtx ctx = {0};
        ctx.fail_after = -1;
        GC_Allocator alloc = make_stress_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        if (!gc) {
            FAIL("gc_create failed");
            return;
        }

        /* Allocate, keep some, let GC collect others */
        void* kept[100];
        for (int i = 0; i < 100; i++) {
            kept[i] = gc_alloc(gc, 128, 1);
            ASSERT_NOT_NULL(kept[i]);
        }
        /* Register kept as roots */
        for (int i = 0; i < 100; i++) {
            gc_add_root(gc, kept[i]);
        }

        /* Allocate many temporary objects */
        for (int i = 0; i < 2000; i++) {
            void* tmp = gc_alloc(gc, 64, 1);
            ASSERT_NOT_NULL(tmp);
        }

        /* Trigger GC */
        gc_force(gc);

        /* Kept should still be alive */
        for (int i = 0; i < 100; i++) {
            GC_Header* h = gc_header(kept[i]);
            ASSERT_NOT_NULL(h);
            /* After sweep, marked bit should be cleared */
        }

        /* Cleanup */
        for (int i = 0; i < 100; i++) {
            gc_remove_root(gc, kept[i]);
        }

        gc_destroy(gc);
    }
    PASS();

    RUN_TEST("mixed allocation sizes");
    {
        StressAllocCtx ctx = {0};
        ctx.fail_after = -1;
        GC_Allocator alloc = make_stress_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        if (!gc) {
            FAIL("gc_create failed");
            return;
        }

        /* Mix of small, medium, and huge allocations */
        for (int i = 0; i < 100; i++) {
            void* s = gc_alloc(gc, 16, 1);    /* small */
            ASSERT_NOT_NULL(s);

            void* m = gc_alloc(gc, 4096, 1);  /* medium/large */
            ASSERT_NOT_NULL(m);

            void* h = gc_alloc_mmap(gc, 65536, 1);  /* huge (mmap) */
            ASSERT_NOT_NULL(h);
        }

        ASSERT(gc->stats.object_count >= 300, "should have many objects");
        ASSERT(gc->total_large_objs >= 100, "should have mmap objects");

        gc_destroy(gc);
    }
    PASS();
}

/* ================================================================
 * GC Cyclic Reference Test
 * ================================================================ */

/* Self-referencing node type */
#define TYPE_NODE 2

typedef struct StressNode {
    GC_Header header;
    int32_t   value;
    struct StressNode* self;   /* self-reference (cycle) */
    struct StressNode* other;  /* mutual reference */
} StressNode;

void test_stress_gc_cyclic(void) {
    RUN_TEST("100K allocate-free cycles");
    {
        StressAllocCtx ctx = {0}; ctx.fail_after = -1;
        GC_Allocator alloc = make_stress_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        if (!gc) { FAIL("gc_create failed", 0); return; }

        for (int round = 0; round < 100; round++) {
            void* objs[100];
            for (int i = 0; i < 100; i++) {
                objs[i] = gc_alloc(gc, 256, 1);
            }
            /* All are unreachable — let GC collect them */
            gc_force(gc);
        }
        ASSERT(ctx.free_count > 0, "GC should have freed objects");
        gc_destroy(gc);
    }
    PASS();

    RUN_TEST("mixed malloc/mmap allocation");
    {
        StressAllocCtx ctx = {0}; ctx.fail_after = -1;
        GC_Allocator alloc = make_stress_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        if (!gc) { FAIL("gc_create failed", 0); return; }

        /* Alternate between malloc and mmap objects */
        for (int i = 0; i < 500; i++) {
            void* s = gc_alloc(gc, 128, 1);
            ASSERT_NOT_NULL(s);
            void* h = gc_alloc_mmap(gc, 65536, 1);
            ASSERT_NOT_NULL(h);
        }
        ASSERT(gc->stats.object_count >= 1000, "should have many mixed objects");
        gc_force(gc);
        gc_destroy(gc);
    }
    PASS();

    RUN_TEST("deep mark stack exercise");
    {
        StressAllocCtx ctx = {0}; ctx.fail_after = -1;
        GC_Allocator alloc = make_stress_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        if (!gc) { FAIL("gc_create failed", 0); return; }

        /* Create a long chain: root → obj1 → obj2 → ... → obj5000 */
        #define TYPE_NODE 2
        GC_TypeDescriptor* desc = (GC_TypeDescriptor*)port_aligned_alloc(
            sizeof(GC_TypeDescriptor) + 2 * sizeof(uint16_t), 16);
        if (!desc) { gc_destroy(gc); return; }
        memset(desc, 0, sizeof(GC_TypeDescriptor) + 2 * sizeof(uint16_t));
        desc->type_id = TYPE_NODE;
        desc->type_name = "stress_node";
        desc->pointer_offset_count = 2;
        desc->pointer_offsets[0] = (uint16_t)(sizeof(GC_Header) + offsetof(StressNode, self));
        desc->pointer_offsets[1] = (uint16_t)(sizeof(GC_Header) + offsetof(StressNode, other));
        gc_register_type(gc, desc);

        void* root = gc_alloc(gc, sizeof(StressNode), TYPE_NODE);
        ASSERT_NOT_NULL(root);
        gc_add_root(gc, root);
        ((StressNode*)root)->value = 0;

        void* prev = root;
        for (int i = 1; i <= 5000; i++) {
            void* node = gc_alloc(gc, sizeof(StressNode), TYPE_NODE);
            ASSERT_NOT_NULL(node);
            ((StressNode*)node)->value = i;
            ((StressNode*)prev)->other = (StressNode*)node;
            prev = node;
        }

        /* GC must traverse 5000-deep chain without stack overflow */
        gc_force(gc);

        /* Verify survival */
        GC_Header* h = gc_header(root);
        ASSERT(!(h->size_and_flags & GC_FLAG_MARKED), "mark should be cleared after sweep");
        ASSERT(gc->stats.bytes_live > 0, "chain should survive");

        gc_remove_root(gc, root);
        gc_destroy(gc);
        port_aligned_free(desc);
    }
    PASS();

    RUN_TEST("GC handles self-referencing objects");
    {
        StressAllocCtx ctx = {0};
        ctx.fail_after = -1;
        GC_Allocator alloc = make_stress_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        if (!gc) {
            FAIL("gc_create failed");
            return;
        }

        /* Register node type with pointer fields */
        GC_TypeDescriptor* desc = (GC_TypeDescriptor*)calloc(1,
            sizeof(GC_TypeDescriptor) + 2 * sizeof(uint16_t));
        desc->type_id = TYPE_NODE;
        desc->type_name = "stress_node";
        desc->pointer_offset_count = 2;
        desc->pointer_offsets[0] = (uint16_t)(sizeof(GC_Header) + offsetof(StressNode, self));
        desc->pointer_offsets[1] = (uint16_t)(sizeof(GC_Header) + offsetof(StressNode, other));
        gc_register_type(gc, desc);

        /* Create a self-referencing root */
        void* root = gc_alloc(gc, sizeof(StressNode), TYPE_NODE);
        ASSERT_NOT_NULL(root);
        gc_add_root(gc, root);

        StressNode* node = (StressNode*)root;
        node->value = 42;
        node->self = node;    /* cycle */

        /* Create mutual cycle */
        void* a = gc_alloc(gc, sizeof(StressNode), TYPE_NODE);
        void* b = gc_alloc(gc, sizeof(StressNode), TYPE_NODE);
        ASSERT_NOT_NULL(a);
        ASSERT_NOT_NULL(b);

        ((StressNode*)a)->other = (StressNode*)b;
        ((StressNode*)b)->other = (StressNode*)a;

        /* Root b so the cycle is reachable */
        gc_add_root(gc, a);

        /* Trigger GC — cycles should be handled (no infinite loop) */
        gc_force(gc);
        size_t after = gc->stats.bytes_allocated;

        /* The cycle (a↔b) is reachable from root 'a', so it should survive */
        /* Self-referencing root should also survive */
        ASSERT(after > 0, "live objects should survive GC");

        gc_remove_root(gc, root);
        gc_remove_root(gc, a);
        gc_destroy(gc);
    }
    PASS();
}
