/* ============================================================
 * PHMAS — 核心生命周期与公有 API 实现
 * ============================================================ */

#include "internals.h"
#include "phmas/phmas_sanitizer.h"
#include <stdlib.h>
#include <string.h>

/* ---- 前向声明 (实现在下方) ---- */

/* ============================================================
 * 生命周期
 * ============================================================ */

int phmas_init(phmas_t* heap, void* pool_base, size_t pool_size,
               size_t page_size, const phmas_os_proxy_config_t* os_proxy) {
    if (!heap || !pool_base || pool_size < (2 * PHMAS_PAGE_SIZE)) {
        return -1;
    }
    if (((uintptr_t)pool_base & PHMAS_PAGE_MASK) != 0) {
        return -1;
    }

    const phmas_platform_ops_t* ops = phmas_platform_detect();

    if (page_size == 0) page_size = PHMAS_PAGE_SIZE;
    if (page_size < PHMAS_PAGE_SIZE || (page_size & (page_size - 1)) != 0) {
        return -1;
    }

    /* 清零 phmas_t，绑定函数指针 */
    memset(heap, 0, sizeof(*heap));
    heap->pool_base = pool_base;
    heap->pool_size = pool_size;

    heap->malloc_fn  = phmas_malloc;
    heap->realloc_fn = phmas_realloc;
    heap->free_fn    = phmas_free;
    heap->mmap_fn    = phmas_mmap;
    heap->mremap_fn  = phmas_mremap;
    heap->munmap_fn  = phmas_munmap;

    if (os_proxy) {
        memcpy(&heap->os_proxy, os_proxy, sizeof(*os_proxy));
    }

    phmas_arena_init(heap, ops, page_size);

    /* M15: phmas_arena_init can fail silently (sets arena->magic=0 when
     * the pool is too small — e.g. data_pages < 1 or mmap/malloc collision).
     * Validate arena integrity before declaring success. */
    {
        arena_t* arena = phmas_arena(heap);
        if (arena->magic != PHMAS_MAGIC) {
            return -1;
        }
    }

    /* L7: 注册 Valgrind mempool */
    PHMAS_VG_MEMPOOL_CREATE(heap, heap->pool_base);

    return 0;
}

phmas_t* phmas_create(void* pool_base, size_t pool_size, size_t page_size,
                      const phmas_os_proxy_config_t* os_proxy) {
    phmas_t* heap = (phmas_t*)calloc(1, sizeof(phmas_t));
    if (!heap) return NULL;
    if (phmas_init(heap, pool_base, pool_size, page_size, os_proxy) != 0) {
        free(heap);
        return NULL;
    }
    heap->_owned = 1; /* 标记由 phmas_create 分配 */
    return heap;
}

void phmas_destroy(phmas_t* heap) {
    if (!heap) return;
    /* L7: 注销 Valgrind mempool */
    PHMAS_VG_MEMPOOL_DESTROY(heap);
    int owned = heap->_owned;

    /* M3 修复: best-effort 物理解绑整个池。
       在 destroy 上下文中无并发访问，直接 decommit 安全。
       只 decommit 数据区 (元数据区即将随池一起释放)。
       失败时静默忽略 (池即将被 OS 回收)。 */
    arena_t* arena = phmas_arena(heap);
    if (arena && arena->magic == PHMAS_MAGIC) {
        void* data_start = (void*)phmas_data_start(arena);
        size_t data_len = arena->L - (uintptr_t)arena->meta_pages * arena->P;
        PLATFORM_DECOMMIT(data_start, data_len);
    }

    memset(heap, 0, sizeof(*heap));
    if (owned) free(heap);
}

/* ============================================================
 * Arena 初始化
 * ============================================================ */

void phmas_arena_init(phmas_t* heap, const phmas_platform_ops_t* ops,
                      size_t page_size) {
    arena_t* arena = phmas_arena(heap);
    memset(arena, 0, sizeof(*arena));

    /* H3 修复: page_size 参数生效 */
    size_t P = page_size;
    size_t L = heap->pool_size;

    arena->magic             = PHMAS_MAGIC;
    arena->P                 = P;
    arena->L                 = L;
    arena->hugepage_threshold = PHMAS_HUGEPAGE_THRESHOLD;
    arena->hugepage_P        = PHMAS_HUGEPAGE_SIZE;

    /* H5/M12 修复: 平台操作集存入 arena，每实例独立 */
    arena->platform_ops      = ops;
    arena->last_error        = PHMAS_ERROR_NONE;

    /* C6: 计算 slab 页位图。
       位图位于 arena 页之后，每数据页 1 bit。
       meta_pages = 1 (arena) + bitmap_pages。
       位图内存永不被 decommit (属于元数据区)。 */
    {
        uint32_t raw_total_pages = (uint32_t)(L / P);
        /* 至少保留 1 个数据页 */
        if (raw_total_pages < 2) { arena->magic = 0; return; }
        uint32_t bitmap_bytes = (raw_total_pages + 7) / 8;
        uint32_t bitmap_pages = (uint32_t)((bitmap_bytes + P - 1) / P);
        arena->meta_pages = 1 + bitmap_pages;  /* arena页 + 位图页 */
        uint32_t data_pages = raw_total_pages - arena->meta_pages;
        if (data_pages < 1) { arena->magic = 0; return; }
        arena->total_data_pages = data_pages;
        arena->slab_bitmap = (uint8_t*)((char*)arena + P);
        memset(arena->slab_bitmap, 0, bitmap_bytes);
    }

    /* Malloc 起始: 元数据区之后，向上取整到 MAX_ALIGN */
    uintptr_t malloc_start = (uintptr_t)heap->pool_base
                             + (uintptr_t)arena->meta_pages * P;
    malloc_start = phmas_align_up(malloc_start, PHMAS_MAX_ALIGN);

    atomic_init(&arena->malloc_top, malloc_start);

    /* Mmap 起始: 池尾，向下取整到页 */
    uintptr_t mmap_end = (uintptr_t)heap->pool_base + L;
    mmap_end = phmas_align_down(mmap_end, P);
    atomic_init(&arena->mmap_bottom, mmap_end);

    /* 需要严格大于一页的弹性空间 */
    if (mmap_end < malloc_start + P) {
        arena->magic = 0;
        return;
    }

    /* 渗透状态 */
    atomic_init(&arena->steal_in_progress, false);
    atomic_init(&arena->steal_failures, 0);

    /* 初始化所有锁 */
    phmas_lock_init(&arena->malloc_lock);
    phmas_lock_init(&arena->mmap_lock);
    for (int i = 0; i < PHMAS_SLAB_MAX_CLASSES; i++) {
        phmas_lock_init(&arena->slab_locks[i]);
    }

    /* 初始化链表头 (PG_NULL = 0 表示空) */
    for (int i = 0; i < PHMAS_SLAB_MAX_CLASSES; i++) {
        arena->slab_partial[i] = PHMAS_PG_NULL;
        arena->slab_free_pages[i] = PHMAS_PG_NULL;
    }
    for (int i = 0; i < PHMAS_LARGE_BIN_COUNT; i++) {
        arena->large_bins[i] = PHMAS_PG_NULL;
    }
    for (int i = 0; i < PHMAS_MMAP_TOTAL_BINS; i++) {
        arena->mmap_size_bins[i] = PHMAS_PG_NULL;
    }
    arena->mmap_free_head = PHMAS_PG_NULL;
    arena->mmap_free_tail = PHMAS_PG_NULL;

    /* 计算 Slab 类表 */
    phmas_slab_classes_init(arena);
}

/* ============================================================
 * Slab 类表初始化
 *
 * 构建若干类，覆盖 16B 到 LARGE_THRESHOLD 的范围。
 * 每个类的槽大小 = 16 的倍数，逐步增大。
 * ============================================================ */

void phmas_slab_classes_init(arena_t* arena) {
    /* 策略: 小尺寸密 (16B步长)，中尺寸疏 (32B/64B/128B步长) */
    struct { uint16_t slot_size; } cfg[] = {
        {16},  {32},  {48},  {64},  {80},  {96},  {112}, {128},
        {144}, {160}, {176}, {192}, {208}, {224}, {240}, {256},
        {288}, {320}, {352}, {384}, {416}, {448}, {480}, {512},
        {576}, {640}, {704}, {768}, {832}, {896}, {960}, {1024},
        {1088},{1152},{1216},{1280},{1344},{1408},{1472},{1536},
        {1600},{1664},{1728},{1792},{1856},{1920},{1984},{2048},
    };
    int n = (int)(sizeof(cfg) / sizeof(cfg[0]));
    if (n > PHMAS_SLAB_MAX_CLASSES) n = PHMAS_SLAB_MAX_CLASSES;

    arena->num_slab_classes = (uint8_t)n;

    for (int i = 0; i < n; i++) {
        uint16_t slot_sz = cfg[i].slot_size;
        if (slot_sz > PHMAS_LARGE_THRESHOLD) break;

        /* 迭代求解最大 N: 一页内 header(32B) + bitmap + N*slot_sz <= P */
        uint16_t max_n = 0;
        for (uint16_t n_slots = 1; n_slots < 2000; n_slots++) {
            size_t bm_bytes = (n_slots + 7) / 8;
            size_t bm_aligned = PHMAS_ALIGN_UP(bm_bytes, 16);
            size_t data_aligned = PHMAS_ALIGN_UP((size_t)n_slots * slot_sz, 16);
            if (PHMAS_SLAB_HEADER_SIZE + bm_aligned + data_aligned <= arena->P) {
                max_n = n_slots;
            } else {
                break;
            }
        }
        if (max_n == 0) {
            arena->num_slab_classes = (uint8_t)i;
            break;
        }

        size_t bm_bytes  = (max_n + 7) / 8;
        size_t bm_words  = (bm_bytes + 3) / 4; /* uint32_t 字数 */
        size_t bm_aligned = PHMAS_ALIGN_UP(bm_bytes, 16);

        arena->slab_classes[i].slot_size    = slot_sz;
        arena->slab_classes[i].num_slots    = max_n;
        arena->slab_classes[i].bitmap_words = (uint16_t)bm_words;
        arena->slab_classes[i].bitmap_offset = PHMAS_SLAB_HEADER_SIZE;
        arena->slab_classes[i].data_offset   = (uint16_t)(PHMAS_SLAB_HEADER_SIZE + bm_aligned);
    }
}

/* ============================================================
 * M7 修复: 指针边界校验辅助函数
 *
 * 在页号转换前验证 ptr 在 pool_base 范围内，
 * 防止无符号回绕导致越界访问。
 * ============================================================ */
static inline int phmas_ptr_in_pool(phmas_t* heap, void* ptr) {
    return (ptr >= heap->pool_base &&
            (char*)ptr < (char*)heap->pool_base + heap->pool_size);
}

/* ============================================================
 * 指针分类 O(1)
 * ============================================================ */

int phmas_ptr_is_mmap(phmas_t* heap, void* ptr) {
    arena_t* arena = phmas_arena(heap);
    uintptr_t mmap_bottom = atomic_load(&arena->mmap_bottom);
    /* mmap 区在高地址: ptr >= mmap_bottom */
    return ((uintptr_t)ptr >= mmap_bottom);
}

/* ============================================================
 * phmas_malloc
 * ============================================================ */

/* ============================================================
 * phmas_calloc (F1)
 * ============================================================ */
void* phmas_calloc(phmas_t* heap, size_t nmemb, size_t size) {
    if (!heap || nmemb == 0 || size == 0) return NULL;
    /* 溢出检查 */
    if (size > SIZE_MAX / nmemb) {
        arena_t* arena = phmas_arena(heap);
        if (arena) arena->last_error = PHMAS_ERROR_OOM;
        return NULL;
    }
    size_t total = nmemb * size;
    void* p = phmas_malloc(heap, total);
    if (p) memset(p, 0, total);
    return p;
}

/* ============================================================
 * phmas_aligned_alloc (F2)
 * ============================================================ */
#define PHMAS_ALIGNED_MAGIC  0x474E494C415F4448ULL  /* "HD_ALIGN" LE */

void* phmas_aligned_alloc(phmas_t* heap, size_t alignment, size_t size) {
    if (!heap || size == 0) return NULL;
    if (alignment < PHMAS_MAX_ALIGN) alignment = PHMAS_MAX_ALIGN;
    if ((alignment & (alignment - 1)) != 0) {
        arena_t* arena = phmas_arena(heap);
        if (arena) arena->last_error = PHMAS_ERROR_INVALID_PARAM;
        return NULL;
    }

    /* 超大对齐: 直接用 mmap (天然页对齐) */
    if (alignment >= PHMAS_PAGE_SIZE) {
        size_t alloc_sz = PHMAS_ALIGN_UP(size, alignment);
        return phmas_mmap(heap, NULL, alloc_sz, PHMAS_PROT_RW, 0, 0, 0);
    }

    /* 常规路径: 过度分配 + 手动对齐。
       布局: [原始chunk_ptr(8B)][MAGIC(8B)][对齐的用户数据...]
       free 时通过 MAGIC 识别。 */
    size_t extra = alignment + sizeof(phmas_chunk_header_t) + 16;
    void* raw = phmas_malloc(heap, size + extra);
    if (!raw) return NULL;

    uintptr_t aligned = PHMAS_ALIGN_UP(
        (uintptr_t)raw + sizeof(phmas_chunk_header_t) + 16, alignment);
    /* 存储 back-pointer 和 magic */
    ((uint64_t*)(aligned - 16))[0] = (uint64_t)(uintptr_t)phmas_ptr_to_chunk(raw);
    ((uint64_t*)(aligned - 16))[1] = PHMAS_ALIGNED_MAGIC;

    return (void*)aligned;
}

/* ============================================================
 * phmas_malloc
 * ============================================================ */
void* phmas_malloc(phmas_t* heap, size_t size) {
    if (!heap || size == 0) return NULL;
    if (size > SIZE_MAX - PHMAS_MAX_ALIGN) {
        arena_t* arena = phmas_arena(heap);
        if (arena) arena->last_error = PHMAS_ERROR_OOM;
        return NULL;
    }

    /* 对齐到 16 字节 */
    size = PHMAS_ALIGN_UP(size, PHMAS_MAX_ALIGN);

    arena_t* arena = phmas_arena(heap);
    if (arena->magic != PHMAS_MAGIC) {
        arena->last_error = PHMAS_ERROR_POOL_UNINIT;
        return NULL;
    }

    void* result;
    if (size < PHMAS_LARGE_THRESHOLD) {
        result = phmas_slab_alloc(heap, size);
    } else {
        result = phmas_large_alloc(heap, size);
    }
    if (!result) arena->last_error = PHMAS_ERROR_OOM;
    else phmas_sanitizer_alloc(heap, result, size);
    return result;
}

/* ============================================================
 * phmas_free
 * ============================================================ */

/* ============================================================
 * 指针分类: 通过 slab 头部 + 位图验证精确区分 slab vs large
 *
 * 原实现仅检查页首 4 字节 magic，存在假阳性:
 * 当 large chunk 与先前 slab 页面共享 4KB 页时，
 * 页首残留的 SLAB_MAGIC 会导致 large 指针被误判为 slab。
 *
 * 修复: 多级验证 — magic + class_id + 槽号 + 位图位。
 * ============================================================ */
static int phmas_ptr_is_slab(arena_t* arena, void* ptr,
                              phmas_slab_header_t** out_slab,
                              phmas_slab_class_t** out_cls) {
    uint32_t pg = phmas_addr_to_pg(arena, ptr);
    phmas_slab_header_t* slab =
        (phmas_slab_header_t*)phmas_pg_to_addr(arena, pg);

    /* 1. magic 校验 */
    if (slab->magic != PHMAS_SLAB_MAGIC) return 0;

    /* 2. class_id 边界 */
    uint8_t class_id = slab->class_id;
    if (class_id >= arena->num_slab_classes) return 0;
    phmas_slab_class_t* cls = &arena->slab_classes[class_id];

    /* 3. 槽号计算 */
    uintptr_t data_start = (uintptr_t)slab + cls->data_offset;
    uintptr_t p = (uintptr_t)ptr;
    if (p < data_start) return 0;
    uintptr_t offset = p - data_start;
    uint16_t slot = (uint16_t)(offset / cls->slot_size);
    if (slot >= cls->num_slots) return 0;
    if (offset % cls->slot_size != 0) return 0;

    /* 4. 位图验证: 该槽必须已被分配 (位=1) */
    volatile uint32_t* bitmap =
        (volatile uint32_t*)((char*)slab + cls->bitmap_offset);
    uint16_t w = slot / 32;
    uint16_t b = slot % 32;
    if (!(bitmap[w] & (1U << b))) return 0;

    *out_slab = slab;
    *out_cls  = cls;
    return 1;
}

void phmas_free(phmas_t* heap, void* ptr) {
    if (!heap || !ptr) return;

    arena_t* arena = phmas_arena(heap);
    if (arena->magic != PHMAS_MAGIC) return;

    /* API 护城河: mmap 指针不可传入 free */
    if (phmas_ptr_is_mmap(heap, ptr)) return;

    /* F2: 检测 aligned_alloc 指针 → 恢复原始 chunk */
    if (((uintptr_t)ptr & (PHMAS_MAX_ALIGN - 1)) == 0 &&
        phmas_ptr_in_pool(heap, ptr)) {
        uint64_t* pre = (uint64_t*)((char*)ptr - 16);
        if (pre[1] == PHMAS_ALIGNED_MAGIC) {
            phmas_chunk_header_t* orig_ch =
                (phmas_chunk_header_t*)(uintptr_t)pre[0];
            if (phmas_ptr_in_pool(heap, orig_ch) && phmas_chunk_inuse(orig_ch)) {
                ptr = phmas_chunk_to_ptr(orig_ch);
            }
        }
    }

    /* M7 修复: 边界检查防止页号回绕 */
    if (!phmas_ptr_in_pool(heap, ptr)) {
        arena->last_error = PHMAS_ERROR_INVALID_PARAM;
        return;
    }

    /* 精确分类: slab vs large */
    phmas_slab_header_t* slab;
    phmas_slab_class_t* cls;
    if (phmas_ptr_is_slab(arena, ptr, &slab, &cls)) {
        size_t slot_sz = cls->slot_size;
        phmas_slab_free(heap, ptr);
        /* L7: 标记已释放内存 (检测 UAF) */
        phmas_sanitizer_free(heap, ptr, slot_sz);
    } else {
        phmas_chunk_header_t* ch = phmas_ptr_to_chunk(ptr);
        size_t ch_sz = phmas_chunk_size(ch);
        phmas_large_free(heap, ptr);
        phmas_sanitizer_free(heap, ptr, ch_sz - sizeof(phmas_chunk_header_t));
    }
}

/* ============================================================
 * phmas_realloc
 * ============================================================ */

void* phmas_realloc(phmas_t* heap, void* ptr, size_t new_size) {
    if (!heap) return NULL;

    /* realloc(NULL, sz) == malloc(sz) */
    if (!ptr) return phmas_malloc(heap, new_size);

    /* realloc(ptr, 0) == free(ptr) */
    if (new_size == 0) {
        phmas_free(heap, ptr);
        return NULL;
    }

    arena_t* arena = phmas_arena(heap);
    if (arena->magic != PHMAS_MAGIC) return NULL;

    /* API 护城河: 严禁 mmap 指针 */
    if (phmas_ptr_is_mmap(heap, ptr)) return NULL;

    /* M7 修复: 边界检查 */
    if (!phmas_ptr_in_pool(heap, ptr)) {
        arena->last_error = PHMAS_ERROR_INVALID_PARAM;
        return NULL;
    }

    new_size = PHMAS_ALIGN_UP(new_size, PHMAS_MAX_ALIGN);

    /* 精确分类: slab vs large */
    phmas_slab_header_t* slab;
    phmas_slab_class_t* cls;
    void* result;
    if (phmas_ptr_is_slab(arena, ptr, &slab, &cls)) {
        size_t old_sz = cls->slot_size;
        result = phmas_slab_realloc(heap, ptr, new_size);
        if (result && result != ptr) {
            phmas_sanitizer_free(heap, ptr, old_sz);
            phmas_sanitizer_alloc(heap, result, new_size);
        }
        return result;
    } else {
        phmas_chunk_header_t* ch = phmas_ptr_to_chunk(ptr);
        size_t old_sz = phmas_chunk_size(ch) - sizeof(phmas_chunk_header_t);
        result = phmas_large_realloc(heap, ptr, new_size);
        if (result && result != ptr) {
            phmas_sanitizer_free(heap, ptr, old_sz);
            phmas_sanitizer_alloc(heap, result, new_size);
        }
        return result;
    }
}

/* ============================================================
 * phmas_mmap / phmas_munmap / phmas_mremap
 * ============================================================ */

void* phmas_mmap(phmas_t* heap, void* addr, size_t length, int prot, int flags,
                 int fd, int64_t offset) {
    (void)fd; (void)offset;
    if (!heap || length == 0) return NULL;

    arena_t* arena = phmas_arena(heap);
    if (arena->magic != PHMAS_MAGIC) {
        arena->last_error = PHMAS_ERROR_POOL_UNINIT;
        return NULL;
    }

    /* M10 修复: length 溢出检查 */
    if (length > SIZE_MAX - arena->P + 1) {
        arena->last_error = PHMAS_ERROR_INVALID_PARAM;
        return NULL;
    }

    /* F7: MAP_HINT — 尝试指定地址，失败则自动分配 */
    if (addr != NULL && !(flags & PHMAS_MAP_FIXED)) {
        void* result = phmas_mmap_impl(heap, addr, length, prot);
        if (result) return result;
        addr = NULL; /* hint 失败 → 回退自动分配 */
    }

    void* result = phmas_mmap_impl(heap, addr, length, prot);
    if (!result) arena->last_error = PHMAS_ERROR_OOM;
    return result;
}

int phmas_munmap(phmas_t* heap, void* addr, size_t length) {
    if (!heap || !addr || length == 0) return -1;

    arena_t* arena = phmas_arena(heap);
    if (arena->magic != PHMAS_MAGIC) return -1;

    /* L3 修复: 验证 length 页对齐 */
    if ((length & (arena->P - 1)) != 0) {
        arena->last_error = PHMAS_ERROR_INVALID_PARAM;
        return -1;
    }

    return phmas_munmap_impl(heap, addr, length);
}

void* phmas_mremap(phmas_t* heap, void* old_addr, size_t old_len,
                   size_t new_len, int flags) {
    if (!heap || !old_addr || old_len == 0 || new_len == 0) return NULL;

    arena_t* arena = phmas_arena(heap);
    if (arena->magic != PHMAS_MAGIC) return NULL;

    /* M2 修复: 池边界 + mmap 区域验证。
       原代码直接委托 phmas_mremap_impl，伪造的 old_addr 可导致
       phmas_addr_to_pg 下溢产生巨大页号 → 链表遍历读取随机内存。 */
    if (!phmas_ptr_in_pool(heap, old_addr)) {
        arena->last_error = PHMAS_ERROR_INVALID_PARAM;
        return NULL;
    }
    if (!phmas_ptr_is_mmap(heap, old_addr)) {
        arena->last_error = PHMAS_ERROR_INVALID_PARAM;
        return NULL;
    }

    return phmas_mremap_impl(heap, old_addr, old_len, new_len, flags);
}

/* ============================================================
 * 辅助函数
 * ============================================================ */

void phmas_set_oom_callback(phmas_t* heap,
    void (*callback)(phmas_t* heap, size_t remaining_gap, const char* reason)) {
    if (heap) heap->oom_warning_callback = callback;
}

size_t phmas_usable_size(phmas_t* heap, void* ptr) {
    if (!heap || !ptr) return 0;

    arena_t* arena = phmas_arena(heap);
    if (phmas_ptr_is_mmap(heap, ptr)) return 0; /* mmap 无元数据 */

    /* M7 修复: 边界检查 */
    if (!phmas_ptr_in_pool(heap, ptr)) {
        arena->last_error = PHMAS_ERROR_INVALID_PARAM;
        return 0;
    }

    /* 精确分类: slab vs large */
    phmas_slab_header_t* slab;
    phmas_slab_class_t* cls;
    if (phmas_ptr_is_slab(arena, ptr, &slab, &cls)) {
        return cls->slot_size;
    } else {
        return phmas_large_usable_size(heap, ptr);
    }
}

void phmas_stats(phmas_t* heap, phmas_stats_t* out) {
    if (!heap || !out) return;
    arena_t* arena = phmas_arena(heap);

    uintptr_t mt = atomic_load(&arena->malloc_top);
    uintptr_t mb = atomic_load(&arena->mmap_bottom);

    out->pool_size      = heap->pool_size;
    out->malloc_used     = mt - (uintptr_t)heap->pool_base;
    out->mmap_used       = ((uintptr_t)heap->pool_base + heap->pool_size) - mb;
    out->free_gap        = (mt < mb) ? (mb - mt) : 0;
    out->steal_failures  = atomic_load(&arena->steal_failures);
}

/* ============================================================
 * L6 修复: 错误报告机制
 * ============================================================ */

int phmas_get_last_error(phmas_t* heap) {
    if (!heap) return PHMAS_ERROR_INVALID_PARAM;
    arena_t* arena = phmas_arena(heap);
    return arena->last_error;
}
