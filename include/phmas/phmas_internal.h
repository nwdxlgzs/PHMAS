#ifndef PHMAS_INTERNAL_H
#define PHMAS_INTERNAL_H

#include "phmas_config.h"
#include <stdatomic.h>
#include "phmas_atomic.h"  /* K2: 覆盖 C11 atomic 为 GCC __atomic_* */

/* ============================================================
 * PHMAS — 内部数据结构定义
 *
 * 所有数据结构居于 pool_base 之内，零外部内存依赖。
 * 内部指针统一使用 32 位页号偏移。
 * ============================================================ */

/* ---- 平台操作集 (定义在 src/platform.h) ---- */
#include "platform.h"

/* ----------------------------------------------------------
 * 自举锁 —— 纯 C11 原子 ticket lock，8 字节，可嵌入 arena
 * ---------------------------------------------------------- */
typedef struct {
    PHMAS_ATOMIC(uint32_t) ticket;
    PHMAS_ATOMIC(uint32_t) serving;
} phmas_lock_t;

/* ----------------------------------------------------------
 * Slab 类描述符（运行时计算，存于 arena）
 * ---------------------------------------------------------- */
typedef struct {
    uint16_t slot_size;       /* 每槽字节数 */
    uint16_t num_slots;       /* 单页可容纳槽数 */
    uint16_t bitmap_words;    /* 位图 uint32_t 字数 */
    uint16_t bitmap_offset;   /* 从 Slab 页头到位图的偏移 */
    uint16_t data_offset;     /* 从 Slab 页头到首槽的偏移 */
    uint8_t  _pad_cls[6];     /* 对齐填充 (L8: 更名以明确语义) */
} phmas_slab_class_t;

/* ----------------------------------------------------------
 * Slab 页头部 (32 字节)
 * 布局: [header 32B][bitmap ...][padding to 16B][slot 0][slot 1]...
 * ---------------------------------------------------------- */
typedef struct {
    uint32_t          magic;       /* PHMAS_SLAB_MAGIC */
    uint32_t          next_slab;   /* 页号偏移 (partial 链表) */
    uint32_t          prev_slab;   /* 页号偏移 */
    uint8_t           class_id;    /* Slab 类索引 */
    uint8_t           _pad;
    PHMAS_ATOMIC(uint16_t)  num_free;    /* 原子空闲槽计数 */
    uint16_t          num_slots;   /* 总槽数 */
    uint16_t          bitmap_words;/* 位图字数 */
    uint16_t          data_offset; /* 数据区偏移 */
} phmas_slab_header_t;

/* ----------------------------------------------------------
 * Large 块头部 (16 字节, H1 修复: 补齐至 16B 保证用户指针 16B 对齐)
 *
 * 布局: [size_and_flags:8B][_pad_to_16:8B]
 * 分配后用户指针 = ch + 16 (16B 对齐满足 API 契约 PHMAS_MAX_ALIGN=16)
 * 空闲时 bin 链表指针位于 ch+16 (next) 和 ch+20 (prev),
 * 复用用户数据区前 8B (与旧 8B header 行为一致)
 * ---------------------------------------------------------- */
typedef struct {
    uint64_t size_and_flags;  /* 高 60bit=size(16B对齐), 低 4bit=flags */
    uint64_t _pad_to_16;      /* H1: 确保 sizeof=16, 用户指针 16B 对齐 */
} phmas_chunk_header_t;

/* ----------------------------------------------------------
 * Mmap 空闲节点 (16 字节)，自嵌于空闲页块首页首部
 * ---------------------------------------------------------- */
typedef struct {
    uint32_t npages;    /* 连续空闲页数 */
    uint32_t prev_pg;   /* 地址升序前驱 (页号) */
    uint32_t next_pg;   /* 地址升序后继 (页号) */
    uint32_t bin_next;  /* 同大小桶内单链 (页号) */
} phmas_mmap_free_node_t;

/* ----------------------------------------------------------
 * Arena 全局控制块
 * 置于 M_start 处，包含实例全部全局状态
 * ---------------------------------------------------------- */
typedef struct {
    /* ---- 基础元数据 ---- */
    uint64_t magic;
    size_t   P;                    /* 基础页大小 (默认 4KB) */
    size_t   L;                    /* 内存池总长度 */
    size_t   hugepage_threshold;   /* 大页触发阈值 */
    size_t   hugepage_P;           /* 大页粒度 (2MB) */
    uint32_t meta_pages;           /* C6: 元数据页数 (arena+bitmap), 数据区起始页偏移 */
    uint32_t total_data_pages;     /* C6: 数据区总页数 */
    uint8_t* slab_bitmap;          /* C6: slab 页位图 (1=slab页, 0=非slab)，存于arena页之后 */

    /* ---- 原子水位线 ---- */
    PHMAS_ATOMIC(uintptr_t) malloc_top;    /* Malloc 已占用最高地址，单调递增 */
    PHMAS_ATOMIC(uintptr_t) mmap_bottom;   /* Mmap 已占用最低地址，分配递减/渗透递增 */

    /* ---- 渗透协议 ---- */
    PHMAS_ATOMIC(bool)     steal_in_progress;
    PHMAS_ATOMIC(uint32_t) steal_failures;

    /* ---- 平台操作集 (每实例独立; H5/M12 修复: 替代全局 g_platform_ops) ---- */
    const phmas_platform_ops_t* platform_ops;

    /* ---- 最后错误码 (L6 修复; H8: _Atomic 消除多线程 data race) ---- */
    PHMAS_ATOMIC(int) last_error;

    /* ---- 锁 ----
       全局锁获取顺序 (严防死锁):
         slab_locks[class_id] → malloc_lock → mmap_lock
       持多个 slab_lock 时按 class_id 升序获取。
       需要同时持 malloc_lock + mmap_lock 时，必须先获取 malloc_lock，
       再获取 mmap_lock (参见 steal.c、large.c:phmas_top_extend)。 */
    phmas_lock_t slab_locks   [PHMAS_SLAB_MAX_CLASSES];
    phmas_lock_t malloc_lock;
    phmas_lock_t mmap_lock;

    /* ---- Slab 部分满链表头 (页号) ---- */
    uint32_t slab_partial[PHMAS_SLAB_MAX_CLASSES];

    /* ---- K1: Slab 空闲页回收链表头 (页号) ---- */
    uint32_t slab_free_pages[PHMAS_SLAB_MAX_CLASSES];

    /* ---- Large bins 头 (字节偏移, 非页号! M10: uint32_t 限制池≤4GB) ---- */
    uint32_t large_bins[PHMAS_LARGE_BIN_COUNT];

    /* ---- Mmap 空闲链表 (地址升序双向) ---- */
    uint32_t mmap_free_head;   /* 最低地址空闲块 (页号) */
    uint32_t mmap_free_tail;   /* 最高地址空闲块 (页号) */

    /* ---- Mmap TLSF 混合分级桶 (页号) ---- */
    uint32_t mmap_size_bins[PHMAS_MMAP_TOTAL_BINS];

    /* ---- Slab 类表 ---- */
    uint8_t          num_slab_classes;
    uint8_t          _pad_arena[3];
    phmas_slab_class_t slab_classes[PHMAS_SLAB_MAX_CLASSES];

    /* arena_t 本身占据 pool_base 起始若干字节。
       总计约 3KB，可容纳于单个 4KB 页内。 */
} arena_t;

/* 编译期断言 arena 不超一页 */
_Static_assert(sizeof(arena_t) <= PHMAS_PAGE_SIZE,
               "arena_t must fit within one page (4KB)");

/* ----------------------------------------------------------
 * 平台代理接口 (声明)
 * ---------------------------------------------------------- */
struct phmas_os_proxy;

/* ----------------------------------------------------------
 * phmas_t 完整定义
 * ---------------------------------------------------------- */
typedef struct phmas_heap {
    void*       pool_base;
    size_t      pool_size;
    int         _owned;     /* phmas_create 分配标记: 1=需free, 0=外部分配 */

    /* 实例级 API 函数指针 (初始化时绑定) */
    void*       (*malloc_fn)(struct phmas_heap* heap, size_t size);
    void*       (*realloc_fn)(struct phmas_heap* heap, void* ptr, size_t size);
    void        (*free_fn)(struct phmas_heap* heap, void* ptr);
    void*       (*mmap_fn)(struct phmas_heap* heap, void* addr, size_t length,
                           int prot, int flags, int fd, int64_t offset);
    void*       (*mremap_fn)(struct phmas_heap* heap, void* old_addr,
                             size_t old_len, size_t new_len, int flags);
    int         (*munmap_fn)(struct phmas_heap* heap, void* addr, size_t length);

    /* 业务层兜底回调 */
    void        (*oom_warning_callback)(struct phmas_heap* heap,
                                        size_t remaining_gap, const char* reason);

    /* 底层平台 API 代理
       (H5: 保留结构供未来扩展；当前平台操作通过 arena->platform_ops) */
    struct phmas_os_proxy {
        void*       (*_malloc)(size_t size);
        void*       (*_realloc)(void* ptr, size_t size);
        void        (*_free)(void* ptr);
        void*       (*_mmap)(void* addr, size_t length, int prot, int flags,
                             int fd, int64_t offset);
        void*       (*_mremap)(void* old_addr, size_t old_len, size_t new_len,
                               int flags);
        int         (*_munmap)(void* addr, size_t length);
        int         (*_madvise)(void* addr, size_t length, int advice);
        int         (*_mprotect)(void* addr, size_t len, int prot);
        void*       (*_VirtualAlloc)(void* lpAddr, size_t dwSize,
                                     uint32_t flAllocType, uint32_t flProtect);
        void*       (*_VirtualReAlloc)(void* lpAddr, size_t dwSize, uint32_t flType);
        int         (*_VirtualFree)(void* lpAddr, size_t dwSize, uint32_t dwFreeType);
        int         (*_VirtualProtect)(void* lpAddr, size_t dwSize,
                                       uint32_t flNewProtect, uint32_t* lpOldProtect);
        int         (*_VirtualLock)(void* lpAddr, size_t dwSize);
        int         (*_VirtualQuery)(const void* lpAddr, void* pInfo, size_t dwLen);
    } os_proxy;
} phmas_t;

/* ============================================================
 * 内部工具函数 (内联)
 * ============================================================ */

/* ---- 锁操作 ---- */
static inline void phmas_lock_init(phmas_lock_t* lk) {
    atomic_init(&lk->ticket, 0);
    atomic_init(&lk->serving, 0);
}

static inline void phmas_lock_acquire(phmas_lock_t* lk) {
    uint32_t my = atomic_fetch_add(&lk->ticket, 1);
    while (atomic_load(&lk->serving) != my) {
        PHMAS_CPU_YIELD();
    }
    atomic_thread_fence(memory_order_acquire);
}

static inline int phmas_lock_try_acquire(phmas_lock_t* lk) {
    uint32_t s = atomic_load(&lk->serving);
    uint32_t expected = s;
    if (atomic_compare_exchange_strong(&lk->ticket, &expected, s + 1)) {
        atomic_thread_fence(memory_order_acquire);
        return 1;
    }
    return 0;
}

static inline void phmas_lock_release(phmas_lock_t* lk) {
    atomic_thread_fence(memory_order_release);
    atomic_fetch_add(&lk->serving, 1);
}

/* ---- arena 定位 ---- */
static inline arena_t* phmas_arena(phmas_t* heap) {
    return (arena_t*)heap->pool_base;
}

/* ---- 数据区起始地址 (跳过元数据页) ---- */
static inline uintptr_t phmas_data_start(arena_t* arena) {
    return (uintptr_t)arena + (uintptr_t)arena->meta_pages * arena->P;
}

/* ---- C6: Slab 页位图操作 (位图存于 arena 页之后，永不被 decommit)。
   位图使用 0-based 索引，data_pg 为 1-based 页号。 ---- */
static inline void phmas_arena_slab_mark(arena_t* arena, uint32_t data_pg) {
    if (data_pg > 0 && data_pg <= arena->total_data_pages) {
        uint32_t idx = data_pg - 1; /* 转为 0-based */
        arena->slab_bitmap[idx / 8] |= (uint8_t)(1 << (idx % 8));
    }
}
static inline void phmas_arena_slab_unmark(arena_t* arena, uint32_t data_pg) {
    if (data_pg > 0 && data_pg <= arena->total_data_pages) {
        uint32_t idx = data_pg - 1;
        arena->slab_bitmap[idx / 8] &= (uint8_t)(~(1 << (idx % 8)));
    }
}
static inline int phmas_arena_slab_isset(arena_t* arena, uint32_t data_pg) {
    if (data_pg == 0 || data_pg > arena->total_data_pages) return 0;
    uint32_t idx = data_pg - 1;
    return (arena->slab_bitmap[idx / 8] & (uint8_t)(1 << (idx % 8))) != 0;
}

/* ---- 页号 ↔ 地址转换 (C6: 页号从 1 开始, PG_NULL=0) ---- */
static inline void* phmas_pg_to_addr(arena_t* arena, uint32_t pg) {
    if (pg == PHMAS_PG_NULL) return NULL;
    /* pg 为 1-based 数据页号，转为绝对地址需加回 meta_pages-1 */
    return (char*)arena + ((uintptr_t)(pg + arena->meta_pages - 1) * arena->P);
}

static inline uint32_t phmas_addr_to_pg(arena_t* arena, void* addr) {
    uintptr_t off = (uintptr_t)addr - (uintptr_t)arena;
    uint32_t raw = (uint32_t)(off / arena->P);
    if (raw < arena->meta_pages) return PHMAS_PG_NULL;
    return raw - arena->meta_pages + 1; /* 1-based */
}

/* ---- 对齐 ---- */
static inline uintptr_t phmas_align_up(uintptr_t x, size_t a) {
    return (x + (a - 1)) & ~(a - 1);
}

static inline uintptr_t phmas_align_down(uintptr_t x, size_t a) {
    return x & ~(a - 1);
}

/* ---- Chunk 操作 ---- */
/* C6: 确保 chunk 所在页可安全访问 (Windows MEM_DECOMMIT 兼容)。
   已提交页上 VirtualAlloc(MEM_COMMIT) 为 no-op; Linux 始终 no-op。
   在 coalesce/bin/split 路径中，next/prev chunk 可能落在 decommitted
   slab 页上 → 先 commit 再读 size_and_flags → decommitted 页零填充
   → size=0 → phmas_chunk_is_valid 拒绝 → 安全跳过。 */
static inline void phmas_chunk_ensure_accessible(arena_t* arena, phmas_chunk_header_t* ch) {
    uintptr_t pg = phmas_align_down((uintptr_t)ch, arena->P);
    if (arena->platform_ops && arena->platform_ops->commit) {
        arena->platform_ops->commit((void*)pg, arena->P);
    }
}

static inline uint64_t phmas_chunk_size(phmas_chunk_header_t* ch) {
    return ch->size_and_flags & PHMAS_CHUNK_SIZE_MASK;
}

static inline uint8_t phmas_chunk_flags(phmas_chunk_header_t* ch) {
    return (uint8_t)(ch->size_and_flags & PHMAS_CHUNK_FLAG_MASK);
}

static inline void phmas_chunk_set(phmas_chunk_header_t* ch, uint64_t size, uint8_t flags) {
    ch->size_and_flags = (size & PHMAS_CHUNK_SIZE_MASK) | (flags & PHMAS_CHUNK_FLAG_MASK);
}

static inline int phmas_chunk_inuse(phmas_chunk_header_t* ch) {
    return (ch->size_and_flags & PHMAS_CHUNK_INUSE) != 0;
}

static inline int phmas_chunk_prev_inuse(phmas_chunk_header_t* ch) {
    return (ch->size_and_flags & PHMAS_CHUNK_PREV_INUSE) != 0;
}

/* ---- 从用户指针获取 chunk 头 ---- */
static inline phmas_chunk_header_t* phmas_ptr_to_chunk(void* ptr) {
    return (phmas_chunk_header_t*)((char*)ptr - sizeof(phmas_chunk_header_t));
}

static inline void* phmas_chunk_to_ptr(phmas_chunk_header_t* ch) {
    return (char*)ch + sizeof(phmas_chunk_header_t);
}

/* ---- 下一个/上一个 chunk ---- */
static inline phmas_chunk_header_t* phmas_next_chunk(phmas_chunk_header_t* ch) {
    return (phmas_chunk_header_t*)((char*)ch + phmas_chunk_size(ch));
}

/* 前向声明: phmas_prev_chunk 需要调用 phmas_chunk_is_in_slab_page */
static inline int phmas_chunk_is_in_slab_page(arena_t* arena, phmas_chunk_header_t* ch);

/* H2+H3+C6 修复: 添加 arena 参数，修复绕回检查，内联 slab 页验证。
   前驱合并前的全部防御集中于此函数，调用方无需单独验证。
   C6: ch-8 所在页可能已 decommit → 先 commit 再读取 tail_size。 */
static inline phmas_chunk_header_t* phmas_prev_chunk(arena_t* arena, phmas_chunk_header_t* ch) {
    if (phmas_chunk_prev_inuse(ch)) return NULL;

    /* C6: 确保 ch-8 所在页可访问 (可能为 decommitted slab 页) */
    uintptr_t tail_page = phmas_align_down((uintptr_t)ch - sizeof(uint64_t), arena->P);
    if (arena->platform_ops && arena->platform_ops->commit) {
        arena->platform_ops->commit((void*)tail_page, arena->P);
    }

    uint64_t* tail_size = (uint64_t*)((char*)ch - sizeof(uint64_t));
    uint64_t prev_size = *tail_size;
    /* K3: 哨兵检测 */
    if (prev_size == PHMAS_SLAB_END_MAGIC) return NULL;
    /* 校验: prev_size 合法范围 */
    if (prev_size == 0 || prev_size < PHMAS_LARGE_THRESHOLD + sizeof(phmas_chunk_header_t))
        return NULL;
    /* H2 修复: 正确比较 prev_size 与 arena 相对偏移，而非与绝对地址比较 */
    uintptr_t offset_in_pool = (uintptr_t)ch - (uintptr_t)arena;
    if (prev_size > offset_in_pool) return NULL;
    phmas_chunk_header_t* prev = (phmas_chunk_header_t*)((char*)ch - prev_size);
    /* 验证在池内 */
    if ((uintptr_t)prev < (uintptr_t)arena + arena->P) return NULL;
    /* K3: 验证 prev 不在 slab 页内 */
    if (phmas_chunk_is_in_slab_page(arena, prev)) return NULL;
    return prev;
}

/* K3+C6: 验证地址是否属于 slab 页 (供 coalesce 调用方使用)。
   C6 修复: 用 arena 内位图替代读取目标页 magic。
   位图存于 arena 元数据区 (永不被 decommit)，读取始终安全。
   无论 Windows MEM_DECOMMIT / Linux MADV_DONTNEED 均零开销无 AV 风险。 */
static inline int phmas_chunk_is_in_slab_page(arena_t* arena, phmas_chunk_header_t* ch) {
    uintptr_t ca = (uintptr_t)ch;
    /* 地址必须在数据区内 */
    if (ca < phmas_data_start(arena) || ca >= (uintptr_t)arena + arena->L) return 0;
    uint32_t pg = phmas_addr_to_pg(arena, (void*)phmas_align_down(ca, arena->P));
    if (pg == PHMAS_PG_NULL) return 0;
    return phmas_arena_slab_isset(arena, pg);
}

/* ---- 写入空闲 chunk 尾部 size 副本（用于前向合并） ---- */
static inline void phmas_chunk_write_tail(phmas_chunk_header_t* ch) {
    uint64_t sz = phmas_chunk_size(ch);
    uint64_t* tail = (uint64_t*)((char*)ch + sz - sizeof(uint64_t));
    *tail = sz;
}

/* ---- Mmap 空闲节点访问 (C6: 确保首页可访问) ---- */
static inline phmas_mmap_free_node_t* phmas_mmap_node(arena_t* arena, uint32_t pg) {
    void* addr = phmas_pg_to_addr(arena, pg);
    /* C6: 空闲节点首页可能因 munmap coalesce 后的 decommit 而不可访问。
       先 commit 再返回，已提交页上 MEM_COMMIT 为 no-op。 */
    if (arena->platform_ops && arena->platform_ops->commit) {
        arena->platform_ops->commit(addr, arena->P);
    }
    return (phmas_mmap_free_node_t*)addr;
}

#endif /* PHMAS_INTERNAL_H */
