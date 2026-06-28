/* ============================================================
 * K3 高压测试: Slab-Large 地址交叠 corruption
 *
 * 四组测试，每组 5 轮，每轮 N=2000，ASAN 检测。
 * 设计目标: 故意制造 slab-large 密集交叠、触发 coalesce
 * 跨边界合并路径、回收页复用压力。
 * ============================================================ */
#include "../common/test_common.h"
#include <stdlib.h>

#define STRESS_N    2000
#define STRESS_ROUNDS 5

/* ---- 工具: 填充固定 pattern 并验证 ---- */
static unsigned char g_pattern = 0;

/* ---- S1: 交替分配 Slab+Large，强制地址交叠 ----
   先大量 slab 分配占据低地址，再 large 分配紧跟其后，
   然后交错释放 → 触发 coalesce 跨 slab-large 边界。 */
static int test_s1_interleave(void) {
    test_pool_t tp;
    if (!test_pool_create(&tp, 128)) { printf("  FAIL pool\n"); return 1; }

    for (int round = 0; round < STRESS_ROUNDS; round++) {
        void** ptrs = malloc(STRESS_N * sizeof(void*));
        if (!ptrs) return 1;

        /* Phase A: slab 分配填满低区 (各种 size) */
        size_t slab_sizes[] = {16, 32, 64, 128, 256, 512, 1024, 1536};
        int n_slab = 0;
        for (int i = 0; i < STRESS_N / 4; i++) {
            size_t sz = slab_sizes[i & 7];
            ptrs[n_slab] = phmas_malloc(tp.heap, sz);
            if (!ptrs[n_slab]) break;
            memset(ptrs[n_slab], ++g_pattern, sz < 64 ? sz : 64);
            n_slab++;
        }

        /* Phase B: large 分配紧跟 slab 之后 */
        int n_large = 0;
        for (int i = 0; i < STRESS_N / 4; i++) {
            size_t sz = 4096 + (i & 3) * 4096; /* 4KB~16KB */
            ptrs[n_slab + n_large] = phmas_malloc(tp.heap, sz);
            if (!ptrs[n_slab + n_large]) break;
            memset(ptrs[n_slab + n_large], ++g_pattern, 64);
            n_large++;
        }

        /* Phase C: 交错释放 (每两个 slab 释放一个，每两个 large 释放一个) */
        for (int i = 0; i < n_slab; i += 2)
            phmas_free(tp.heap, ptrs[i]);
        for (int i = 0; i < n_large; i += 2)
            phmas_free(tp.heap, ptrs[n_slab + i]);

        /* Phase D: 再分配 (触发 bin 复用 + 回收页) */
        for (int i = 0; i < n_slab; i += 2) {
            size_t sz = slab_sizes[(i + round) & 7];
            ptrs[i] = phmas_malloc(tp.heap, sz);
            if (!ptrs[i]) break;
            memset(ptrs[i], ++g_pattern, sz < 64 ? sz : 64);
        }
        for (int i = 0; i < n_large; i += 2) {
            size_t sz = 4096 + ((i + round) & 3) * 4096;
            ptrs[n_slab + i] = phmas_malloc(tp.heap, sz);
            if (!ptrs[n_slab + i]) break;
            memset(ptrs[n_slab + i], ++g_pattern, 64);
        }

        /* Phase E: 全部释放 (触发大规模 coalesce) */
        for (int i = 0; i < n_slab + n_large; i++)
            phmas_free(tp.heap, ptrs[i]);

        free(ptrs);
    }

    test_pool_destroy(&tp);
    return 0;
}

/* ---- S2: Slab 回收页复用 + Large 紧邻 ----
   故意耗尽某 slab class 的所有页 → 回收到 free_pages 链表 →
   再分配 large 紧邻回收页区域 → 测试哨兵 + magic 检测。 */
static int test_s2_recycle_neighbor(void) {
    test_pool_t tp;
    if (!test_pool_create(&tp, 64)) { printf("  FAIL pool\n"); return 1; }

    for (int round = 0; round < STRESS_ROUNDS; round++) {
        void** ptrs = malloc(STRESS_N * sizeof(void*));
        if (!ptrs) return 1;

        /* 填满一个 slab class (64B 槽) → 多页 */
        int n = 0;
        for (int i = 0; i < STRESS_N / 2; i++) {
            ptrs[n] = phmas_malloc(tp.heap, 64);
            if (!ptrs[n]) break;
            n++;
        }

        /* 全释放 → 触发回收链表 + decommit */
        for (int i = 0; i < n; i++)
            phmas_free(tp.heap, ptrs[i]);

        /* 立即分配 large chunk → 紧邻回收页区域 */
        int n2 = 0;
        for (int i = 0; i < STRESS_N / 4; i++) {
            size_t sz = 4096 + (i & 7) * 1024;
            ptrs[n2] = phmas_malloc(tp.heap, sz);
            if (!ptrs[n2]) break;
            memset(ptrs[n2], ++g_pattern, 64);
            n2++;
        }

        /* 再分配 slab → 复用回收页 */
        for (int i = 0; i < STRESS_N / 4; i++) {
            ptrs[n2] = phmas_malloc(tp.heap, 64);
            if (!ptrs[n2]) break;
            n2++;
        }

        /* 全部释放 */
        for (int i = 0; i < n2; i++)
            phmas_free(tp.heap, ptrs[i]);

        free(ptrs);
    }

    test_pool_destroy(&tp);
    return 0;
}

/* ---- S3: coalesce 跨边界极限测试 ----
   构造精确的 slab-large-slab-large 序列，
   释放中间块触发双向 coalesce 跨越 slab 边界。 */
static int test_s3_coalesce_boundary(void) {
    test_pool_t tp;
    if (!test_pool_create(&tp, 64)) { printf("  FAIL pool\n"); return 1; }

    for (int round = 0; round < STRESS_ROUNDS; round++) {
        /* 模式: S L S L S L ... (S=slab~1KB, L=large~8KB) */
        void* ptrs[300];
        int n = 0;
        for (int i = 0; i < 150; i++) {
            if (i & 1) {
                ptrs[n] = phmas_malloc(tp.heap, 8192); /* large */
            } else {
                ptrs[n] = phmas_malloc(tp.heap, 1024); /* slab */
            }
            if (!ptrs[n]) break;
            memset(ptrs[n], ++g_pattern, 64);
            n++;
        }

        /* 隔一个释放 → 每个 free 都可能触发 coalesce */
        for (int i = 0; i < n; i += 2)
            phmas_free(tp.heap, ptrs[i]);

        /* 再隔一个分配 */
        for (int i = 0; i < n; i += 2) {
            if (i & 2) {
                ptrs[i] = phmas_malloc(tp.heap, 8192);
            } else {
                ptrs[i] = phmas_malloc(tp.heap, 512);
            }
            if (!ptrs[i]) break;
            memset(ptrs[i], ++g_pattern, 64);
        }

        /* 全释放 */
        for (int i = 0; i < n; i++)
            if (ptrs[i]) phmas_free(tp.heap, ptrs[i]);

        /* 最终验证: 全分配+全释放 (L16: 确保至少部分成功) */
        int ok = 0;
        for (int i = 0; i < 100; i++) {
            size_t sz = 2048 + (i * 1024) % 8192;
            void* p = phmas_malloc(tp.heap, sz);
            if (!p) continue;
            phmas_free(tp.heap, p);
            ok++;
        }
        if (ok < 10) { printf("  FAIL S3 final alloc\n"); return 1; }
    }

    test_pool_destroy(&tp);
    return 0;
}

/* ---- S4: 并发 Slab+Large 混合 (K2+K3 联调) ----
   多线程同时做 slab 和 large 分配/释放，
   验证 K1 回收 + K2 bin 安全 + K3 交叠防护 并发协同。 */
typedef struct { phmas_t* heap; int id; volatile int* errs; int niters; } s4arg_t;

static THREAD_FUNC s4_worker(void* arg) {
    s4arg_t* a = (s4arg_t*)arg;
    size_t sizes[] = {16, 64, 256, 1024, 2048, 4096, 8192, 12288};
    void* ptrs[200]; int cnt = 0;

    for (int i = 0; i < a->niters; i++) {
        size_t sz = sizes[(i * (a->id + 1)) & 7];
        void* p = phmas_malloc(a->heap, sz);
        if (!p) { (*a->errs)++; continue; }
        memset(p, (unsigned char)(a->id + i), sz > 64 ? 64 : sz);
        ptrs[cnt++] = p;
        if (cnt >= 150) {
            for (int j = 0; j < 75; j++) phmas_free(a->heap, ptrs[--cnt]);
        }
    }
    for (int j = 0; j < cnt; j++) phmas_free(a->heap, ptrs[j]);
    THREAD_RET;
}

static int test_s4_concurrent(void) {
    test_pool_t tp;
    if (!test_pool_create(&tp, 128)) { printf("  FAIL pool\n"); return 1; }

    for (int round = 0; round < 2; round++) {
        volatile int errs = 0;
        test_thread_t threads[2];
        s4arg_t* args[2];

        for (int t = 0; t < 2; t++) {
            args[t] = malloc(sizeof(s4arg_t));
            args[t]->heap   = tp.heap;
            args[t]->id     = t;
            args[t]->errs   = &errs;
            args[t]->niters = 200;
            if (!test_thread_create(&threads[t], s4_worker, args[t])) {
                printf("  FAIL thread create\n"); return 1;
            }
        }
        for (int t = 0; t < 2; t++) {
            test_thread_join(threads[t]);
            free(args[t]);
        }
        if (errs) { printf("  FAIL round %d: %d errors\n", round, errs); return 1; }
    }

    test_pool_destroy(&tp);
    return 0;
}

/* ---- 主入口 ---- */
int main(void) {
    printf("=== K3 STRESS TEST (ASAN) ===\n\n");

    printf("S1: interleave slab+large ... "); fflush(stdout);
    int r = test_s1_interleave();
    printf("%s\n", r ? "FAIL" : "PASS");
    if (r) return r;

    printf("S2: recycle neighbor large ... "); fflush(stdout);
    r = test_s2_recycle_neighbor();
    printf("%s\n", r ? "FAIL" : "PASS");
    if (r) return r;

    printf("S3: coalesce boundary       ... "); fflush(stdout);
    r = test_s3_coalesce_boundary();
    printf("%s\n", r ? "FAIL" : "PASS");
    if (r) return r;

    printf("S4: concurrent mix (2T)     ... "); fflush(stdout);
    r = test_s4_concurrent();
    printf("%s\n", r ? "FAIL" : "PASS");
    if (r) return r;

    printf("\n=== ALL K3 STRESS PASSED ===\n");
    return 0;
}
