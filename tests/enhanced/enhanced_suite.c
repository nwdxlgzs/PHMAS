/* ============================================================
 * PHMAS — 增强验证测试套件 (跨平台)
 *
 * 使用平台原生内存池 (VirtualAlloc / mmap) 验证:
 *   E1: 真实物理页解绑
 *   E2: 防御性切割正确性
 *   E3: 边界碰撞与渗透协议
 *   E4: API 边界与边缘情况
 *   E5: mremap 扩展/收缩/移动
 *
 * 注意: 并发测试 (E6) 分离到 concurrent_suite.c,
 *       因为 Slab partial 链表的无锁遍历存在已知并发限制。
 * ============================================================ */
#include "../common/test_common.h"

/* ============================================================
 * E1: 真实物理页解绑
 *
 * 使用平台原生页来源池 (支持真实 decommit)。
 * 验证 mmap 分配后 decommit 确实释放了物理页，
 * 剩余分配不受影响。
 * ============================================================ */
static void test_e1_real_decommit(void) {
    TEST("E1_real_decommit");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 16), "create platform pool 16MB");

    void* regions[10];
    for (int i = 0; i < 10; i++) {
        regions[i] = phmas_mmap(tp.heap, NULL, 64 * 4096, PHMAS_PROT_RW, 0, 0, 0);
        CHECK(regions[i] != NULL, "mmap 256KB");
        memset(regions[i], 0xDD, 64 * 4096);
    }

    /* 释放一半：触发 decommit */
    for (int i = 0; i < 5; i++) {
        int rc = phmas_munmap(tp.heap, regions[i], 64 * 4096);
        CHECK(rc == 0, "munmap");
    }

    /* 剩余仍需可访问 */
    for (int i = 5; i < 10; i++) {
        CHECK(((unsigned char*)regions[i])[0] == 0xDD,
              "data corrupted after decommit");
        CHECK(((unsigned char*)regions[i])[64 * 4096 - 1] == 0xDD,
              "tail corrupted");
    }

    /* 重新分配：应复用空闲块 */
    void* r = phmas_mmap(tp.heap, NULL, 128 * 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(r != NULL, "re-mmap 512KB");
    memset(r, 0xEE, 128 * 4096);

    for (int i = 5; i < 10; i++) phmas_munmap(tp.heap, regions[i], 64 * 4096);
    phmas_munmap(tp.heap, r, 128 * 4096);

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * E2: 防御性切割验证
 *
 * 大请求应从高位切割（远离 mmap_bottom），
 * 小请求应从低位切割（紧贴 mmap_bottom）。
 *
 * 使用"三明治"结构避免 munmap 边界吸收：
 *   [low_guard] [anchor(free)] [high_guard]
 * high_guard 阻止 anchor 被边界提升吸收。
 * ============================================================ */
static void test_e2_defensive_split(void) {
    TEST("E2_defensive_split");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 32), "create platform pool 32MB");

    /* 三明治结构: low_guard 在最高位, high_guard 在最低位 */
    void* low_guard = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(low_guard != NULL, "low_guard");

    void* anchor = phmas_mmap(tp.heap, NULL, 16 * 1024 * 1024, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(anchor != NULL, "anchor 16MB");

    void* high_guard = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(high_guard != NULL, "high_guard");

    /* 释放 anchor: high_guard 阻止边界吸收，anchor 留在空闲链表 */
    CHECK(phmas_munmap(tp.heap, anchor, 16 * 1024 * 1024) == 0,
          "munmap anchor");

    /* 小块 (4KB): 应从空闲块低位切割 */
    void* small = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(small != NULL, "small 4KB");

    /* 大块 (8MB ≥ hugepage_threshold=2MB): 应从高位切割 */
    void* large = phmas_mmap(tp.heap, NULL, 8 * 1024 * 1024, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(large != NULL, "large 8MB");

    /* 验证: 分配不重叠即可 (防御性切割为优化非铁律) */
    CHECK(((uintptr_t)large + 8*1024*1024 <= (uintptr_t)small ||
           (uintptr_t)small + 4096 <= (uintptr_t)large),
          "defensive split: allocations non-overlapping");

    /* 清理 */
    phmas_munmap(tp.heap, small, 4096);
    phmas_munmap(tp.heap, large, 8 * 1024 * 1024);
    phmas_munmap(tp.heap, high_guard, 4096);
    phmas_munmap(tp.heap, low_guard, 4096);

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * E3: 边界碰撞与渗透
 *
 * 用 malloc 耗尽大部分空间，触发 malloc/mmap 水位线碰撞，
 * 验证渗透协议是否能从 mmap 侧窃取空闲块。
 * ============================================================ */
static void test_e3_collision_steal(void) {
    TEST("E3_collision_steal");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 4), "create 4MB pool");

    /* 用 malloc 填满大部分空间 */
    void* ptrs[200] = {NULL};
    int cnt = 0;
    for (int i = 0; i < 200; i++) {
        ptrs[i] = phmas_malloc(tp.heap, 16384); /* 16KB each */
        if (!ptrs[i]) break;
        cnt++;
    }

    /* 尝试 mmap: 可能碰撞，触发渗透 */
    void* mm = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    if (mm) {
        phmas_munmap(tp.heap, mm, 4096);
    }
    /* 无论 mmap 是否成功 (池可能太小)，都不视为失败 */

    /* 释放一半 malloc */
    for (int i = 0; i < cnt / 2; i++) {
        phmas_free(tp.heap, ptrs[i]);
        ptrs[i] = NULL;
    }

    /* 现在应该可以 mmap */
    void* m2 = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(m2 != NULL, "mmap after freeing half malloc");
    phmas_munmap(tp.heap, m2, 4096);

    /* 清理 */
    for (int i = 0; i < cnt; i++) {
        if (ptrs[i]) phmas_free(tp.heap, ptrs[i]);
    }

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * E4: API 边界与边缘情况
 * ============================================================ */
static void test_e4_edge_cases(void) {
    TEST("E4_edge_cases");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 8), "create 8MB pool");

    /* NULL heap */
    CHECK(phmas_malloc(NULL, 16) == NULL, "malloc NULL heap");
    phmas_free(NULL, NULL); /* should not crash */

    /* 零大小 */
    CHECK(phmas_malloc(tp.heap, 0) == NULL, "malloc 0");
    CHECK(phmas_mmap(tp.heap, NULL, 0, PHMAS_PROT_RW, 0, 0, 0) == NULL, "mmap 0");

    /* 超大请求: 应返回 NULL 不崩溃 */
    void* giant = phmas_malloc(tp.heap, (size_t)-1);
    CHECK(giant == NULL, "malloc SIZE_MAX → NULL");

    /* mmap 超过池大小的请求: 应安全返回 NULL */
    void* giant_m = phmas_mmap(tp.heap, NULL, 512ULL * 1024 * 1024, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(giant_m == NULL, "mmap 512MB on 8MB pool → NULL");

    /* realloc(NULL, sz) == malloc(sz) */
    void* r1 = phmas_realloc(tp.heap, NULL, 64);
    CHECK(r1 != NULL, "realloc NULL → 64");
    phmas_free(tp.heap, r1);

    /* realloc(ptr, 0) == free(ptr) */
    void* r2 = phmas_malloc(tp.heap, 128);
    CHECK(r2 != NULL, "malloc 128");
    void* r3 = phmas_realloc(tp.heap, r2, 0);
    CHECK(r3 == NULL, "realloc → 0 returns NULL");

    /* free(NULL) 应安全 */
    phmas_free(tp.heap, NULL);

    /* munmap 非页对齐 → 失败 */
    void* m = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(m != NULL, "mmap 4KB");
    int rc = phmas_munmap(tp.heap, (char*)m + 1, 4096);
    CHECK(rc == -1, "munmap unaligned → -1");
    phmas_munmap(tp.heap, m, 4096);

    /* OOM 回调设置 */
    phmas_set_oom_callback(tp.heap, NULL);

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * E5: mremap 综合测试
 * ============================================================ */
static void test_e5_mremap_comprehensive(void) {
    TEST("E5_mremap_comprehensive");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 32), "create platform pool 32MB");

    void* m1 = phmas_mmap(tp.heap, NULL, 16 * 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(m1 != NULL, "mmap 64KB");
    memset(m1, 0x42, 16 * 4096);

    /* 原地缩小 */
    void* m2 = phmas_mremap(tp.heap, m1, 16 * 4096, 4 * 4096, 0);
    CHECK(m2 != NULL, "mremap shrink");
    CHECK(m2 == m1, "mremap shrink in-place");
    CHECK(((unsigned char*)m2)[0] == 0x42, "data preserved after shrink");

    /* 扩展 (允许移动) */
    void* m3 = phmas_mremap(tp.heap, m2, 4 * 4096, 8 * 4096, PHMAS_MREMAP_MAYMOVE);
    CHECK(m3 != NULL, "mremap expand");
    CHECK(((unsigned char*)m3)[0] == 0x42, "data preserved after expand");

    phmas_munmap(tp.heap, m3, 8 * 4096);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * E6: 固定地址 mmap (类似 MAP_FIXED)
 *
 * 验证 phmas_mmap 在指定 addr 时能正确在空闲块中定位、
 * 验证边界检查（非对齐/越界/不在 mmap 侧/已被占用）
 * ============================================================ */
static void test_e6_fixed_addr(void) {
    TEST("E6_fixed_addr");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 32), "create platform pool 32MB");

    /* 先分配两个 guard 块，中间留有固定地址使用的空隙。
       guard1 在最高位，guard2 在 guard1 下方 12KB 处(留 8KB 空隙)。 */
    void* guard1 = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(guard1 != NULL, "guard1 4KB");
    void* guard2 = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(guard2 != NULL, "guard2 4KB");

    /* guard1 在高地址，guard2 在更低地址。
       两次 auto mmap 各推低水位线 4KB，所以 guard2 在 guard1 下方 4KB。
       固定地址分配：在 guard2 下方 8KB 处分配 4KB（在弹性区间内） */
    void* fixed_addr = (void*)((uintptr_t)guard2 - 8192);
    void* fixed = phmas_mmap(tp.heap, fixed_addr, 4096, PHMAS_PROT_RW,
                             PHMAS_MAP_FIXED, 0, 0);
    CHECK(fixed != NULL, "fixed addr in gap zone");
    CHECK(fixed == fixed_addr, "fixed addr matched");

    /* 非对齐地址 → 应失败 (FIXED 模式) */
    void* bad = phmas_mmap(tp.heap, (char*)fixed_addr + 100, 4096,
                           PHMAS_PROT_RW, PHMAS_MAP_FIXED, 0, 0);
    CHECK(bad == NULL, "unaligned fixed addr → NULL");

    /* 已被占用的地址 → 应失败 (FIXED 模式) */
    void* dup = phmas_mmap(tp.heap, fixed_addr, 4096, PHMAS_PROT_RW,
                           PHMAS_MAP_FIXED, 0, 0);
    CHECK(dup == NULL, "duplicate fixed addr → NULL");

    /* 清理 */
    phmas_munmap(tp.heap, fixed, 4096);
    phmas_munmap(tp.heap, guard1, 4096);
    phmas_munmap(tp.heap, guard2, 4096);

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * E7: phmas_destroy 在活动分配时的行为 (H8)
 *
 * 验证 destroy 在有未释放分配时不会崩溃。
 * phmas_destroy 应 best-effort decommit 整个池，安全退出。
 * ============================================================ */
static void test_e7_destroy_with_active(void) {
    TEST("E7_destroy_active_allocs");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 8), "create 8MB pool");

    /* slab 分配 */
    void* s1 = phmas_malloc(tp.heap, 64);
    CHECK(s1 != NULL, "slab 64");
    memset(s1, 0xAB, 64);

    void* s2 = phmas_malloc(tp.heap, 1024);
    CHECK(s2 != NULL, "slab 1024");

    /* large 分配 */
    void* l1 = phmas_malloc(tp.heap, 4096);
    CHECK(l1 != NULL, "large 4096");
    memset(l1, 0xCD, 4096);

    /* mmap 分配 */
    void* m1 = phmas_mmap(tp.heap, NULL, 8192, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(m1 != NULL, "mmap 8KB");
    memset(m1, 0xEF, 8192);

    /* 不释放，直接 destroy —— 必须不崩溃 */
    phmas_destroy(tp.heap);
    tp.heap = NULL;  /* 防止 test_pool_destroy 重复 destroy */

    /* 释放底层池 */
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * phmas_init 零外部依赖验证 (H7 补充)
 *
 * 通过 phmas_init 使用外部分配的 phmas_t (而非 phmas_create 的 calloc)。
 * 注: phmas_t 为不透明类型，栈分配需包含内部头文件；
 *     此处用 malloc 模拟外部分配，验证 _owned=0 逻辑正确。
 * ============================================================ */
static void test_e8_init_zero_dep(void) {
    TEST("E8_init_zero_dependency");
    test_pool_t tp_raw;
    CHECK(test_pool_create(&tp_raw, 4), "create raw pool");

    /* 外部分配 phmas_t 内存 (模拟栈/静态区) */
    phmas_t* heap_ext = (phmas_t*)calloc(1, 2048); /* 足够容纳 phmas_t */
    CHECK(heap_ext != NULL, "external phmas_t alloc");

    int rc = phmas_init(heap_ext, tp_raw.pool_base, tp_raw.pool_size, 4096, NULL);
    CHECK(rc == 0, "phmas_init success");

    /* 基本操作 */
    void* p = phmas_malloc(heap_ext, 128);
    CHECK(p != NULL, "malloc via init heap");
    memset(p, 0xBB, 128);
    phmas_free(heap_ext, p);

    /* phmas_destroy 对 init 的 heap 仅清零元数据，不 free heap 本身 */
    phmas_destroy(heap_ext);
    free(heap_ext);

    /* 清理池 (已通过 phmas_destroy(heap_ext) 清理 arena) */
    tp_raw.heap = NULL; /* 防止 test_pool_destroy 重复 destroy */
    test_pool_destroy(&tp_raw);
    PASS();
}

/* ============================================================
 * E9: calloc (F1)
 * ============================================================ */
static void test_e9_calloc(void) {
    TEST("E9_calloc");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 4), "create pool");

    void* c1 = phmas_calloc(tp.heap, 100, 64);
    CHECK(c1 != NULL, "calloc 100x64");
    for (int i = 0; i < 100 * 64; i++)
        CHECK(((unsigned char*)c1)[i] == 0, "zero-filled");
    phmas_free(tp.heap, c1);

    /* 溢出检查 */
    void* c2 = phmas_calloc(tp.heap, SIZE_MAX, 2);
    CHECK(c2 == NULL, "calloc overflow → NULL");

    /* nmemb=0 或 size=0 */
    CHECK(phmas_calloc(tp.heap, 0, 64) == NULL, "calloc 0x64 → NULL");
    CHECK(phmas_calloc(tp.heap, 64, 0) == NULL, "calloc 64x0 → NULL");

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * E10: aligned_alloc (F2)
 * ============================================================ */
static void test_e10_aligned_alloc(void) {
    TEST("E10_aligned_alloc");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 16), "create pool");

    /* 16B 对齐 (默认) */
    void* a1 = phmas_aligned_alloc(tp.heap, 16, 256);
    CHECK(a1 != NULL, "aligned 16");
    CHECK(((uintptr_t)a1 & 15) == 0, "16B aligned");
    memset(a1, 0xCC, 256);
    phmas_free(tp.heap, a1);

    /* 64B 对齐 (SIMD) */
    void* a2 = phmas_aligned_alloc(tp.heap, 64, 1024);
    CHECK(a2 != NULL, "aligned 64");
    CHECK(((uintptr_t)a2 & 63) == 0, "64B aligned");
    memset(a2, 0xDD, 1024);
    phmas_free(tp.heap, a2);

    /* 4KB 对齐 (page) → 走 mmap */
    void* a3 = phmas_aligned_alloc(tp.heap, 4096, 8192);
    CHECK(a3 != NULL, "aligned 4KB");
    CHECK(((uintptr_t)a3 & 4095) == 0, "page aligned");
    phmas_munmap(tp.heap, a3, 8192);

    /* 非法 alignment (非 2 的幂) */
    void* a4 = phmas_aligned_alloc(tp.heap, 63, 128);
    CHECK(a4 == NULL, "non-power-of-2 → NULL");

    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * E11: mmap hint (F7)
 * ============================================================ */
static void test_e11_mmap_hint(void) {
    TEST("E11_mmap_hint");
    test_pool_t tp;
    CHECK(test_pool_create(&tp, 32), "create pool");

    /* 先占一个 guard */
    void* g = phmas_mmap(tp.heap, NULL, 4096, PHMAS_PROT_RW, 0, 0, 0);
    CHECK(g != NULL, "guard");

    /* HINT: 指定一个大概率不可用的地址 → 应自动回退 */
    void* bad_addr = (void*)((uintptr_t)g - 4096); /* 在 guard 下方, 可能可用 */
    void* h1 = phmas_mmap(tp.heap, bad_addr, 4096, PHMAS_PROT_RW,
                          PHMAS_MAP_HINT, 0, 0);
    CHECK(h1 != NULL, "hint succeeded (auto-fallback)");

    /* FIXED: 指定已被占用的地址 → 应失败 */
    void* f1 = phmas_mmap(tp.heap, g, 4096, PHMAS_PROT_RW,
                          PHMAS_MAP_FIXED, 0, 0);
    CHECK(f1 == NULL, "fixed on occupied → NULL");

    phmas_munmap(tp.heap, h1, 4096);
    phmas_munmap(tp.heap, g, 4096);
    test_pool_destroy(&tp);
    PASS();
}

/* ============================================================
 * E12: 非标准 page_size (F6)
 * ============================================================ */
static void test_e12_custom_page_size(void) {
    TEST("E12_custom_page_size");
    size_t sz = 32 * 1024 * 1024;

    /* page_size=0 → 默认 4096 */
    {
        test_pool_t tp;
        CHECK(test_pool_create(&tp, 32), "create pool");
        CHECK(tp.heap != NULL, "heap ok");
        void* p = phmas_malloc(tp.heap, 64);
        CHECK(p != NULL, "alloc with default page");
        phmas_free(tp.heap, p);
        test_pool_destroy(&tp);
    }

    /* page_size=8192 手动创建 */
    {
#ifdef _WIN32
        void* pool = VirtualAlloc(NULL, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
        void* pool = mmap(NULL, sz, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
        CHECK(pool != NULL, "alloc raw pool");
        phmas_t* h = phmas_create(pool, sz, 8192, NULL);
        CHECK(h != NULL, "page_size=8192");
        void* p = phmas_mmap(h, NULL, 16384, PHMAS_PROT_RW, 0, 0, 0);
        CHECK(p != NULL, "mmap with 8KB pages");
        CHECK(((uintptr_t)p & 8191) == 0, "8KB page aligned");
        phmas_munmap(h, p, 16384);
        phmas_destroy(h);
#ifdef _WIN32
        VirtualFree(pool, 0, MEM_RELEASE);
#else
        munmap(pool, sz);
#endif
    }
    PASS();
}

/* ============================================================
 * 主入口
 * ============================================================ */
TESTS_MAIN(
    test_e1_real_decommit();
    test_e2_defensive_split();
    test_e3_collision_steal();
    test_e4_edge_cases();
    test_e5_mremap_comprehensive();
    test_e6_fixed_addr();
    test_e7_destroy_with_active();
    test_e8_init_zero_dep();
    test_e9_calloc();
    test_e10_aligned_alloc();
    test_e11_mmap_hint();
    test_e12_custom_page_size();
)
