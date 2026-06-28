#ifndef PHMAS_SRC_INTERNALS_H
#define PHMAS_SRC_INTERNALS_H

/* ============================================================
 * PHMAS — 内部模块声明 (跨 .c 文件共享)
 * ============================================================ */

#include "phmas/phmas_internal.h"
#include "phmas/phmas.h"
#include "platform.h"

/* ---- phmas.c (生命周期 + 公有 API + arena/slab 类初始化) ---- */
void  phmas_arena_init(phmas_t* heap, const phmas_platform_ops_t* ops,
                       size_t page_size);
void  phmas_slab_classes_init(arena_t* arena);
int   phmas_get_last_error(phmas_t* heap);

/* ---- mmap.c ---- */
void* phmas_mmap_impl(phmas_t* heap, void* addr, size_t length, int prot);
int   phmas_munmap_impl(phmas_t* heap, void* addr, size_t length);
void* phmas_mremap_impl(phmas_t* heap, void* old_addr, size_t old_len,
                        size_t new_len, int flags);
void  phmas_mmap_decommit_range(phmas_t* heap, void* addr, size_t length);
void  phmas_mmap_bin_insert(arena_t* arena, uint32_t pg);
void  phmas_mmap_bin_remove(arena_t* arena, uint32_t pg);
void  phmas_mmap_addr_list_insert(arena_t* arena, uint32_t pg);
void  phmas_mmap_addr_list_remove(arena_t* arena, uint32_t pg);

/* ---- slab.c ---- */
void* phmas_slab_alloc(phmas_t* heap, size_t size);
void  phmas_slab_free(phmas_t* heap, void* ptr);
void* phmas_slab_realloc(phmas_t* heap, void* ptr, size_t new_size);
size_t phmas_slab_usable_size(phmas_t* heap, void* ptr);

/* ---- large.c ---- */
void* phmas_large_alloc(phmas_t* heap, size_t size);
void  phmas_large_free(phmas_t* heap, void* ptr);
void* phmas_large_realloc(phmas_t* heap, void* ptr, size_t new_size);
size_t phmas_large_usable_size(phmas_t* heap, void* ptr);

/* ---- steal.c ---- */
int   phmas_steal_try(phmas_t* heap, size_t needed_bytes);
void  phmas_steal_reset_failures(arena_t* arena);

/* ---- phmas.c (跨文件可见的工具函数) ---- */
int   phmas_ptr_is_mmap(phmas_t* heap, void* ptr);

/* ---- 错误码 (已移至 phmas_config.h，此处保留注释引用) ---- */
/* PHMAS_ERROR_NONE / OOM / INVALID_PARAM / POOL_UNINIT / STEAL_DEADLOCK */

/* ============================================================
 * 平台页操作快捷方式
 *
 * H5/M12 修复: 使用 arena->platform_ops (每实例独立),
 * 替代全局 g_platform_ops。调用者需有 arena 在作用域内。
 * ============================================================ */
/* M5 修复: platform_ops==NULL 时返回 -1 (失败)，而非 0 (假装成功)。
   仅 PLATFORM_ALLOC 保留 NULL 返回 (分配失败的自然表示)。
   PLATFORM_DEALLOC 静默跳过 (无需报告)。 */
#define PLATFORM_ALLOC(sz)        (arena->platform_ops ? arena->platform_ops->alloc(sz) : NULL)
#define PLATFORM_DEALLOC(p, sz)   do { if (arena->platform_ops) arena->platform_ops->dealloc(p, sz); } while(0)
#define PLATFORM_COMMIT(a, sz)    (arena->platform_ops ? arena->platform_ops->commit(a, sz) : -1)
#define PLATFORM_DECOMMIT(a, sz)  (arena->platform_ops ? arena->platform_ops->decommit(a, sz) : -1)
#define PLATFORM_PROTECT(a, s, p) (arena->platform_ops ? arena->platform_ops->protect(a, s, p) : -1)
#define PLATFORM_DONT_NEED(a, sz) (arena->platform_ops ? arena->platform_ops->dont_need(a, sz) : -1)

#endif /* PHMAS_SRC_INTERNALS_H */
