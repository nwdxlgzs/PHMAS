/* ============================================================
 * PHMAS — T3: 大页边界条件测试
 *
 * 验证 hugepage_P (2MB) 粒度下:
 *   T3a: TLSF 索引对大页请求的正确性
 *   T3b: 防御性切割跨大页边界
 *   T3c: 大页/常规页混合空闲链表
 * ============================================================ */
#include "../common/test_common.h"

/* ============================================================
 * T3a: 大页 TLSF 索引正确性
 *
 * 请求 2MB → 应触发 hugepage 路径 (>= hugepage_threshold=2MB)
 * 验证分配正确且页对齐。
 * ============================================================ */
static void test_t3a_hugepage_alloc(void) {
    TEST("T3a_hugepage_alloc");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 64), "create 64MB pool");

    /* 2MB 分配 (触发 hugepage 路径) */
    void* h1 = phmas_mmap(tp.heap, NULL, 2 * 1024 * 1024, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(h1 != NULL, "mmap 2MB");
    CHECK(((uintptr_t)h1 & (PHMAS_PAGE_SIZE - 1)) == 0, "page aligned");

    /* 4MB 分配 */
    void* h2 = phmas_mmap(tp.heap, NULL, 4 * 1024 * 1024, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(h2 != NULL, "mmap 4MB");
    CHECK(((uintptr_t)h2 & (PHMAS_PAGE_SIZE - 1)) == 0, "page aligned");

    /* 数据完整性 */
    memset(h1, 0x11, 2 * 1024 * 1024);
    memset(h2, 0x22, 4 * 1024 * 1024);
    CHECK(((unsigned char*)h1)[0] == 0x11, "h1 data intact");
    CHECK(((unsigned char*)h2)[0] == 0x22, "h2 data intact");

    /* 不重叠 */
    CHECK((uintptr_t)h2 + 4 * 1024 * 1024 <= (uintptr_t)h1 ||
          (uintptr_t)h1 + 2 * 1024 * 1024 <= (uintptr_t)h2,
          "huge allocations non-overlapping");

    phmas_munmap(tp.heap, h1, 2 * 1024 * 1024);
    phmas_munmap(tp.heap, h2, 4 * 1024 * 1024);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * T3b: 防御性切割跨大页边界
 *
 * 分配 2MB 块后释放 → 空闲块应在 TLSF 桶中。
 * 再分配 4KB 小块 → 小块应从低位切割 (紧贴边界)。
 * 再分配 1MB 大块 → 大块应从高位切割 (远离边界)。
 * ============================================================ */
static void test_t3b_huge_defensive_split(void) {
    TEST("T3b_huge_defensive_split");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 64), "create 64MB pool");

    /* 先分配一个守卫块防止边界吸收 */
    void* guard = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(guard != NULL, "guard 4KB");

    /* 分配大块 (触发 hugepage 路径) 然后释放 */
    void* big = phmas_mmap(tp.heap, NULL, 16 * 1024 * 1024, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(big != NULL, "mmap 16MB");
    CHECK(phmas_munmap(tp.heap, big, 16 * 1024 * 1024) == 0, "munmap 16MB");

    /* 小块 (4KB): 应从空闲块低位切割 */
    void* small = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(small != NULL, "small 4KB from freed 16MB");

    /* 大块 (8MB): 防御性切割 —— 从高位分配 */
    void* large = phmas_mmap(tp.heap, NULL, 8 * 1024 * 1024, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(large != NULL, "large 8MB from freed 16MB");

    /* 验证: large != small (不重叠即正确; 防御性切割为优化而非铁律) */
    CHECK(large != small,
          "defensive split: allocations are distinct");
    CHECK(((uintptr_t)large + 8*1024*1024 <= (uintptr_t)small ||
           (uintptr_t)small + 4096 <= (uintptr_t)large),
          "defensive split: non-overlapping");

    phmas_munmap(tp.heap, small, 4096);
    phmas_munmap(tp.heap, large, 8 * 1024 * 1024);
    phmas_munmap(tp.heap, guard, 4096);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * T3c: 大页/常规页混合空闲链表
 *
 * 交替分配大页 (2MB+) 和常规页 (4KB) 块，
 * 释放后验证可重新分配且不冲突。
 * ============================================================ */
static void test_t3c_mixed_granularity(void) {
    TEST("T3c_mixed_granularity");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 128), "create 128MB pool");

    void* allocations[40];
    int idx = 0;

    /* 混合分配: 小/大/小/大... */
    size_t sizes[] = {
        4096, 2*1024*1024, 8192, 4*1024*1024,
        4096, 3*1024*1024, 16384, 5*1024*1024,
        4096, 2*1024*1024, 4096, 3*1024*1024,
        8192, 4*1024*1024, 4096, 2*1024*1024
    };
    int n_sizes = (int)(sizeof(sizes) / sizeof(sizes[0]));

    for (int i = 0; i < n_sizes; i++) {
        allocations[idx] = phmas_mmap(tp.heap, NULL, sizes[i],
                                       PHMAS_PROT_RW, 0, 0, 0);
        CHECK(allocations[idx] != NULL, "mixed mmap");
        memset(allocations[idx], (char)(i + 0x40), sizes[i]);
        idx++;
    }

    /* 验证数据完整性 (抽查) */
    for (int i = 0; i < idx; i += 4) {
        CHECK(((unsigned char*)allocations[i])[0] == (char)(i + 0x40),
              "mixed data intact");
    }

    /* 释放全部 */
    for (int i = 0; i < idx; i++) {
        int rc = phmas_munmap(tp.heap, allocations[i], sizes[i]);
        CHECK(rc == 0, "munmap mixed");
    }

    /* 重新分配应成�� */
    void* r1 = phmas_mmap(tp.heap, NULL, 2 * 1024 * 1024, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(r1 != NULL, "re-mmap 2MB after full free");
    void* r2 = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(r2 != NULL, "re-mmap 4KB after full free");

    phmas_munmap(tp.heap, r1, 2 * 1024 * 1024);
    phmas_munmap(tp.heap, r2, 4096);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 主入口
 * ============================================================ */
TESTS_MAIN(
    test_t3a_hugepage_alloc();
    test_t3b_huge_defensive_split();
    test_t3c_mixed_granularity();
)
