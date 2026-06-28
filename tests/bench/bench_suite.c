/* ============================================================
 * PHMAS — T4: 性能基准测试
 *
 * 对比 PHMAS vs 系统 malloc 的:
 *   T4a: 小对象分配吞吐量 (64B, slab 快速路径)
 *   T4b: 大对象分配吞吐量 (4KB, large/mmap 路径)
 *   T4c: 混合负载吞吐量
 *
 * 输出 ops/sec，方便 CI 回归检测。
 * ============================================================ */
#include "../common/test_common.h"
#include <time.h>

#if defined(PHMAS_TEST_WINDOWS)
  #include <windows.h>
  static double get_time_ms(void) {
      LARGE_INTEGER freq, cnt;
      QueryPerformanceFrequency(&freq);
      QueryPerformanceCounter(&cnt);
      return (double)cnt.QuadPart * 1000.0 / (double)freq.QuadPart;
  }
#else
  #include <sys/time.h>
  static double get_time_ms(void) {
      struct timeval tv;
      gettimeofday(&tv, NULL);
      return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
  }
#endif

#define BENCH_ITERS  100000
#define BENCH_WARMUP 10000

/* ============================================================
 * T4a: 小对象分配 (64B slab 路径)
 * ============================================================ */
static void test_t4a_small_alloc(void) {
    TEST("T4a_small_alloc_bench");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 64), "create 64MB pool");

    /* PHMAS */
    void** ptrs = (void**)malloc(BENCH_ITERS * sizeof(void*));
    CHECK(ptrs != NULL, "malloc ptr array");

    /* 预热 (M7 修复: 正确清理所有实际分配，避免泄漏) */
    {
        void** warm = (void**)malloc(BENCH_WARMUP * sizeof(void*));
        if (warm) {
            for (int i = 0; i < BENCH_WARMUP; i++)
                warm[i] = phmas_malloc(tp.heap, 64);
            for (int i = 0; i < BENCH_WARMUP; i++)
                phmas_free(tp.heap, warm[i]);
            free(warm);
        }
    }

    double t0 = get_time_ms();
    for (int i = 0; i < BENCH_ITERS; i++) {
        ptrs[i] = phmas_malloc(tp.heap, 64);
        memset(ptrs[i], 0x01, 64);
    }
    for (int i = 0; i < BENCH_ITERS; i++) {
        phmas_free(tp.heap, ptrs[i]);
    }
    double t1 = get_time_ms();
    double phmas_ops = (BENCH_ITERS * 2.0) / ((t1 - t0) / 1000.0);

    /* 系统 malloc 对比 */
    t0 = get_time_ms();
    for (int i = 0; i < BENCH_ITERS; i++) {
        ptrs[i] = malloc(64);
        memset(ptrs[i], 0x01, 64);
    }
    for (int i = 0; i < BENCH_ITERS; i++) {
        free(ptrs[i]);
    }
    t1 = get_time_ms();
    double sys_ops = (BENCH_ITERS * 2.0) / ((t1 - t0) / 1000.0);

    printf("\n         PHMAS: %10.0f ops/s\n", phmas_ops);
    printf("         system: %10.0f ops/s\n", sys_ops);
    printf("         ratio:  %10.2fx\n", phmas_ops / sys_ops);

    CHECK(phmas_ops > 0, "PHMAS completed");
    CHECK(sys_ops > 0, "system completed");

    free(ptrs);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * T4b: 大对象分配 (4KB large 路径)
 * ============================================================ */
static void test_t4b_large_alloc(void) {
    TEST("T4b_large_alloc_bench");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 128), "create 128MB pool");

    void** ptrs = (void**)malloc(BENCH_ITERS / 10 * sizeof(void*));
    CHECK(ptrs != NULL, "malloc ptr array");

    int niters = BENCH_ITERS / 10;

    /* 预热 (M7: 修复泄漏 — 使用独立数组) */
    {
        void** warm = (void**)malloc(100 * sizeof(void*));
        if (warm) {
            for (int i = 0; i < 100; i++)
                warm[i] = phmas_malloc(tp.heap, 4096);
            for (int i = 0; i < 100; i++)
                phmas_free(tp.heap, warm[i]);
            free(warm);
        }
    }

    double t0 = get_time_ms();
    for (int i = 0; i < niters; i++) {
        ptrs[i] = phmas_malloc(tp.heap, 4096);
        memset(ptrs[i], 0x02, 4096);
    }
    for (int i = 0; i < niters; i++) {
        phmas_free(tp.heap, ptrs[i]);
    }
    double t1 = get_time_ms();
    double phmas_ops = (niters * 2.0) / ((t1 - t0) / 1000.0);

    /* 系统 malloc */
    t0 = get_time_ms();
    for (int i = 0; i < niters; i++) {
        ptrs[i] = malloc(4096);
        memset(ptrs[i], 0x02, 4096);
    }
    for (int i = 0; i < niters; i++) {
        free(ptrs[i]);
    }
    t1 = get_time_ms();
    double sys_ops = (niters * 2.0) / ((t1 - t0) / 1000.0);

    printf("\n         PHMAS: %10.0f ops/s\n", phmas_ops);
    printf("         system: %10.0f ops/s\n", sys_ops);
    printf("         ratio:  %10.2fx\n", phmas_ops / sys_ops);

    free(ptrs);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * T4c: 混合负载 (16/64/256/1024/4096 随机)
 * ============================================================ */
static const size_t t4c_sizes[] = {16, 64, 256, 1024, 4096};
#define T4C_NITERS  1000

static void test_t4c_mixed_load(void) {
    TEST("T4c_mixed_load_bench");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 128), "create 128MB pool");

    void** ptrs = (void**)malloc(T4C_NITERS * sizeof(void*));
    CHECK(ptrs != NULL, "malloc ptr array");

    /* 预热 (M7: 修复泄漏 — 使用独立数组) */
    {
        void** warm = (void**)malloc(500 * sizeof(void*));
        if (warm) {
            for (int i = 0; i < 500; i++) {
                size_t sz = t4c_sizes[i % 5];
                warm[i] = phmas_malloc(tp.heap, sz);
            }
            for (int i = 0; i < 500; i++)
                phmas_free(tp.heap, warm[i]);
            free(warm);
        }
    }

    double t0 = get_time_ms();
    for (int i = 0; i < T4C_NITERS; i++) {
        size_t sz = t4c_sizes[i % 5];
        ptrs[i] = phmas_malloc(tp.heap, sz);
        if (ptrs[i]) memset(ptrs[i], (char)i, sz > 64 ? 64 : sz);
    }
    for (int i = 0; i < T4C_NITERS; i++) {
        if (ptrs[i]) phmas_free(tp.heap, ptrs[i]);
    }
    double t1 = get_time_ms();
    double phmas_ops = (T4C_NITERS * 2.0) / ((t1 - t0) / 1000.0);

    /* 系统 malloc */
    t0 = get_time_ms();
    for (int i = 0; i < T4C_NITERS; i++) {
        size_t sz = t4c_sizes[i % 5];
        ptrs[i] = malloc(sz);
        if (ptrs[i]) memset(ptrs[i], (char)i, sz > 64 ? 64 : sz);
    }
    for (int i = 0; i < T4C_NITERS; i++) {
        free(ptrs[i]);
    }
    t1 = get_time_ms();
    double sys_ops = (T4C_NITERS * 2.0) / ((t1 - t0) / 1000.0);

    printf("\n         PHMAS: %10.0f ops/s\n", phmas_ops);
    printf("         system: %10.0f ops/s\n", sys_ops);
    printf("         ratio:  %10.2fx\n", phmas_ops / sys_ops);

    free(ptrs);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * 主入口
 * ============================================================ */
TESTS_MAIN(
    test_t4a_small_alloc();
    test_t4b_large_alloc();
    test_t4c_mixed_load();
)
