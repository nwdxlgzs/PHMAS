/* ============================================================
 * PHMAS — 渗透协议 (Steal Protocol)
 *
 * 当 Malloc 与 Mmap 水位线碰撞时，尝试从 Mmap 侧
 * 窃取紧贴边界的空闲块给 Malloc 使用。
 *
 * 核心机制:
 *   1. CAS 抢占 steal_in_progress 防抖标志
 *   2. 严格按序获取 malloc_lock → mmap_lock
 *   3. 检查 mmap_free_head 是否紧贴 mmap_bottom
 *   4. 若畅通: 提升 mmap_bottom，将空闲块转给 malloc
 *   5. 若死锁: 递增失败计数，触发 OOM 回调
 * ============================================================ */

#include "internals.h"
#include <stdatomic.h>

/* ---- L1 修复: 使用配置常量 PHMAS_STEAL_RETRY_SPINS ---- */
#ifndef PHMAS_STEAL_RETRY_SPINS
#define PHMAS_STEAL_RETRY_SPINS 8
#endif

/**
 * phmas_steal_try - 尝试渗透
 * @heap:         堆句柄
 * @needed_bytes: 所需字节数
 * @return:       1=成功获取空间, 0=失败
 *
 * 调用者应先释放自己的锁再调用此函数。
 * 成功后调用者需重新获取自己的锁并重试操作。
 */
int phmas_steal_try(phmas_t* heap, size_t needed_bytes) {
    arena_t* arena = phmas_arena(heap);

    /* ---- 1. CAS 抢占防抖标志 ----
       K2 修复: 竞争失败时检测另一线程是否已提升 mmap_bottom。
       若已提升 → 碰撞已由兄弟线程解决，返回 1 让调用者重试分配。 */
    uintptr_t mb_before = atomic_load(&arena->mmap_bottom);
    int spins = 0;
    bool expected = false;
    while (!atomic_compare_exchange_weak(&arena->steal_in_progress,
                                          &expected, true)) {
        expected = false;
        spins++;
        if (spins >= PHMAS_STEAL_RETRY_SPINS) {
            /* 检查兄弟线程是否已完成 steal */
            uintptr_t mb_now = atomic_load(&arena->mmap_bottom);
            if (mb_now > mb_before) {
                return 1; /* 兄弟线程已提升水位线，碰撞已解除 */
            }
            return 0;    /* 边界确实死锁 */
        }
        PHMAS_CPU_YIELD();
    }

    /* ---- 2. 严格按序获取锁: malloc_lock → mmap_lock ---- */
    phmas_lock_acquire(&arena->malloc_lock);
    phmas_lock_acquire(&arena->mmap_lock);

    /* ---- 3. 检查 mmap 侧最低空闲块是否紧贴边界 ---- */
    uint32_t head_pg = arena->mmap_free_head;
    int stolen = 0;

    if (head_pg != PHMAS_PG_NULL) {
        phmas_mmap_free_node_t* head_node = phmas_mmap_node(arena, head_pg);
        void* head_addr = phmas_pg_to_addr(arena, head_pg);
        uintptr_t mb = atomic_load(&arena->mmap_bottom);

        if ((uintptr_t)head_addr == mb) {
            /* 边界畅通! 空闲块紧贴 mmap_bottom */

            /* 计算可窃取的字节数 (C6 修复: MIN 而非 MAX，精确满足 needed_bytes) */
            size_t avail_bytes = (size_t)head_node->npages * arena->P;
            size_t steal_bytes = PHMAS_MIN(needed_bytes, avail_bytes);
            steal_bytes = PHMAS_ALIGN_UP(steal_bytes, arena->P);

            /* 不能超过空闲块 */
            if (steal_bytes > avail_bytes) {
                steal_bytes = avail_bytes;
            }

            uint32_t steal_npages = (uint32_t)(steal_bytes / arena->P);

            /* 从两个链表中摘除 head 节点 (整块窃取和切割共用) */
            phmas_mmap_bin_remove(arena, head_pg);
            phmas_mmap_addr_list_remove(arena, head_pg);

            if (steal_npages < head_node->npages) {
                /* 切割: 窃取低位部分（紧贴边界），构造剩余空闲节点 */
                uint32_t remain_pg = head_pg + steal_npages;
                uint32_t remain_npages = head_node->npages - steal_npages;

                /* C3 修复: 在写 rem 节点元数据前先 PLATFORM_COMMIT。
                   C2 修复: 检查 commit 返回值。commit 失败时回退为整块窃取
                   (steal_npages = head_node->npages)，避免剩余页访问违规。 */
                if (PLATFORM_COMMIT(phmas_pg_to_addr(arena, remain_pg), arena->P) == 0) {
                    phmas_mmap_free_node_t* rem = phmas_mmap_node(arena, remain_pg);
                    rem->npages   = remain_npages;
                    rem->prev_pg  = PHMAS_PG_NULL;
                    rem->next_pg  = PHMAS_PG_NULL;
                    rem->bin_next = PHMAS_PG_NULL;

                    phmas_mmap_addr_list_insert(arena, remain_pg);
                    phmas_mmap_bin_insert(arena, remain_pg);
                } else {
                    /* commit 失败: 回退为整块窃取。
                       head 节点已从链表摘除，直接提升水位线即可。 */
                    steal_npages = head_node->npages;
                }
            }

            /* 提升水位线 */
            uintptr_t new_bottom = mb + steal_bytes;
            atomic_store(&arena->mmap_bottom, new_bottom);

            /* 重置失败计数 */
            atomic_store(&arena->steal_failures, 0);

            stolen = 1;
        }
    }

    if (!stolen) {
        /* 边界死锁: mmap_bottom 被已分配的"钉子户"堵死 */
        uint32_t failures = atomic_fetch_add(&arena->steal_failures, 1) + 1;

        if (failures >= PHMAS_STEAL_FAILURE_THRESHOLD) {
            /* M1 修复: 设置 STEAL_DEADLOCK 错误码，使 phmas_get_last_error 可区分 OOM */
            atomic_store(&arena->last_error, PHMAS_ERROR_STEAL_DEADLOCK);
            if (heap->oom_warning_callback) {
                uintptr_t mt = atomic_load(&arena->malloc_top);
                uintptr_t mb = atomic_load(&arena->mmap_bottom);
                size_t gap = (mt < mb) ? (mb - mt) : 0;
                heap->oom_warning_callback(heap, gap,
                    "Mmap boundary deadlocked: lowest mmap block is allocated");
            }
        }
    }

    /* ---- 4. M4 修复: 先清除防抖标志，再释放锁。
       原代码先释放锁后清标志，在窗口内另一线程
       看到 steal_in_progress==true → spin 到上限返回 0 → 误报 OOM。 ---- */
    atomic_store(&arena->steal_in_progress, false);

    phmas_lock_release(&arena->mmap_lock);
    phmas_lock_release(&arena->malloc_lock);

    return stolen;
}

/**
 * phmas_steal_reset_failures - 重置失败计数
 *
 * 当 munmap 提升了水位线后调用，表示边界已有改善。
 */
void phmas_steal_reset_failures(arena_t* arena) {
    atomic_store(&arena->steal_failures, 0);
}
