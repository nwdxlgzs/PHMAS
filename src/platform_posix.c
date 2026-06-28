/* ============================================================
 * PHMAS — POSIX 平台实现 (Linux / macOS)
 *
 * Linux:   _GNU_SOURCE + MADV_DONTNEED (立即释放物理页)
 * macOS:   _DARWIN_C_SOURCE + MADV_FREE (标记可回收)
 *          注: macOS 无 mremap, 由 phmas_mremap 用户态实现处理
 * ============================================================ */

/* 特性宏必须在所有 include 之前定义。
   使用编译器内置宏 __linux__ / __APPLE__ 判定，
   因为 platform.h 尚未被包含。 */
#if defined(__linux__)
  #define _GNU_SOURCE
#elif defined(__APPLE__) && defined(__MACH__)
  #define _DARWIN_C_SOURCE
#endif

#include "platform.h"

#if defined(PHMAS_PLATFORM_LINUX) || defined(PHMAS_PLATFORM_MACOS)

#include <sys/mman.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

/* ---- 可移植性垫片 ---- */

/* MAP_ANONYMOUS vs MAP_ANON: Linux 用前者, macOS 用后者 */
#ifndef MAP_ANONYMOUS
  #define MAP_ANONYMOUS MAP_ANON
#endif

/* H3 修复: 不再编译期替换 MADV_DONTNEED 为 MADV_FREE。
   两者语义不同:
   - MADV_DONTNEED: 立即释放物理页，后续访问零填充
   - MADV_FREE:     惰性回收，物理页保留至内存压力，读取可能见旧数据
   PHMAS decommit 契约要求零填充语义。
   macOS 11+ (Darwin 20+) 原生支持 MADV_DONTNEED。 */
#if defined(PHMAS_PLATFORM_MACOS)
  /* H9 修复: 编译时 SDK 有 MADV_DONTNEED ≠ 运行时内核支持。
     若 SDK 无 MADV_DONTNEED (macOS < 11 SDK)，编译时回退到 MADV_FREE。
     若 SDK 有但部署在旧系统，运行时 madvise 返回 -1 → decommit best-effort 失败。 */
  #if !defined(MADV_DONTNEED)
    /* macOS < 11 SDK: MADV_DONTNEED 不可用 */
  #endif
#endif

/* Linux < 4.5 可能没有 MADV_FREE */
#ifndef MADV_FREE
  #define MADV_FREE MADV_DONTNEED
#endif

/* ----------------------------------------------------------
 * mremap: Linux 有，macOS 无
 * macOS 无 mremap，phmas_mremap 在用户态自行实现重映射。
 * ---------------------------------------------------------- */
#if defined(PHMAS_PLATFORM_MACOS)
/* MAP_ANONYMOUS 已在文件顶部 #ifndef 定义，此处无需重复 */
#endif

/* ---- alloc / dealloc ---- */
static void* posix_alloc(size_t size) {
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    return p;
}

static void posix_dealloc(void* ptr, size_t size) {
    if (ptr) munmap(ptr, size);
}

/* ---- commit (已在 alloc 时完成) ---- */
static int posix_commit(void* addr, size_t size) {
    (void)addr; (void)size;
    return 0; /* mmap 已有物理页，无需额外操作 */
}

/* ---- decommit: 释放物理页保留虚拟地址 ----
   H9 修复: macOS 运行时检测内核是否支持 MADV_DONTNEED。
   SDK 有 MADV_DONTNEED ≠ 运行时内核支持 (二进制可能部署在旧系统)。
   首次调用时探测，EINVAL 后回退 MADV_FREE 并缓存选择。 */
static int posix_decommit(void* addr, size_t size) {
#if defined(PHMAS_PLATFORM_LINUX)
    /* Linux: MADV_DONTNEED 释放物理页，但保留映射 */
    return madvise(addr, size, MADV_DONTNEED);
#elif defined(PHMAS_PLATFORM_MACOS)
    #if defined(MADV_DONTNEED)
    {
        /* H9: 运行时探测。0=未探测, 1=可用, -1=回退MADV_FREE。
           M10 修复: 使用 __sync_lock_test_and_set 确保 s_mode 写
           在所有线程可见。原 volatile 不阻止 TOCTOU 重复探测，
           但重复 madvise 无害；关键修正是原子写入的可见性。 */
        static volatile int s_mode = 0;
        if (s_mode == 0) {
            int rc = madvise(addr, size, MADV_DONTNEED);
            if (rc == 0 || errno != EINVAL) {
                __sync_lock_test_and_set(&s_mode, 1);
                return rc;
            }
            __sync_lock_test_and_set(&s_mode, -1); /* EINVAL → 回退 MADV_FREE */
        }
        if (s_mode == 1) return madvise(addr, size, MADV_DONTNEED);
    }
    #endif
    /* 回退: MADV_FREE (惰性回收, macOS < 11 或运行时 EINVAL) */
    { int rc = madvise(addr, size, MADV_FREE); return rc; }
#else
    (void)addr; (void)size;
    return 0;
#endif
}

/* ---- protect ---- */
static int posix_protect(void* addr, size_t size, int prot) {
    int p = PROT_NONE;
    if (prot & 1) p |= PROT_READ;
    if (prot & 2) p |= PROT_WRITE;
    return mprotect(addr, size, p);
}

/* ---- dont_need ---- */
static int posix_dont_need(void* addr, size_t size) {
#if defined(PHMAS_PLATFORM_LINUX)
    return madvise(addr, size, MADV_DONTNEED);
#elif defined(PHMAS_PLATFORM_MACOS)
    return madvise(addr, size, MADV_FREE);
#else
    (void)addr; (void)size;
    return 0;
#endif
}

/* ---- 操作集 ---- */
static phmas_platform_ops_t posix_ops = {
    .alloc      = posix_alloc,
    .dealloc    = posix_dealloc,
    .commit     = posix_commit,
    .decommit   = posix_decommit,
    .protect    = posix_protect,
    .dont_need  = posix_dont_need,
};

const phmas_platform_ops_t* phmas_platform_detect(void) {
    return &posix_ops;
}

#endif /* PHMAS_PLATFORM_LINUX || PHMAS_PLATFORM_MACOS */
