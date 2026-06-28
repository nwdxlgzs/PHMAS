#ifndef PHMAS_CONFIG_H
#define PHMAS_CONFIG_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ============================================================
 * PHMAS — 编译期常量与宏
 * ============================================================ */

/* ---- 对齐 ---- */
#define PHMAS_MAX_ALIGN         16
#define PHMAS_ALIGN_MASK        (PHMAS_MAX_ALIGN - 1)

/* ---- 基础页 ---- */
#define PHMAS_PAGE_SHIFT        12
#define PHMAS_PAGE_SIZE         ((size_t)1 << PHMAS_PAGE_SHIFT)
#define PHMAS_PAGE_MASK         (PHMAS_PAGE_SIZE - 1)

/* ---- 大页 ---- */
#define PHMAS_HUGEPAGE_SHIFT    21
#define PHMAS_HUGEPAGE_SIZE     ((size_t)1 << PHMAS_HUGEPAGE_SHIFT)   /* 2MB */
#define PHMAS_HUGEPAGE_THRESHOLD (PHMAS_HUGEPAGE_SIZE)

/* ---- 魔数 ---- */
#define PHMAS_MAGIC  0x53414D4850205048ULL  /* "PHMAS HP" LE */

/* ---- Slab 页魔数 ---- */
#define PHMAS_SLAB_MAGIC  0x42414C53U  /* "SLAB" */

/* ---- 渗透失败阈值 ---- */
#define PHMAS_STEAL_FAILURE_THRESHOLD  16

/* ---- 渗透重试 (K2: Windows 上调高以缩小竞态窗口) ---- */
#if defined(_WIN32) || defined(_WIN64)
  #define PHMAS_STEAL_RETRY_SPINS  64
#else
  #define PHMAS_STEAL_RETRY_SPINS  8
#endif

/* ---- Mmap TLSF 混合分级 ---- */
/* 小页数精确桶: 1..255 页 */
#define PHMAS_MMAP_EXACT_BINS   255
/* 大页数指数桶 (高位取对数) */
#define PHMAS_MMAP_EXP_BINS     32
#define PHMAS_MMAP_TOTAL_BINS   (PHMAS_MMAP_EXACT_BINS + PHMAS_MMAP_EXP_BINS)

/* ---- Mmap 空闲节点大小 ---- */
#define PHMAS_MMAP_FREE_NODE_SIZE  16

/* ---- Slab ---- */
/* M4: sizeof(phmas_slab_header_t) 实际为 24B (x86-64 GCC),
   但保留 32B 以简化对齐——bitmap 始终在 32B 偏移处开始。
   32B 值确保即使结构体字段调整也不会导致 class 重算偏差。 */
#define PHMAS_SLAB_HEADER_SIZE  32
#define PHMAS_SLAB_MAX_CLASSES  64
/* M7 修复: Slab 快速路径最大扫描 partial 页数。
   超过此数仍无空闲槽则分配新页，避免 O(n) 线性退化。 */
#define PHMAS_SLAB_FAST_SCAN_MAX  32
/* 超过此阈值的分配走 Large 路径 */
#define PHMAS_LARGE_THRESHOLD   (PHMAS_PAGE_SIZE / 2)

/* ---- Large bins ---- */
#define PHMAS_LARGE_BIN_COUNT   32

/* ---- Chunk 标志位 ---- */
#define PHMAS_CHUNK_INUSE       0x1U
#define PHMAS_CHUNK_PREV_INUSE  0x2U
#define PHMAS_CHUNK_MMAPPED     0x4U
#define PHMAS_CHUNK_FLAG_MASK   0xFU
#define PHMAS_CHUNK_SIZE_MASK   (~((uint64_t)PHMAS_CHUNK_FLAG_MASK))

/* ---- Mmap 保护标志（内部简化版） ---- */
#define PHMAS_PROT_NONE  0
#define PHMAS_PROT_READ  1
#define PHMAS_PROT_WRITE 2
#define PHMAS_PROT_RW    (PHMAS_PROT_READ | PHMAS_PROT_WRITE)

/* ---- Mremap 标志 ---- */
#define PHMAS_MREMAP_MAYMOVE  1

/* ---- Mmap 标志 (F7) ---- */
#define PHMAS_MAP_FIXED  1   /* 固定地址分配，不可用时返回 NULL */
#define PHMAS_MAP_HINT   0   /* 地址仅作提示，不可用时自动分配 (默认) */

/* ---- 宏工具 ---- */
#define PHMAS_ALIGN_UP(x, a)   (((x) + ((a) - 1)) & ~((a) - 1))
#define PHMAS_ALIGN_DOWN(x, a) ((x) & ~((a) - 1))
#define PHMAS_MIN(a, b)        ((a) < (b) ? (a) : (b))
#define PHMAS_MAX(a, b)        ((a) > (b) ? (a) : (b))

/* ---- Slab 页尾哨兵: 防止 large coalesce 误将 slab 页当作 chunk 合并 ---- */
#define PHMAS_SLAB_END_MAGIC  0x42414C535F444E45ULL  /* "END_SLAB" LE */

/* ---- NULL 页号哨兵 ---- */
#define PHMAS_PG_NULL  0U

/* ---- 错误码 (L6 修复, 移至公共头文件供测试引用) ---- */
#define PHMAS_ERROR_NONE              0
#define PHMAS_ERROR_OOM               1
#define PHMAS_ERROR_INVALID_PARAM     2
#define PHMAS_ERROR_POOL_UNINIT       3
#define PHMAS_ERROR_STEAL_DEADLOCK    4

/* ---- 跨平台 CPU yield (ARM64/macOS 兼容) ----
   C4 修复: MSVC x64 不支持内联汇编，改用 _mm_pause / __yield 内建函数 */
#if defined(_MSC_VER)
  #include <intrin.h>
  #if defined(_M_X64) || defined(_M_IX86)
    #define PHMAS_CPU_YIELD()  _mm_pause()
  #elif defined(_M_ARM64) || defined(_M_ARM)
    #define PHMAS_CPU_YIELD()  __yield()
  #else
    #define PHMAS_CPU_YIELD()  /* no-op on unknown MSVC arch */
  #endif
#elif defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
  #define PHMAS_CPU_YIELD()  __asm__ volatile("pause" ::: "memory")
#elif defined(__aarch64__) || defined(_M_ARM64) || defined(__arm__) || defined(_M_ARM)
  #define PHMAS_CPU_YIELD()  __asm__ volatile("yield" ::: "memory")
#else
  #define PHMAS_CPU_YIELD()  /* no-op on unknown architectures */
#endif

#endif /* PHMAS_CONFIG_H */
