/**
 * GC Unit Tests
 *
 * Tests for GC lifecycle, allocation, mark-sweep, mmap, type descriptors,
 * and statistics. Uses a mock allocator backed by system malloc/free to
 * test GC logic independently of PHMAS.
 */

#include "../gc/gc.h"
#include "../gc/gc_internal.h"
#include "../pal/pal.h"
#include "test_common.h"

#ifdef _WIN32
#include <windows.h>
#endif

static pal_t* test_pal(void) { static pal_t* p; if (!p) p = pal_create(NULL); return p; }

/* ================================================================
 * Mock Allocator (system malloc/free backed)
 * ================================================================ */

typedef struct {
    size_t total_allocated;
    size_t allocation_count;
    size_t free_count;
} MockAllocCtx;

static void* mock_alloc(void* ctx, size_t size) {
    MockAllocCtx* mc = (MockAllocCtx*)ctx;
    /* Page-aligned allocation to match GC page-level bitmap tracking */
    void* p = NULL;
    size_t alloc_size = (size + GC_PAGE_SIZE - 1) & ~(GC_PAGE_SIZE - 1);
#ifdef _WIN32
    p = _aligned_malloc(alloc_size, GC_PAGE_SIZE);
#else
    if (posix_memalign(&p, GC_PAGE_SIZE, alloc_size) != 0) p = NULL;
#endif
    if (p) {
        mc->total_allocated += alloc_size;
        mc->allocation_count++;
    }
    return p;
}

static void* mock_alloc_aligned(void* ctx, size_t alignment, size_t size) {
    MockAllocCtx* mc = (MockAllocCtx*)ctx;
    void* p = NULL;
#ifdef _WIN32
    p = _aligned_malloc(size, alignment);
#else
    (void)alignment;
    if (posix_memalign(&p, alignment, size) != 0) p = NULL;
#endif
    if (p) {
        mc->total_allocated += size;
        mc->allocation_count++;
    }
    return p;
}

static void mock_free(void* ctx, void* ptr) {
    MockAllocCtx* mc = (MockAllocCtx*)ctx;
    mc->free_count++;
#ifdef _WIN32
    _aligned_free(ptr);
#else
    free(ptr);
#endif
}

static void* mock_mmap(void* ctx, void* hint, size_t len, int prot, int flags, int fd, int64_t offset) {
    (void)hint; (void)prot; (void)flags; (void)fd; (void)offset;
    MockAllocCtx* mc = (MockAllocCtx*)ctx;
    void* p = NULL;
    size_t alloc_size = (len + GC_PAGE_SIZE - 1) & ~(GC_PAGE_SIZE - 1);
#ifdef _WIN32
    p = _aligned_malloc(alloc_size, GC_PAGE_SIZE);
#else
    if (posix_memalign(&p, GC_PAGE_SIZE, alloc_size) != 0) p = NULL;
#endif
    if (p) {
        mc->total_allocated += alloc_size;
        mc->allocation_count++;
    }
    return p;
}

static int mock_munmap(void* ctx, void* addr, size_t len) {
    MockAllocCtx* mc = (MockAllocCtx*)ctx;
    mc->free_count++;
    (void)len;
#ifdef _WIN32
    _aligned_free(addr);
#else
    free(addr);
#endif
    return 0;
}

static void* mock_mremap(void* ctx, void* old_addr, size_t old_len, size_t new_len, int flags) {
    (void)ctx; (void)old_len; (void)flags;
    return realloc(old_addr, new_len);
}

static size_t mock_usable_size(void* ctx, void* ptr) {
    (void)ctx;
    (void)ptr;
    return 0; /* system malloc doesn't provide this easily */
}

static void mock_get_stats(void* ctx, void* out) {
    (void)ctx;
    memset(out, 0, 64);
}

static GC_Allocator make_mock_allocator(MockAllocCtx* ctx) {
    GC_Allocator a;
    memset(&a, 0, sizeof(a));
    a.alloc         = mock_alloc;
    a.alloc_aligned = mock_alloc_aligned;
    a.free          = mock_free;
    a.mmap          = mock_mmap;
    a.munmap        = mock_munmap;
    a.mremap        = mock_mremap;
    a.usable_size   = mock_usable_size;
    a.get_stats     = mock_get_stats;
    a.ctx           = ctx;
    return a;
}

/* ================================================================
 * Test type descriptors (simple types with pointer fields)
 * ================================================================ */

#define TEST_TYPE_SIMPLE  1  /* no pointers */
#define TEST_TYPE_NODE    2  /* one pointer: next */

typedef struct {
    GC_Header header;
    int32_t   value;
} TestSimple;

typedef struct TestNode {
    GC_Header      header;
    int32_t        value;
    struct TestNode* next;
} TestNode;

/* ================================================================
 * GC Lifecycle Tests
 * ================================================================ */

void test_gc_lifecycle(void) {
    RUN_TEST("gc_create");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 64 * 1024 * 1024);
        ASSERT_NOT_NULL(gc);
        ASSERT(gc->initialized, "gc should be initialized");
        ASSERT_NOT_NULL(gc->mark_stack);
        ASSERT_NOT_NULL(gc->grey_stack);
        ASSERT_NOT_NULL(gc->stw_mutex);
        ASSERT_NOT_NULL(gc->stw_cond);
        gc_destroy(gc);
    }
    PASS();

    RUN_TEST("gc_destroy");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 1024 * 1024);
        ASSERT_NOT_NULL(gc);
        gc_destroy(gc);
        /* No crash = pass */
    }
    PASS();

    RUN_TEST("gc_set_threshold");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 1024 * 1024);
        ASSERT_NOT_NULL(gc);

        gc_set_threshold(gc, 0.5);
        ASSERT(gc->gc_threshold == 0.5, "threshold should be 0.5");

        gc_set_threshold(gc, 0.0);  /* clamp to 0.1 */
        ASSERT(gc->gc_threshold >= 0.1, "threshold should be clamped");

        gc_set_threshold(gc, 1.0);  /* clamp to 0.95 */
        ASSERT(gc->gc_threshold <= 0.95, "threshold should be clamped");
        gc_destroy(gc);
    }
    PASS();
}

/* ================================================================
 * GC Allocation Tests
 * ================================================================ */

void test_gc_alloc_free(void) {
    RUN_TEST("gc_alloc small object");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        ASSERT_NOT_NULL(gc);

        void* obj = gc_alloc(gc, 64, TEST_TYPE_SIMPLE);
        ASSERT_NOT_NULL(obj);

        /* Check GC_Header */
        GC_Header* h = gc_header(obj);
        ASSERT_NOT_NULL(h);
        ASSERT(h->type_id == TEST_TYPE_SIMPLE, "type_id should be set");
        ASSERT((h->size_and_flags & GC_FLAG_IS_MMAP) == 0, "small object should not be mmap");

        ASSERT(ctx.allocation_count > 0, "should have allocated");
        gc_destroy(gc);
    }
    PASS();

    RUN_TEST("gc_alloc zero size");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 1024 * 1024);
        ASSERT_NOT_NULL(gc);

        void* obj = gc_alloc(gc, 0, TEST_TYPE_SIMPLE);
        ASSERT_NULL(obj);
        gc_destroy(gc);
    }
    PASS();

    RUN_TEST("gc_alloc multiple objects");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        ASSERT_NOT_NULL(gc);

        void* objs[100];
        for (int i = 0; i < 100; i++) {
            objs[i] = gc_alloc(gc, 32 + (size_t)(i * 8), TEST_TYPE_SIMPLE);
            ASSERT_NOT_NULL(objs[i]);
        }

        /* Verify headers */
        for (int i = 0; i < 100; i++) {
            GC_Header* h = gc_header(objs[i]);
            ASSERT_NOT_NULL(h);
            ASSERT(h->type_id == TEST_TYPE_SIMPLE, "type_id should be set");
        }

        ASSERT(ctx.allocation_count >= 100, "should have allocated at least 100");
        gc_destroy(gc);
    }
    PASS();
}

/* ================================================================
 * GC Mark-Sweep Tests
 * ================================================================ */

void test_gc_mark_sweep(void) {
    RUN_TEST("mark and sweep — live objects survive");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        ASSERT_NOT_NULL(gc);

        /* Register types */
        GC_TypeDescriptor* desc_simple = (GC_TypeDescriptor*)calloc(1,
            sizeof(GC_TypeDescriptor));
        desc_simple->type_id = TEST_TYPE_SIMPLE;
        desc_simple->type_name = "simple";
        desc_simple->pointer_offset_count = 0;
        gc_register_type(gc, desc_simple);

        GC_TypeDescriptor* desc_node = (GC_TypeDescriptor*)calloc(1,
            sizeof(GC_TypeDescriptor) + 1 * sizeof(uint16_t));
        desc_node->type_id = TEST_TYPE_NODE;
        desc_node->type_name = "node";
        desc_node->pointer_offset_count = 1;
        desc_node->pointer_offsets[0] = (uint16_t)(sizeof(GC_Header) + offsetof(TestNode, next));
        gc_register_type(gc, desc_node);

        /* Allocate objects */
        void* root = gc_alloc(gc, sizeof(TestNode), TEST_TYPE_NODE);
        ASSERT_NOT_NULL(root);
        gc_add_root(gc, root);

        void* child = gc_alloc(gc, sizeof(TestNode), TEST_TYPE_NODE);
        ASSERT_NOT_NULL(child);
        ((TestNode*)root)->next = (TestNode*)child;

        void* orphan = gc_alloc(gc, sizeof(TestSimple), TEST_TYPE_SIMPLE);
        ASSERT_NOT_NULL(orphan);
        ((TestSimple*)orphan)->value = 42;

        /* Trigger GC */
        size_t before = gc->stats.bytes_allocated;
        gc_force(gc);
        size_t after = gc->stats.bytes_allocated;

        /* Orphan should be collected, root + child survive */
        ASSERT(after < before, "GC should free some memory");
        ASSERT(gc->stats.bytes_live > 0, "live bytes should be > 0");
        ASSERT(gc->stats.gc_count > 0, "gc_count should increment");

        gc_remove_root(gc, root);
        gc_destroy(gc);
    }
    PASS();

    RUN_TEST("sweep collects unreachable objects");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        ASSERT_NOT_NULL(gc);

        GC_TypeDescriptor* desc = (GC_TypeDescriptor*)calloc(1,
            sizeof(GC_TypeDescriptor));
        desc->type_id = TEST_TYPE_SIMPLE;
        desc->type_name = "simple";
        desc->pointer_offset_count = 0;
        gc_register_type(gc, desc);

        /* Allocate without rooting — should be collected */
        size_t before_free = ctx.free_count;

        for (int i = 0; i < 50; i++) {
            void* obj = gc_alloc(gc, sizeof(TestSimple), TEST_TYPE_SIMPLE);
            ASSERT_NOT_NULL(obj);
            ((TestSimple*)obj)->value = i;
        }

        gc_force(gc);

        /* After sweep, free_count should increase */
        ASSERT(ctx.free_count > before_free, "sweep should call free");
        gc_destroy(gc);
    }
    PASS();
}

/* ================================================================
 * GC Mmap Tests
 * ================================================================ */

void test_gc_mmap(void) {
    RUN_TEST("gc_alloc_mmap");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 256 * 1024 * 1024);
        ASSERT_NOT_NULL(gc);

        void* obj = gc_alloc_mmap(gc, 128 * 1024, TEST_TYPE_SIMPLE);
        ASSERT_NOT_NULL(obj);

        GC_Header* h = gc_header(obj);
        ASSERT_NOT_NULL(h);
        ASSERT(h->type_id == TEST_TYPE_SIMPLE, "type_id should be set");
        ASSERT((h->size_and_flags & GC_FLAG_IS_MMAP) != 0, "mmap object should have IS_MMAP flag");
        ASSERT(h->mmap_length > 0, "mmap_length should be set");

        ASSERT(gc->total_large_objs == 1, "should have 1 large object");
        gc_destroy(gc);
    }
    PASS();
}

/* ================================================================
 * GC Type Descriptor Tests
 * ================================================================ */

void test_gc_type_descriptor(void) {
    RUN_TEST("type descriptor registration");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 1024 * 1024);
        ASSERT_NOT_NULL(gc);

        GC_TypeDescriptor* desc = (GC_TypeDescriptor*)calloc(1,
            sizeof(GC_TypeDescriptor) + 3 * sizeof(uint16_t));
        desc->type_id = 42;
        desc->type_name = "test";
        desc->pointer_offset_count = 3;
        desc->pointer_offsets[0] = 8;
        desc->pointer_offsets[1] = 16;
        desc->pointer_offsets[2] = 24;

        gc_register_type(gc, desc);
        ASSERT(gc->type_descriptors[42] == desc, "type should be registered");
        gc_destroy(gc);
    }
    PASS();
}

/* ================================================================
 * GC Statistics Tests
 * ================================================================ */

void test_gc_stats(void) {
    RUN_TEST("gc_get_stats");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 100 * 1024 * 1024);
        ASSERT_NOT_NULL(gc);

        /* Allocate several objects */
        for (int i = 0; i < 10; i++) {
            gc_alloc(gc, 128, TEST_TYPE_SIMPLE);
        }

        GC_Stats stats;
        gc_get_stats(gc, &stats);

        ASSERT(stats.heap_size > 0, "heap_size should be set");
        ASSERT(stats.bytes_allocated > 0, "bytes_allocated should be > 0");
        ASSERT(stats.object_count >= 10, "object_count should be >= 10");
        gc_destroy(gc);
    }
    PASS();

    RUN_TEST("gc_force returns freed bytes");
    {
        MockAllocCtx ctx = {0};
        GC_Allocator alloc = make_mock_allocator(&ctx);
        GC_Instance* gc = gc_create(test_pal(), &alloc, 1024 * 1024);
        ASSERT_NOT_NULL(gc);

        /* Allocate without rooting */
        for (int i = 0; i < 10; i++) {
            gc_alloc(gc, 256, TEST_TYPE_SIMPLE);
        }

        size_t freed = gc_force(gc);
        /* Some memory should be freed (unreachable objects) */
        ASSERT(freed > 0 || gc->stats.bytes_freed > 0, "GC should report freed bytes");
        gc_destroy(gc);
    }
    PASS();
}
