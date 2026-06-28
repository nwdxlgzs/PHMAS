/* ============================================================
 * PHMAS — Valgrind / ASAN 集成 (L7: 实验性)
 *
 * 池内存是用户提供的，Valgrind/ASAN 不会自动将其识别为堆。
 * 本文件提供条件编译宏，在分配/释放时通知 sanitizer 工具。
 *
 * 启用方式:
 *   -D PHMAS_USE_VALGRIND   → Valgrind MEMPOOL 标注
 *   -D PHMAS_USE_ASAN       → ASAN Poison/Unpoison 标注
 *
 * 注意: 实验性功能，性能影响约 3-5%。
 * ============================================================ */

#ifndef PHMAS_SANITIZER_H
#define PHMAS_SANITIZER_H

#include "phmas_config.h"

/* ============================================================
 * Valgrind 集成 (memcheck.h)
 * ============================================================ */
#if defined(PHMAS_USE_VALGRIND)
  #include <valgrind/memcheck.h>
  #include <valgrind/valgrind.h>

  /* 每个 phmas 实例注册一个 Valgrind mempool */
  #define PHMAS_VG_MEMPOOL_CREATE(heap, name) \
      VALGRIND_CREATE_MEMPOOL((heap)->pool_base, 0, 1)

  #define PHMAS_VG_MEMPOOL_DESTROY(heap) \
      VALGRIND_DESTROY_MEMPOOL((heap)->pool_base)

  #define PHMAS_VG_MEMPOOL_ALLOC(heap, addr, size) \
      VALGRIND_MEMPOOL_ALLOC((heap)->pool_base, (addr), (size))

  #define PHMAS_VG_MEMPOOL_FREE(heap, addr) \
      VALGRIND_MEMPOOL_FREE((heap)->pool_base, (addr))

  #define PHMAS_VG_MEMPOOL_TRIM(heap, addr, size) \
      VALGRIND_MEMPOOL_TRIM((heap)->pool_base, (addr), (size))

  /* 将池内存标记为不可寻址 (decommit 后) */
  #define PHMAS_VG_MAKE_NOACCESS(addr, size) \
      VALGRIND_MAKE_MEM_NOACCESS((addr), (size))

  /* 将池内存标记为可寻址但未定义 (commit 后) */
  #define PHMAS_VG_MAKE_UNDEFINED(addr, size) \
      VALGRIND_MAKE_MEM_UNDEFINED((addr), (size))

  /* 将池内存标记为已定义 (用户分配后) */
  #define PHMAS_VG_MAKE_DEFINED(addr, size) \
      VALGRIND_MAKE_MEM_DEFINED((addr), (size))

#else
  #define PHMAS_VG_MEMPOOL_CREATE(heap, name)      do {} while(0)
  #define PHMAS_VG_MEMPOOL_DESTROY(heap)            do {} while(0)
  #define PHMAS_VG_MEMPOOL_ALLOC(heap, addr, size)  do {} while(0)
  #define PHMAS_VG_MEMPOOL_FREE(heap, addr)         do {} while(0)
  #define PHMAS_VG_MEMPOOL_TRIM(heap, addr, size)   do {} while(0)
  #define PHMAS_VG_MAKE_NOACCESS(addr, size)        do {} while(0)
  #define PHMAS_VG_MAKE_UNDEFINED(addr, size)       do {} while(0)
  #define PHMAS_VG_MAKE_DEFINED(addr, size)         do {} while(0)
#endif

/* ============================================================
 * ASAN 集成 (asan_interface.h)
 * ============================================================ */
#if defined(PHMAS_USE_ASAN)
  #if defined(__has_feature)
    #if __has_feature(address_sanitizer)
      #define PHMAS_ASAN_ACTIVE 1
    #endif
  #elif defined(__SANITIZE_ADDRESS__)
    #define PHMAS_ASAN_ACTIVE 1
  #endif

  #if PHMAS_ASAN_ACTIVE
    /* GCC/Clang 内置 ASAN 接口 */
    void __asan_poison_memory_region(void const volatile* addr, size_t size);
    void __asan_unpoison_memory_region(void const volatile* addr, size_t size);

    #define PHMAS_ASAN_POISON(addr, size) \
        __asan_poison_memory_region((void const volatile*)(addr), (size))

    #define PHMAS_ASAN_UNPOISON(addr, size) \
        __asan_unpoison_memory_region((void const volatile*)(addr), (size))

    /* 标记用户已分配区域为可访问 */
    #define PHMAS_ASAN_MARK_ALLOC(addr, size) \
        __asan_unpoison_memory_region((void const volatile*)(addr), (size))

    /* 标记已释放区域为不可访问 (检测 UAF) */
    #define PHMAS_ASAN_MARK_FREE(addr, size) \
        __asan_poison_memory_region((void const volatile*)(addr), (size))

  #else
    #define PHMAS_ASAN_POISON(addr, size)      do {} while(0)
    #define PHMAS_ASAN_UNPOISON(addr, size)     do {} while(0)
    #define PHMAS_ASAN_MARK_ALLOC(addr, size)   do {} while(0)
    #define PHMAS_ASAN_MARK_FREE(addr, size)    do {} while(0)
  #endif
#else
  #define PHMAS_ASAN_POISON(addr, size)      do {} while(0)
  #define PHMAS_ASAN_UNPOISON(addr, size)     do {} while(0)
  #define PHMAS_ASAN_MARK_ALLOC(addr, size)   do {} while(0)
  #define PHMAS_ASAN_MARK_FREE(addr, size)    do {} while(0)
#endif

/* ============================================================
 * 统一标注入口
 *
 * 在 phmas_malloc / phmas_free 等核心路径中插入。
 * 编译时零开销（若未启用 sanitizer 则宏为空）。
 * ============================================================ */

/* 分配时: 通知 Valgrind + ASAN 该区域可访问 */
static inline void phmas_sanitizer_alloc(phmas_t* heap, void* addr, size_t size) {
    (void)heap; (void)addr; (void)size;
    PHMAS_VG_MEMPOOL_ALLOC(heap, addr, size);
    PHMAS_ASAN_MARK_ALLOC(addr, size);
}

/* 释放时: 通知 Valgrind + ASAN 该区域不可访问 */
static inline void phmas_sanitizer_free(phmas_t* heap, void* addr, size_t size) {
    (void)heap; (void)addr; (void)size;
    PHMAS_VG_MEMPOOL_FREE(heap, addr);
    PHMAS_ASAN_MARK_FREE(addr, size);
}

#endif /* PHMAS_SANITIZER_H */
