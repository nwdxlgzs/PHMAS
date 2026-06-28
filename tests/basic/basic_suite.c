/* ============================================================
 * PHMAS — 基础功能测试套件 (跨平台)
 *
 * 覆盖: 生命周期 / malloc/free / realloc / large / mmap /
 *       mremap / 双向分配 / API护城河 / stats / usable_size
 * ============================================================ */
#include "../common/test_common.h"

/* ============================================================
 * 测试 1: 创建与销毁
 * ============================================================ */
static void test_create_destroy(void) {
    TEST("create_destroy");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 4), "create 4MB pool");
    CHECK(tp.heap != NULL, "heap is NULL");
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 测试 2: 基本 malloc/free
 * ============================================================ */
static void test_basic_malloc_free(void) {
    TEST("basic_malloc_free");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 4), "create pool");

    void* p1 = phmas_malloc(tp.heap, 16);
    CHECK(p1 != NULL, "malloc 16");
    CHECK(((uintptr_t)p1 & 15) == 0, "alignment");

    void* p2 = phmas_malloc(tp.heap, 128);
    CHECK(p2 != NULL, "malloc 128");

    void* p3 = phmas_malloc(tp.heap, 1024);
    CHECK(p3 != NULL, "malloc 1024");

    void* pn = phmas_malloc(tp.heap, 0);
    CHECK(pn == NULL, "malloc 0 → NULL");

    phmas_free(tp.heap, p1);
    phmas_free(tp.heap, p2);
    phmas_free(tp.heap, p3);

    /* 释放后应可重新分配 */
    p1 = phmas_malloc(tp.heap, 16);
    CHECK(p1 != NULL, "re-malloc after free");
    memset(p1, 0xCC, 16);
    phmas_free(tp.heap, p1);

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 测试 3: realloc
 * ============================================================ */
static void test_realloc(void) {
    TEST("realloc");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 4), "create pool");

    void* p1 = phmas_malloc(tp.heap, 32);
    CHECK(p1 != NULL, "malloc 32");
    memset(p1, 0xAB, 32);

    /* 扩大: 用期望值比较（避免 freed p1 数据被 decommit 清零） */
    void* p2 = phmas_realloc(tp.heap, p1, 64);
    CHECK(p2 != NULL, "realloc 32→64");
    {
        unsigned char expected[32];
        memset(expected, 0xAB, 32);
        CHECK(memcmp(p2, expected, 32) == 0, "realloc data lost");
    }
    memset(p2, 0xCD, 64);

    /* 缩小 */
    void* p3 = phmas_realloc(tp.heap, p2, 16);
    CHECK(p3 != NULL, "realloc 64→16");
    {
        unsigned char expected[16];
        memset(expected, 0xCD, 16);
        CHECK(memcmp(p3, expected, 16) == 0, "realloc shrink data lost");
    }

    /* realloc(ptr, 0) == free(ptr) */
    void* p4 = phmas_realloc(tp.heap, p3, 0);
    CHECK(p4 == NULL, "realloc→0 returns NULL");

    /* realloc(NULL, sz) == malloc(sz) */
    void* p5 = phmas_realloc(tp.heap, NULL, 128);
    CHECK(p5 != NULL, "realloc NULL → 128");
    phmas_free(tp.heap, p5);

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 测试 4: 大对象分配 (≥ LARGE_THRESHOLD=2048)
 * ============================================================ */
static void test_large_alloc(void) {
    TEST("large_alloc");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 8), "create 8MB pool");

    void* p1 = phmas_malloc(tp.heap, 3000);
    CHECK(p1 != NULL, "malloc 3000");
    memset(p1, 0xEF, 3000);

    void* p2 = phmas_malloc(tp.heap, 6000);
    CHECK(p2 != NULL, "malloc 6000");

    /* 确保不重叠 */
    CHECK((uintptr_t)p2 >= (uintptr_t)p1 + 3000 ||
          (uintptr_t)p1 >= (uintptr_t)p2 + 6000,
          "large allocations overlap");

    phmas_free(tp.heap, p1);
    phmas_free(tp.heap, p2);

    /* 重新分配应复用空闲块 */
    p1 = phmas_malloc(tp.heap, 3000);
    CHECK(p1 != NULL, "re-malloc 3000");
    phmas_free(tp.heap, p1);

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 测试 5: mmap / munmap
 * ============================================================ */
static void test_mmap_munmap(void) {
    TEST("mmap_munmap");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 16), "create 16MB pool");

    void* m1 = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(m1 != NULL, "mmap 4KB");
    CHECK(((uintptr_t)m1 & 4095) == 0, "mmap not page aligned");
    memset(m1, 0xBB, 4096);

    void* m2 = phmas_mmap(tp.heap, NULL, 8192, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(m2 != NULL, "mmap 8KB");

    /* mmap 区应在高地址 (高于 malloc 区) */
    void* small = phmas_malloc(tp.heap, 64);
    CHECK(small != NULL, "malloc 64 for comparison");
    CHECK((uintptr_t)m1 > (uintptr_t)small, "mmap should be above malloc");

    int rc = phmas_munmap(tp.heap, m1, 4096);
    CHECK(rc == 0, "munmap 4KB");
    rc = phmas_munmap(tp.heap, m2, 8192);
    CHECK(rc == 0, "munmap 8KB");

    /* 释放后应可重新分配 */
    m1 = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(m1 != NULL, "re-mmap 4KB");
    phmas_munmap(tp.heap, m1, 4096);

    phmas_free(tp.heap, small);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 测试 6: mremap
 * ============================================================ */
static void test_mremap(void) {
    TEST("mremap");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 8), "create 8MB pool");

    void* m1 = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(m1 != NULL, "mmap 4KB");
    memset(m1, 0xAA, 4096);

    /* 扩大 */
    void* m2 = phmas_mremap(tp.heap, m1, 4096, 8192, 0);
    if (m2 == NULL) {
        m2 = phmas_mremap(tp.heap, m1, 4096, 8192, PHMAS_MREMAP_MAYMOVE);
    }
    CHECK(m2 != NULL, "mremap expand");
    CHECK(((unsigned char*)m2)[0] == 0xAA, "mremap data lost");

    /* 缩小 */
    void* m3 = phmas_mremap(tp.heap, m2, 8192, 4096, 0);
    CHECK(m3 != NULL, "mremap shrink");

    phmas_munmap(tp.heap, m3, 4096);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 测试 7: 双向分配 (malloc ↑ + mmap ↓ 混合)
 * ============================================================ */
static void test_dual_direction(void) {
    TEST("dual_direction");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 4), "create 4MB pool");

    void* lo[100] = {NULL};
    void* hi[50]  = {NULL};

    for (int i = 0; i < 100; i++) {
        lo[i] = phmas_malloc(tp.heap, 64);
        CHECK(lo[i] != NULL, "malloc in loop");
    }
    for (int i = 0; i < 50; i++) {
        hi[i] = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
        CHECK(hi[i] != NULL, "mmap in loop");
    }
    /* 验证 mmap 在高地址 */
    for (int i = 0; i < 50; i++) {
        CHECK((uintptr_t)hi[i] > (uintptr_t)lo[99] + 64,
              "mmap should be above all malloc");
    }

    /* 释放一半 */
    for (int i = 0; i < 50;  i++) phmas_free(tp.heap, lo[i]);
    for (int i = 0; i < 25; i++) phmas_munmap(tp.heap, hi[i], 4096);

    /* 重新分配 */
    for (int i = 0; i < 50; i++) {
        lo[i] = phmas_malloc(tp.heap, 64);
        CHECK(lo[i] != NULL, "re-malloc");
    }
    for (int i = 0; i < 25; i++) {
        hi[i] = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
        CHECK(hi[i] != NULL, "re-mmap");
    }

    /* 清理 */
    for (int i = 0; i < 100; i++) if (lo[i]) phmas_free(tp.heap, lo[i]);
    for (int i = 0; i < 50;  i++) if (hi[i]) phmas_munmap(tp.heap, hi[i], 4096);

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 测试 8: API 护城河
 * ============================================================ */
static void test_api_boundary(void) {
    TEST("api_boundary");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 2), "create 2MB pool");

    void* mm = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(mm != NULL, "mmap 4KB");

    /* realloc 严禁接受 mmap 指针 */
    void* r = phmas_realloc(tp.heap, mm, 8192);
    CHECK(r == NULL, "realloc should reject mmap ptr");

    /* free 传入 mmap 指针行为未定义 (API 契约)，不应依赖此行为。
       直接通过 munmap 正确释放。 */
    phmas_munmap(tp.heap, mm, 4096);

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 测试 9: 统计信息
 * ============================================================ */
static void test_stats(void) {
    TEST("stats");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 4), "create 4MB pool");

    void* p = phmas_malloc(tp.heap, 4096);
    CHECK(p != NULL, "malloc 4K");

    phmas_stats_t stats;
    phmas_stats(tp.heap, &stats);
    CHECK(stats.malloc_used > 0, "malloc_used > 0");
    CHECK(stats.free_gap > 0, "free_gap > 0");

    phmas_free(tp.heap, p);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 测试 10: usable_size
 * ============================================================ */
static void test_usable_size(void) {
    TEST("usable_size");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 2), "create 2MB pool");

    void* p1 = phmas_malloc(tp.heap, 30);
    CHECK(p1 != NULL, "malloc 30");
    size_t us = phmas_usable_size(tp.heap, p1);
    CHECK(us >= 30, "usable_size >= 30");

    phmas_free(tp.heap, p1);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 主入口
 * ============================================================ */
TESTS_MAIN(
    test_create_destroy();
    test_basic_malloc_free();
    test_realloc();
    test_large_alloc();
    test_mmap_munmap();
    test_mremap();
    test_dual_direction();
    test_api_boundary();
    test_stats();
    test_usable_size();
)
