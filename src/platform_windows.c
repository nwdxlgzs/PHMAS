/* ============================================================
 * PHMAS — Windows 平台实现
 * ============================================================ */

#include "platform.h"

#if defined(PHMAS_PLATFORM_WINDOWS)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdlib.h>

/* ---- alloc / dealloc ---- */
static void* win_alloc(size_t size) {
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

static void win_dealloc(void* ptr, size_t size) {
    (void)size;
    if (ptr) VirtualFree(ptr, 0, MEM_RELEASE);
}

/* ---- commit ----
   池由 VirtualAlloc(MEM_RESERVE | MEM_COMMIT) 创建。
   若页曾被 MEM_RESET (decommit)，MEM_COMMIT 确保页可安全写入。
   若页已被 MEM_DECOMMIT (未来可能)，MEM_COMMIT 重新提交。
   当前 Windows decommit 使用 MEM_RESET → commit 通常为 no-op。 */
static int win_commit(void* addr, size_t size) {
    void* p = VirtualAlloc(addr, size, MEM_COMMIT, PAGE_READWRITE);
    return (p != NULL) ? 0 : -1;
}

/* ---- decommit: 释放物理页保留虚拟地址 ----
   C6 完整修复: VirtualFree(MEM_DECOMMIT) 真正释放物理页承诺，
   与 Linux MADV_DONTNEED 行为一致。

   安全基础:
   1. Slab 页位图 → phmas_chunk_is_in_slab_page 零内存读取 ✅
   2. phmas_chunk_ensure_accessible → large.c 全部 next/prev/nx/n2/nn
      读取点先 commit 后读 ✅
   3. phmas_prev_chunk / phmas_top_prev_is_free → 读前 commit ✅
   4. phmas_chunk_is_valid → 内置 ensure_accessible ✅
   5. slab 回收页 commit-before-read (C3) ✅ */
static int win_decommit(void* addr, size_t size) {
    return VirtualFree(addr, size, MEM_DECOMMIT) ? 0 : -1;
}

/* ---- protect ---- */
static int win_protect(void* addr, size_t size, int prot) {
    DWORD fl = PAGE_NOACCESS;
    switch (prot) {
        case 0: fl = PAGE_NOACCESS; break;
        case 1: fl = PAGE_READONLY; break;
        case 2: fl = PAGE_READWRITE; break; /* write implies read on Windows */
        case 3: fl = PAGE_READWRITE; break;
        default: fl = PAGE_READWRITE; break;
    }
    DWORD old;
    return VirtualProtect(addr, size, fl, &old) ? 0 : -1;
}

/* ---- dont_need ---- */
static int win_dont_need(void* addr, size_t size) {
    /* MEM_RESET tells OS pages can be discarded; keeps virtual */
    return VirtualAlloc(addr, size, MEM_RESET, PAGE_READWRITE) ? 0 : -1;
}

/* ---- 操作集 ---- */
static phmas_platform_ops_t win_ops = {
    .alloc      = win_alloc,
    .dealloc    = win_dealloc,
    .commit     = win_commit,
    .decommit   = win_decommit,
    .protect    = win_protect,
    .dont_need  = win_dont_need,
};

const phmas_platform_ops_t* phmas_platform_detect(void) {
    return &win_ops;
}

#endif /* PHMAS_PLATFORM_WINDOWS */
