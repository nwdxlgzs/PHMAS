/* ============================================================
 * PHMAS — Mmap 子系统
 *
 * 负责页对齐内存的分配(mmap)、释放(munmap)与重映射(mremap)。
 * - TLSF 混合分级 O(1) 查找
 * - 大页感知 (>=2MB 分配使用 hugepage_P)
 * - 防御性切割保护渗透气阀
 * - 地址升序双向链表 + 物理合并消除碎片
 * - 物理页真解绑 (decommit)
 * ============================================================ */

#include "internals.h"
#include <string.h>
#include <stdatomic.h>

/* ---- 前向声明 ---- */
static uint32_t phmas_mmap_tlsf_index(arena_t* arena, uint32_t npages);
static void     phmas_mmap_coalesce(arena_t* arena, uint32_t pg);
static int      phmas_is_huge_request(arena_t* arena, uint32_t npages);
/* 以下函数被 steal.c 跨文件调用，故非 static */
void     phmas_mmap_bin_insert(arena_t* arena, uint32_t pg);
void     phmas_mmap_bin_remove(arena_t* arena, uint32_t pg);
void     phmas_mmap_addr_list_insert(arena_t* arena, uint32_t pg);
void     phmas_mmap_addr_list_remove(arena_t* arena, uint32_t pg);

/* ============================================================
 * TLSF 索引计算
 *
 * 桶 0..254: 精确匹配 1..255 页
 * 桶 255..286: 指数分级 256页以上
 *   fl = 最高有效位，sl = 次高位
 *   桶号 = EXACT_BINS + fl * N + sl (简化: 直接用高位分组)
 * ============================================================ */

static uint32_t phmas_mmap_tlsf_index(arena_t* arena, uint32_t npages) {
    (void)arena;
    if (npages == 0) return 0;
    if (npages <= PHMAS_MMAP_EXACT_BINS) {
        return npages; /* 1-based: 1→1, 255→255 */
    }

    /* 指数桶: 取 npages 的二进制位数 */
    /* fl = floor(log2(npages)) */
    uint32_t fl = 0;
    uint32_t v = npages;
    while (v >>= 1) fl++;

    /* sl = (npages >> (fl - 2)) & 3  (取 fl 之下的 2 bit) */
    /* 实际上简化: fl 对应组，所以偏移 = fl - 8 (因为 256 = 2^8) */
    /* 指数桶从 fl=8(256页) 开始 */
    if (fl < 8) fl = 8; /* 不应该走到这里 */

    uint32_t exp_idx = fl - 8; /* 0..31 */
    if (exp_idx >= PHMAS_MMAP_EXP_BINS) {
        exp_idx = PHMAS_MMAP_EXP_BINS - 1;
    }
    return PHMAS_MMAP_EXACT_BINS + exp_idx;
}

/* ============================================================
 * 大页判定
 * ============================================================ */

static int phmas_is_huge_request(arena_t* arena, uint32_t npages) {
    size_t bytes = (size_t)npages * arena->P;
    return bytes >= arena->hugepage_threshold;
}

/* ============================================================
 * M9 修复: 带返回值检查的 PLATFORM_COMMIT 封装
 *
 * 原 8 处 PLATFORM_COMMIT 调用全部丢弃返回值。
 * 封装为内联函数，失败时返回 NULL / -1。
 * ============================================================ */
static inline int phmas_do_commit(arena_t* arena, void* addr, size_t size) {
    int rc = PLATFORM_COMMIT(addr, size);
    if (rc != 0) {
        /* commit 失败: 系统提交限制耗尽或地址无效 */
        arena->last_error = PHMAS_ERROR_OOM;
        return -1;
    }
    return 0;
}

/* ============================================================
 * Bin 操作 (TLSF 大小桶，单链表)
 * ============================================================ */

void phmas_mmap_bin_insert(arena_t* arena, uint32_t pg) {
    phmas_mmap_free_node_t* node = phmas_mmap_node(arena, pg);
    uint32_t bin = phmas_mmap_tlsf_index(arena, node->npages);
    node->bin_next = arena->mmap_size_bins[bin];
    arena->mmap_size_bins[bin] = pg;
}

void phmas_mmap_bin_remove(arena_t* arena, uint32_t pg) {
    phmas_mmap_free_node_t* node = phmas_mmap_node(arena, pg);
    uint32_t bin = phmas_mmap_tlsf_index(arena, node->npages);

    uint32_t* link = &arena->mmap_size_bins[bin];
    while (*link != PHMAS_PG_NULL) {
        if (*link == pg) {
            *link = node->bin_next;
            node->bin_next = PHMAS_PG_NULL;
            return;
        }
        link = &(phmas_mmap_node(arena, *link)->bin_next);
    }
}

/* ============================================================
 * 地址升序双向链表操作
 * ============================================================ */

void phmas_mmap_addr_list_insert(arena_t* arena, uint32_t pg) {
    phmas_mmap_free_node_t* node = phmas_mmap_node(arena, pg);
    void* pg_addr = phmas_pg_to_addr(arena, pg);

    /* 空链表 */
    if (arena->mmap_free_head == PHMAS_PG_NULL) {
        arena->mmap_free_head = pg;
        arena->mmap_free_tail = pg;
        node->prev_pg = PHMAS_PG_NULL;
        node->next_pg = PHMAS_PG_NULL;
        return;
    }

    /* 遍历找到插入位置 (地址升序) */
    uint32_t cur = arena->mmap_free_head;
    uint32_t prev = PHMAS_PG_NULL;

    while (cur != PHMAS_PG_NULL) {
        void* cur_addr = phmas_pg_to_addr(arena, cur);
        if (pg_addr < cur_addr) break;
        prev = cur;
        cur = phmas_mmap_node(arena, cur)->next_pg;
    }

    /* 插入在 prev 和 cur 之间 */
    node->prev_pg = prev;
    node->next_pg = cur;

    if (prev != PHMAS_PG_NULL) {
        phmas_mmap_node(arena, prev)->next_pg = pg;
    } else {
        arena->mmap_free_head = pg;
    }

    if (cur != PHMAS_PG_NULL) {
        phmas_mmap_node(arena, cur)->prev_pg = pg;
    } else {
        arena->mmap_free_tail = pg;
    }
}

void phmas_mmap_addr_list_remove(arena_t* arena, uint32_t pg) {
    phmas_mmap_free_node_t* node = phmas_mmap_node(arena, pg);
    uint32_t prev = node->prev_pg;
    uint32_t next = node->next_pg;

    if (prev != PHMAS_PG_NULL) {
        phmas_mmap_node(arena, prev)->next_pg = next;
    } else {
        arena->mmap_free_head = next;
    }

    if (next != PHMAS_PG_NULL) {
        phmas_mmap_node(arena, next)->prev_pg = prev;
    } else {
        arena->mmap_free_tail = prev;
    }
}

/* ============================================================
 * M3 修复: 物理合并 (coalesce) —— 迭代版，消除递归栈溢出风险
 *
 * 合并与 pg 地址相邻的前驱/后继空闲块。
 * 调用者需持有 mmap_lock。
 *
 * 原递归实现 (M3/M13) 在极端碎片化场景会导致栈溢出。
 * 改为迭代循环: 后向合并用 continue，前向合并用 prev 重入。
 * ============================================================ */

static void phmas_mmap_coalesce(arena_t* arena, uint32_t pg) {
    uint32_t cur_pg = pg;

    /* 外层循环: 处理前向合并后的连锁反应 */
    while (1) {
        phmas_mmap_free_node_t* node = phmas_mmap_node(arena, cur_pg);
        int merged = 0;

        /* 尝试与后继合并 */
        uint32_t next = node->next_pg;
        if (next != PHMAS_PG_NULL) {
            void* pg_end = (char*)phmas_pg_to_addr(arena, cur_pg)
                           + (uintptr_t)node->npages * arena->P;
            void* next_start = phmas_pg_to_addr(arena, next);
            if (pg_end == next_start) {
                phmas_mmap_free_node_t* nnode = phmas_mmap_node(arena, next);
                phmas_mmap_bin_remove(arena, cur_pg);
                phmas_mmap_bin_remove(arena, next);
                phmas_mmap_addr_list_remove(arena, next);
                node->npages += nnode->npages;
                phmas_mmap_bin_insert(arena, cur_pg);
                merged = 1;
                /* 继续尝试与新的后继合并 (迭代替代递归) */
                continue;
            }
        }

        /* 尝试与前驱合并 */
        uint32_t prev = node->prev_pg;
        if (prev != PHMAS_PG_NULL) {
            phmas_mmap_free_node_t* pnode = phmas_mmap_node(arena, prev);
            void* prev_end = (char*)phmas_pg_to_addr(arena, prev)
                             + (uintptr_t)pnode->npages * arena->P;
            void* pg_start = phmas_pg_to_addr(arena, cur_pg);
            if (prev_end == pg_start) {
                /* 前驱吸收当前 */
                phmas_mmap_bin_remove(arena, prev);
                phmas_mmap_bin_remove(arena, cur_pg);
                phmas_mmap_addr_list_remove(arena, cur_pg);
                pnode->npages += node->npages;
                phmas_mmap_bin_insert(arena, prev);
                /* 以前驱为新的当前节点，重新尝试合并 */
                cur_pg = prev;
                merged = 1;
                continue;
            }
        }

        if (!merged) break; /* 无法继续合并 */
    }
}

/* ============================================================
 * 在 TLSF 桶中查找满足 npages 的空闲块 (First-Fit)
 * ============================================================ */

static uint32_t phmas_mmap_find_fit(arena_t* arena, uint32_t npages) {
    uint32_t start_bin = phmas_mmap_tlsf_index(arena, npages);

    /* 从精确匹配桶开始向上搜索 */
    for (uint32_t bin = start_bin; bin < PHMAS_MMAP_TOTAL_BINS; bin++) {
        uint32_t pg = arena->mmap_size_bins[bin];
        while (pg != PHMAS_PG_NULL) {
            phmas_mmap_free_node_t* node = phmas_mmap_node(arena, pg);
            if (node->npages >= npages) {
                return pg;
            }
            pg = node->bin_next;
        }
    }
    return PHMAS_PG_NULL;
}

/* ============================================================
 * phmas_mmap_impl —— 核心分配逻辑
 * ============================================================ */

void* phmas_mmap_impl(phmas_t* heap, void* addr, size_t length, int prot) {
    arena_t* arena = phmas_arena(heap);

    /* 计算所需页数 (常规页粒度) */
    size_t P = arena->P;
    uint32_t npages = (uint32_t)((length + P - 1) / P);
    if (npages == 0) npages = 1;

    /* alloc_npages: 用于与空闲块元数据交互，始终是常规页数 */
    uint32_t alloc_npages = npages;

    /* 大页感知: 调整粒度 (仅影响水位线推低和实际提交大小) */
    int huge = 0;
    if (phmas_is_huge_request(arena, npages)) {
        huge = 1;
        P = arena->hugepage_P;
        npages = (uint32_t)((length + P - 1) / P);
        /* alloc_npages 保持常规页数，供 TLSF 搜索和切割使用 */
    }

    phmas_lock_acquire(&arena->mmap_lock);

    /* ================================================================
     * 固定地址分配 (addr != NULL)
     * ================================================================ */
    if (addr != NULL) {
        /* 校验: 页对齐 */
        if (((uintptr_t)addr & (arena->P - 1)) != 0) {
            phmas_lock_release(&arena->mmap_lock);
            return NULL;
        }
        /* 校验: 在池内 */
        uintptr_t pool_end = (uintptr_t)heap->pool_base + heap->pool_size;
        if ((uintptr_t)addr < (uintptr_t)heap->pool_base ||
            (uintptr_t)addr + length > pool_end) {
            phmas_lock_release(&arena->mmap_lock);
            return NULL;
        }
        /* 校验: 不在 malloc 侧 (不低于 malloc_top) */
        if ((uintptr_t)addr < atomic_load(&arena->malloc_top)) {
            phmas_lock_release(&arena->mmap_lock);
            return NULL;
        }

        uint32_t req_pg = phmas_addr_to_pg(arena, addr);
        uint32_t req_end_pg = phmas_addr_to_pg(arena,
            (void*)((uintptr_t)addr + length - 1));

        /* 遍历地址链表，查找包含请求范围的空闲块 */
        uint32_t cur = arena->mmap_free_head;
        while (cur != PHMAS_PG_NULL) {
            phmas_mmap_free_node_t* node = phmas_mmap_node(arena, cur);
            uint32_t node_end_pg = cur + node->npages - 1;

            if (req_pg >= cur && req_end_pg <= node_end_pg) {
                /* 空闲块包含请求范围 */
                phmas_mmap_bin_remove(arena, cur);
                phmas_mmap_addr_list_remove(arena, cur);

                /* 切割: 请求范围之前的部分 */
                if (req_pg > cur) {
                    uint32_t left_pg = cur;
                    uint32_t left_npages = req_pg - cur;
                    phmas_mmap_free_node_t* left = phmas_mmap_node(arena, left_pg);
                    left->npages = left_npages;
                    left->prev_pg = PHMAS_PG_NULL;
                    left->next_pg = PHMAS_PG_NULL;
                    left->bin_next = PHMAS_PG_NULL;
                    phmas_mmap_addr_list_insert(arena, left_pg);
                    phmas_mmap_bin_insert(arena, left_pg);
                }

                /* 切割: 请求范围之后的部分 */
                if (req_end_pg < node_end_pg) {
                    uint32_t right_pg = req_end_pg + 1;
                    uint32_t right_npages = node_end_pg - req_end_pg;
                    /* 右剩余块首页可能被 decommit——先 commit 再写节点 */
                    if (phmas_do_commit(arena, phmas_pg_to_addr(arena, right_pg), arena->P) != 0) {
                        phmas_lock_release(&arena->mmap_lock);
                        return NULL;
                    }
                    phmas_mmap_free_node_t* right = phmas_mmap_node(arena, right_pg);
                    right->npages = right_npages;
                    right->prev_pg = PHMAS_PG_NULL;
                    right->next_pg = PHMAS_PG_NULL;
                    right->bin_next = PHMAS_PG_NULL;
                    phmas_mmap_addr_list_insert(arena, right_pg);
                    phmas_mmap_bin_insert(arena, right_pg);
                }

                phmas_lock_release(&arena->mmap_lock);
                /* M9: 检查 commit 返回值 */
                if (phmas_do_commit(arena, addr, length) != 0) return NULL;
                /* H4 修复: 应用 prot 参数 */
                PLATFORM_PROTECT(addr, length, prot);
                return addr;
            }
            cur = node->next_pg;
        }

        /* 请求范围不在任何空闲块内。
           尝试从弹性区间 (malloc_top ~ mmap_bottom) 分配。 */
        uintptr_t req_end_addr = (uintptr_t)addr + length;
        uintptr_t old_mb = atomic_load(&arena->mmap_bottom);
        uintptr_t mt = atomic_load(&arena->malloc_top);

        if ((uintptr_t)addr >= mt && req_end_addr <= old_mb) {
            /* 范围在弹性区间内: CAS 推低 mmap_bottom */
            uintptr_t new_mb = (uintptr_t)addr;
            uintptr_t expected = old_mb;
            if (atomic_compare_exchange_strong(&arena->mmap_bottom,
                                                &expected, new_mb)) {
                /* M10 修复: CAS 成功后重新验证 malloc_top。
                   CAS 前仅持有 mmap_lock，malloc 线程可能在窗口内
                   推进 malloc_top 越过 addr → 双重分配。
                   post-CAS 重读 malloc_top，若已越过 addr 则回退。 */
                uintptr_t post_mt = atomic_load(&arena->malloc_top);
                if ((uintptr_t)addr < post_mt) {
                    /* malloc 侧已侵占此地址: 回退 mmap_bottom */
                    atomic_store(&arena->mmap_bottom, old_mb);
                    phmas_lock_release(&arena->mmap_lock);
                    return NULL;
                }
                /* H1 修复: 检查 CAS 成功后是否有尾部空隙
                   (addr+length 到 old_mb 之间)，若有则构造空闲节点 */
                uintptr_t tail_start = req_end_addr;
                if (tail_start < old_mb) {
                    uint32_t tail_pg = phmas_addr_to_pg(arena, (void*)tail_start);
                    uint32_t tail_npages = (uint32_t)((old_mb - tail_start) / arena->P);
                    if (tail_npages > 0) {
                        /* commit 尾部首页以便写入节点。
                           M1 修复: commit 失败时回退 mmap_bottom 到 old_mb，
                           避免尾部空隙永久泄漏。 */
                        if (phmas_do_commit(arena, (void*)tail_start, arena->P) == 0) {
                            phmas_mmap_free_node_t* tail_node =
                                phmas_mmap_node(arena, tail_pg);
                            tail_node->npages   = tail_npages;
                            tail_node->prev_pg  = PHMAS_PG_NULL;
                            tail_node->next_pg  = PHMAS_PG_NULL;
                            tail_node->bin_next = PHMAS_PG_NULL;
                            phmas_mmap_addr_list_insert(arena, tail_pg);
                            phmas_mmap_bin_insert(arena, tail_pg);
                        } else {
                            /* commit 失败: 回退水位线，避免空隙泄漏 */
                            atomic_store(&arena->mmap_bottom, old_mb);
                            phmas_lock_release(&arena->mmap_lock);
                            return NULL;
                        }
                    }
                }

                phmas_lock_release(&arena->mmap_lock);
                /* M9: 检查 commit 返回值 */
                if (phmas_do_commit(arena, addr, length) != 0) return NULL;
                /* H4 修复: 应用 prot 参数 */
                PLATFORM_PROTECT(addr, length, prot);
                return addr;
            }
            /* CAS 失败: 可能被其他线程抢占 */
        }

        phmas_lock_release(&arena->mmap_lock);
        return NULL;
    }

    /* ================================================================
     * 自动分配 (addr == NULL): 原逻辑
     * ================================================================ */

    /* 1. 尝试在空闲链表中查找 (始终用常规页数) */
    uint32_t best_pg = phmas_mmap_find_fit(arena, alloc_npages);

    if (best_pg != PHMAS_PG_NULL) {
        phmas_mmap_free_node_t* node = phmas_mmap_node(arena, best_pg);

        phmas_mmap_bin_remove(arena, best_pg);

        uint32_t user_pg;
        if (node->npages == alloc_npages) {
            /* 精确命中: 整块分配 */
            phmas_mmap_addr_list_remove(arena, best_pg);
            user_pg = best_pg;
        } else if (huge) {
            /* 防御性切割-大块推高: 高地址分给用户，低地址保留 */
            user_pg = best_pg + node->npages - alloc_npages;
            node->npages -= alloc_npages;
            phmas_mmap_bin_insert(arena, best_pg); /* best_pg 仍是空闲节点 */
        } else {
            /* 小块留底: 低地址分给用户，高地址保留 */
            user_pg = best_pg;
            uint32_t remain_pg = best_pg + alloc_npages;
            uint32_t remain_npages = node->npages - alloc_npages;

            /* C3 修复: commit 失败时恢复 best_pg 到 bin 再返回。
               原代码直接 return NULL → best_pg 已从 size bin 移除
               但仍在地址链表中 → 永久孤儿 (可被遍历但不可被分配)。 */
            if (phmas_do_commit(arena, phmas_pg_to_addr(arena, remain_pg), arena->P) != 0) {
                phmas_mmap_bin_insert(arena, best_pg);  /* 恢复 */
                phmas_lock_release(&arena->mmap_lock);
                return NULL;
            }

            /* 构造剩余空闲节点 */
            phmas_mmap_free_node_t* rem = phmas_mmap_node(arena, remain_pg);
            rem->npages  = remain_npages;
            rem->prev_pg = node->prev_pg;
            rem->next_pg = node->next_pg;
            rem->bin_next = PHMAS_PG_NULL;

            /* 替换地址链表中的节点 */
            if (node->prev_pg != PHMAS_PG_NULL) {
                phmas_mmap_node(arena, node->prev_pg)->next_pg = remain_pg;
            } else {
                arena->mmap_free_head = remain_pg;
            }
            if (node->next_pg != PHMAS_PG_NULL) {
                phmas_mmap_node(arena, node->next_pg)->prev_pg = remain_pg;
            } else {
                arena->mmap_free_tail = remain_pg;
            }
            phmas_mmap_bin_insert(arena, remain_pg);
        }

        phmas_lock_release(&arena->mmap_lock);

        void* result = phmas_pg_to_addr(arena, user_pg);

        /* 物理页提交（确保可读写） */
        if (phmas_do_commit(arena, result, (size_t)alloc_npages * arena->P) != 0)
            return NULL;

        /* H4 修复: 应用 prot 参数 */
        PLATFORM_PROTECT(result, (size_t)alloc_npages * arena->P, prot);
        return result;
    }

    /* 2. 无空闲块: 推低水位线
       C2: for(;;) 每次循环头重载水位线
       K2: post-CAS 验证黄金不变式，若打破则撤销并 steal
       H4 修复: 添加无符号回绕守卫 */
    uintptr_t old_bottom, new_bottom;
    for (;;) {
        old_bottom = atomic_load(&arena->mmap_bottom);
        /* H4: 防止 old_bottom < npages*P 导致无符号回绕 */
        if ((uintptr_t)npages * P > old_bottom) {
            phmas_lock_release(&arena->mmap_lock);
            if (!phmas_steal_try(heap, npages * P)) return NULL;
            phmas_lock_acquire(&arena->mmap_lock);
            continue;
        }
        new_bottom = old_bottom - (uintptr_t)npages * P;
        uintptr_t mt = atomic_load(&arena->malloc_top);

        if (new_bottom < mt + (uintptr_t)arena->P) {
            phmas_lock_release(&arena->mmap_lock);
            if (!phmas_steal_try(heap, npages * P)) {
                /* K2: 兄弟线程可能已完成 steal */
                uintptr_t cmt = atomic_load(&arena->malloc_top);
                uintptr_t cmb = atomic_load(&arena->mmap_bottom);
                if (cmb - cmt < npages * P + arena->P) return NULL;
            }
            phmas_lock_acquire(&arena->mmap_lock);
            continue;
        }
        if (atomic_compare_exchange_weak(&arena->mmap_bottom,
                                          &old_bottom, new_bottom)) {
            /* K2: post-CAS 不变式检查 */
            if (new_bottom < atomic_load(&arena->malloc_top) + arena->P) {
                atomic_store(&arena->mmap_bottom, old_bottom);
                phmas_lock_release(&arena->mmap_lock);
                if (!phmas_steal_try(heap, npages * P)) return NULL;
                phmas_lock_acquire(&arena->mmap_lock);
                continue;
            }
            break;
        }
    }

    phmas_lock_release(&arena->mmap_lock);

    void* result = (void*)new_bottom;
    if (phmas_do_commit(arena, result, (size_t)npages * P) != 0) return NULL;

    /* H4 修复: 应用 prot 参数 */
    PLATFORM_PROTECT(result, (size_t)npages * P, prot);
    return result;
}

/* ============================================================
 * phmas_munmap_impl —— 释放与合并
 * ============================================================ */

int phmas_munmap_impl(phmas_t* heap, void* addr, size_t length) {
    arena_t* arena = phmas_arena(heap);

    size_t P = arena->P;
    uint32_t npages = (uint32_t)((length + P - 1) / P);
    if (npages == 0) return -1;

    /* 确保 addr 页对齐 */
    if (((uintptr_t)addr & (P - 1)) != 0) return -1;

    /* 确保在 mmap 区 */
    if (!phmas_ptr_is_mmap(heap, addr)) return -1;

    phmas_lock_acquire(&arena->mmap_lock);

    uint32_t pg = phmas_addr_to_pg(arena, addr);

    /* H4 修复: 先 commit 首页再写空闲节点元数据。
       用户可能已通过 phmas_mmap_decommit_range 主动 decommit 首页。
       直接写 16B 节点 → access violation。 */
    if (phmas_do_commit(arena, addr, P) != 0) {
        phmas_lock_release(&arena->mmap_lock);
        return -1;
    }

    /* 构建空闲节点 (必须在 decommit 之前写入，因为节点元数据驻留在首页) */
    phmas_mmap_free_node_t* node = phmas_mmap_node(arena, pg);
    node->npages   = npages;
    node->prev_pg  = PHMAS_PG_NULL;
    node->next_pg  = PHMAS_PG_NULL;
    node->bin_next = PHMAS_PG_NULL;

    /* 插入链表 */
    phmas_mmap_addr_list_insert(arena, pg);
    phmas_mmap_bin_insert(arena, pg);

    /* 尝试合并相邻空闲块 */
    phmas_mmap_coalesce(arena, pg);

    /* 检查水位线提升 */
    /* 如果 head 节点紧贴 mmap_bottom，尝试提升 */
    uint32_t head_pg = arena->mmap_free_head;
    if (head_pg != PHMAS_PG_NULL) {
        void* head_addr = phmas_pg_to_addr(arena, head_pg);
        uintptr_t mb = atomic_load(&arena->mmap_bottom);
        if ((uintptr_t)head_addr == mb) {
            /* 这个空闲块紧贴边界，可提升水位线 */
            phmas_mmap_free_node_t* hnode = phmas_mmap_node(arena, head_pg);
            uintptr_t new_bottom = mb + (uintptr_t)hnode->npages * P;
            atomic_store(&arena->mmap_bottom, new_bottom);

            /* 删除该节点 */
            phmas_mmap_bin_remove(arena, head_pg);
            phmas_mmap_addr_list_remove(arena, head_pg);

            /* M5 修复: 边界提升后重置 steal 失败计数，
               告知渗透协议边界已有改善。 */
            phmas_steal_reset_failures(arena);
        }
    }

    /* C6: 物理页真解绑 —— 必须在锁内完成。
       锁外 decommit 与并发 free list 遍历形成竞态 → MEM_DECOMMIT 下 AV。
       首页含 mmap_free_node_t 元数据节点 (保持 committed)。
       第二页可能在切割时成为新剩余块的首页 (保持 committed)。
       第三页及之后可安全 decommit。
       M2 修复: coalesce 后重读 node->npages (可能已与邻居合并)。
       M10 修复: npages >= 2 时 decommit 第二页起 (原 >2 跳过了 2 页块的 decommit，
       导致单页分配/释放循环中物理页无法回收)。 */
    {
        phmas_mmap_free_node_t* node = phmas_mmap_node(arena, pg);
        uint32_t actual_npages = node->npages;
        if (actual_npages >= 2) {
            void* decommit_start = (char*)addr + 2 * P;
            size_t decommit_len = (size_t)(actual_npages - 2) * P;
            if (decommit_len > 0) {
                PLATFORM_DECOMMIT(decommit_start, decommit_len);
            }
        }
    }

    phmas_lock_release(&arena->mmap_lock);
    return 0;
}

/* ============================================================
 * phmas_mremap_impl —— 重映射
 * ============================================================ */

void* phmas_mremap_impl(phmas_t* heap, void* old_addr, size_t old_len,
                        size_t new_len, int flags) {
    arena_t* arena = phmas_arena(heap);

    if (new_len == old_len) return old_addr;

    size_t P = arena->P;
    uint32_t old_npages = (uint32_t)((old_len + P - 1) / P);
    uint32_t new_npages = (uint32_t)((new_len + P - 1) / P);

    if (new_npages <= old_npages) {
        /* 缩小: 释放尾部页 */
        uint32_t excess = old_npages - new_npages;
        void* excess_addr = (char*)old_addr + (uintptr_t)new_npages * P;
        phmas_munmap_impl(heap, excess_addr, (size_t)excess * P);
        return old_addr;
    }

    /* 扩大: 尝试原地扩展 */
    uint32_t pg = phmas_addr_to_pg(arena, old_addr);
    uint32_t next_pg = pg + old_npages;

    phmas_lock_acquire(&arena->mmap_lock);

    /* 检查紧邻的高地址是否空闲 */
    int can_extend = 0;
    uint32_t cur = arena->mmap_free_head;
    while (cur != PHMAS_PG_NULL) {
        if (cur == next_pg) {
            phmas_mmap_free_node_t* nxt = phmas_mmap_node(arena, cur);
            if (nxt->npages >= (new_npages - old_npages)) {
                can_extend = 1;
                uint32_t need_npages = new_npages - old_npages;

                /* C4 修复: 先 commit 剩余块首页，再操作链表。
                   原代码先 bin_remove + addr_list_remove 后 commit，
                   commit 失败时 cur 已从双链表摘除但未归还 → 整块泄漏。 */
                if (nxt->npages > need_npages) {
                    uint32_t remain_pg = cur + need_npages;
                    if (phmas_do_commit(arena, phmas_pg_to_addr(arena, remain_pg), arena->P) != 0) {
                        phmas_lock_release(&arena->mmap_lock);
                        return NULL;
                    }
                }

                /* 消耗这个空闲块 */
                phmas_mmap_bin_remove(arena, cur);
                if (nxt->npages == need_npages) {
                    phmas_mmap_addr_list_remove(arena, cur);
                } else {
                    /* 切割: cur 已从 bin 移除，勿重新插入。
                       仅插入剩余块 rem。 */
                    uint32_t remain_pg = cur + need_npages;
                    uint32_t remain_npages = nxt->npages - need_npages;
                    phmas_mmap_addr_list_remove(arena, cur);
                    phmas_mmap_free_node_t* rem = phmas_mmap_node(arena, remain_pg);
                    rem->npages = remain_npages;
                    rem->prev_pg = PHMAS_PG_NULL;
                    rem->next_pg = PHMAS_PG_NULL;
                    rem->bin_next = PHMAS_PG_NULL;
                    phmas_mmap_addr_list_insert(arena, remain_pg);
                    phmas_mmap_bin_insert(arena, remain_pg);
                }
            }
            break;
        }
        cur = phmas_mmap_node(arena, cur)->next_pg;
    }

    phmas_lock_release(&arena->mmap_lock);

    if (can_extend) {
        void* ext = (char*)old_addr + (uintptr_t)old_npages * P;
        if (phmas_do_commit(arena, ext, (size_t)(new_npages - old_npages) * P) != 0)
            return NULL;
        return old_addr;
    }

    /* 不可原地扩展 */
    if (!(flags & PHMAS_MREMAP_MAYMOVE)) return NULL;

    /* 分配新区域 + 拷贝 + 释放旧区域 */
    void* new_addr = phmas_mmap_impl(heap, NULL, new_len, PHMAS_PROT_RW);
    if (!new_addr) return NULL;

    memcpy(new_addr, old_addr, old_len);
    phmas_munmap_impl(heap, old_addr, old_len);
    return new_addr;
}

/* ============================================================
 * 物理页真解绑
 *
 * 通过 MADV_DONTNEED / VirtualFree(MEM_DECOMMIT) 释放物理页，
 * 保留虚拟地址映射。这是 PHMAS 相比传统 malloc 的独特能力。
 * ============================================================ */

void phmas_mmap_decommit_range(phmas_t* heap, void* addr, size_t length) {
    arena_t* arena = phmas_arena(heap);
    /* H5 修复: 使用 arena->P 而非硬编码 PHMAS_PAGE_SIZE(4096)。
       若 pool 使用非 4KB 页大小，decommit 边界计算错误 → 错误页被操作。 */
    size_t P = arena->P;
    uintptr_t start = phmas_align_down((uintptr_t)addr, P);
    uintptr_t end   = phmas_align_up((uintptr_t)addr + length, P);
    size_t aligned_len = end - start;
    /* H5/M12 修复: 使用 arena->platform_ops 替代 g_platform_ops */
    PLATFORM_DECOMMIT((void*)start, aligned_len);
}
