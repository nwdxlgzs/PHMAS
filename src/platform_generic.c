/* ============================================================
 * PHMAS — 通用平台实现 (fallback)
 * 用于非 Linux/macOS/Windows 的未知平台。
 * 使用标准 C malloc/free 作为底层内存分配。
 * ============================================================ */

#include "platform.h"

#if defined(PHMAS_PLATFORM_GENERIC)

#include <stdlib.h>
#include <string.h>

static void* gen_alloc(size_t size) {
    return malloc(size); /* 与其他平台一致: 不零填充 */
}

static void gen_dealloc(void* ptr, size_t size) {
    (void)size;
    free(ptr);
}

static int gen_commit(void* addr, size_t size) {
    (void)addr; (void)size;
    return 0;
}

/* M11 修复: generic 平台无法真正 decommit/protect/dont_need。
   返回 -1 显式告知调用方操作不支持，而非静默假装成功。
   commit 保持返回 0 (malloc 内存始终可用)。 */
static int gen_decommit(void* addr, size_t size) {
    (void)addr; (void)size;
    return -1; /* 不支持物理解绑 */
}

static int gen_protect(void* addr, size_t size, int prot) {
    (void)addr; (void)size; (void)prot;
    return -1; /* 不支持内存保护 */
}

static int gen_dont_need(void* addr, size_t size) {
    (void)addr; (void)size;
    return -1; /* 不支持 page advice */
}

static phmas_platform_ops_t gen_ops = {
    .alloc      = gen_alloc,
    .dealloc    = gen_dealloc,
    .commit     = gen_commit,
    .decommit   = gen_decommit,
    .protect    = gen_protect,
    .dont_need  = gen_dont_need,
};

const phmas_platform_ops_t* phmas_platform_detect(void) {
    return &gen_ops;
}

#endif /* PHMAS_PLATFORM_GENERIC */
