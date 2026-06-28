/* ============================================================
 * PHMAS — Slab 分配器 (K1 修复版)
 *
 * 负责 < LARGE_THRESHOLD 的小对象分配。
 *
 * K1 修复: 所有 Slab 页访问和 partial 链表遍历均持有
 * 对应类的 slab_lock，彻底消除无锁遍历导致的
 * use-after-decommit 风险。
 *
 * 并发模型:
 *   - 每类独立锁 (64 个)，不同尺寸零竞争
 *   - 持锁区间极短 (位图操作 + 计数更新)
 *   - 分配新页需 steal 时临时释放锁，遵循 1→2→3 层级
 * ============================================================ */

#include "internals.h"
#include <string.h>

/* ---- 前向声明 ---- */
static phmas_slab_class_t* phmas_find_class(arena_t* arena, size_t size);
static uint32_t phmas_slab_alloc_page(arena_t* arena, uint8_t class_id);
static int      phmas_slab_bitmap_find_and_set(volatile uint32_t* bitmap,
                                               uint16_t num_words,
                                               uint16_t* out_slot);
static void     phmas_slab_bitmap_clear(volatile uint32_t* bitmap, uint16_t slot);
static int      phmas_slab_ptr_to_slot(phmas_slab_header_t* slab,
                                       phmas_slab_class_t* cls, void* ptr);

/* ============================================================
 * 查找 Slab 类
 * ============================================================ */

static phmas_slab_class_t* phmas_find_class(arena_t* arena, size_t size) {
    for (int i = 0; i < arena->num_slab_classes; i++) {
        if (arena->slab_classes[i].slot_size >= size) {
            return &arena->slab_classes[i];
        }
    }
    return NULL; /* 超出 Slab 范围，应由 Large 处理 */
}

/* ============================================================
 * 分配 Slab 页
 *
 * 从 Malloc 侧获取一页，构建 Slab 头部。
 * 调用者需持有对应类的 slab_lock。
 * ============================================================ */

static uint32_t phmas_slab_alloc_page(arena_t* arena, uint8_t class_id) {
    phmas_slab_class_t* cls = &arena->slab_classes[class_id];

    /* K1: 优先从回收链表取空闲页 (避免 malloc_top 单调递增) */
    uint32_t recycled_pg = arena->slab_free_pages[class_id];
    if (recycled_pg != PHMAS_PG_NULL) {
        phmas_slab_header_t* rslab =
            (phmas_slab_header_t*)phmas_pg_to_addr(arena, recycled_pg);

        /* C3 修复: 先 commit 再读 next_slab。
           原代码在 commit 前读取 rslab->next_slab —— decommit 后
           (Linux MADV_DONTNEED) 页被清零 → next_slab=0 → 回收链表截断。
           commit 确保页可安全读取后再摘除链表节点。
           若 commit 失败 → 此页不可用，从链表摘除后丢弃。 */
        if (PLATFORM_COMMIT((void*)rslab, arena->P) != 0) {
            /* commit 失败: 此页无法恢复。从链表摘除并继续 (更安全的选择)。
               调用者会走 CAS on malloc_top 路径获取新页。 */
            arena->slab_free_pages[class_id] = PHMAS_PG_NULL;
            arena->last_error = PHMAS_ERROR_OOM;
            return PHMAS_PG_NULL;
        }
        /* commit 成功后安全读取链表指针 */
        arena->slab_free_pages[class_id] = rslab->next_slab;

        memset(rslab, 0, arena->P);

        rslab->magic        = PHMAS_SLAB_MAGIC;
        rslab->class_id     = class_id;
        rslab->num_slots    = cls->num_slots;
        rslab->bitmap_words = cls->bitmap_words;
        rslab->data_offset  = cls->data_offset;
        atomic_init(&rslab->num_free, cls->num_slots);
        rslab->next_slab    = PHMAS_PG_NULL;
        rslab->prev_slab    = PHMAS_PG_NULL;

        /* 页尾哨兵 */
        uint64_t* em = (uint64_t*)((char*)rslab + arena->P - sizeof(uint64_t));
        *em = PHMAS_SLAB_END_MAGIC;

        return recycled_pg;
    }

    /* 回收链表空: 从 malloc 侧 CAS 获取新页 */
    uintptr_t old_top, new_top;
    do {
        old_top = atomic_load(&arena->malloc_top);
        new_top = old_top + arena->P;
        uintptr_t mb = atomic_load(&arena->mmap_bottom);
        if (new_top > mb) return PHMAS_PG_NULL;
    } while (!atomic_compare_exchange_weak(&arena->malloc_top,
                                            &old_top, new_top));

    /* C1+K2: post-CAS invariant check + rollback。
       若 mmap_bottom 被并发降低导致不变式打破，尝试 CAS 回退 malloc_top。
       回退失败 (其他线程已推进) → 页永久泄漏，但在极端并发下极其罕见。 */
    if (new_top > atomic_load(&arena->mmap_bottom)) {
        uintptr_t expected = new_top;
        atomic_compare_exchange_strong(&arena->malloc_top, &expected, old_top);
        return PHMAS_PG_NULL;
    }

    /* 构建 Slab 头部 */
    phmas_slab_header_t* slab = (phmas_slab_header_t*)old_top;
    memset(slab, 0, arena->P);

    slab->magic        = PHMAS_SLAB_MAGIC;
    slab->class_id     = class_id;
    slab->num_slots    = cls->num_slots;
    slab->bitmap_words = cls->bitmap_words;
    slab->data_offset  = cls->data_offset;
    atomic_init(&slab->num_free, cls->num_slots);
    slab->next_slab    = PHMAS_PG_NULL;
    slab->prev_slab    = PHMAS_PG_NULL;

    /* 页尾哨兵 */
    uint64_t* end_marker = (uint64_t*)((char*)slab + arena->P - sizeof(uint64_t));
    *end_marker = PHMAS_SLAB_END_MAGIC;

    uint32_t pg = phmas_addr_to_pg(arena, (void*)old_top);
    /* C6: 标记此页为 slab 页 (后续 coalesce 通过位图识别，无需读 magic) */
    phmas_arena_slab_mark(arena, pg);
    return pg;
}

/* ============================================================
 * C1 修复: phmas_slab_free_page 已移除。
 *
 * LIFO push + magic 清零已移入 phmas_slab_free 持锁区间。
 * 仅 PLATFORM_DECOMMIT 在锁外内联执行 (best-effort, 慢速操作)。
 * ============================================================ */

/* ============================================================
 * 位图操作 —— 查找并设置空闲位 (返回槽号)
 *
 * K1 修复: 调用者持有 slab_lock，无需 CAS。
 * 改用普通位操作，性能更高且无竞争。
 * ============================================================ */

static int phmas_slab_bitmap_find_and_set(volatile uint32_t* bitmap,
                                           uint16_t num_words,
                                           uint16_t* out_slot) {
    for (uint16_t w = 0; w < num_words; w++) {
        uint32_t word = bitmap[w];
        if (word == 0xFFFFFFFF) continue; /* 全满 */

        /* 找最低空闲位 */
        uint32_t inv = ~word;
        uint16_t bit;
#if defined(__GNUC__) || defined(__clang__)
        bit = (uint16_t)__builtin_ctz(inv);
#elif defined(_MSC_VER)
        unsigned long idx;
        _BitScanForward(&idx, inv);
        bit = (uint16_t)idx;
#else
        bit = 0;
        while (bit < 32 && (inv & (1U << bit)) == 0) bit++;
        if (bit >= 32) continue;
#endif

        /* K1: 持锁直接设置，无需 CAS */
        bitmap[w] = word | (1U << bit);
        *out_slot = w * 32 + bit;
        return 1;
    }
    return 0;
}

/* ============================================================
 * 位图清除
 * ============================================================ */

static void phmas_slab_bitmap_clear(volatile uint32_t* bitmap, uint16_t slot) {
    uint16_t w = slot / 32;
    uint16_t b = slot % 32;
    uint32_t mask = ~(1U << b);
    bitmap[w] &= mask;
}

/* ============================================================
 * 从指针计算槽号
 * ============================================================ */

static int phmas_slab_ptr_to_slot(phmas_slab_header_t* slab,
                                   phmas_slab_class_t* cls, void* ptr) {
    uintptr_t data_start = (uintptr_t)slab + cls->data_offset;
    uintptr_t p = (uintptr_t)ptr;
    if (p < data_start) return -1;
    uintptr_t offset = p - data_start;
    uint16_t slot = (uint16_t)(offset / cls->slot_size);
    if (slot >= cls->num_slots) return -1;
    /* 校验对齐 */
    if (offset % cls->slot_size != 0) return -1;
    return (int)slot;
}

/* ============================================================
 * phmas_slab_alloc —— 分配 (K1 修复: 全程持锁)
 *
 * 1. 获取 slab_locks[class_id]
 * 2. 遍历 partial 链表找有空闲槽的页
 * 3. 若找到: 设置位图位 + 递减 num_free + 返回
 * 4. 若未找到: 分配新页 → 插入链表 → 分配
 * 5. 若碰撞需要 steal: 释放锁 → steal → 重获取锁 → 重试
 * ============================================================ */

void* phmas_slab_alloc(phmas_t* heap, size_t size) {
    arena_t* arena = phmas_arena(heap);

    phmas_slab_class_t* cls = phmas_find_class(arena, size);
    if (!cls) {
        return phmas_large_alloc(heap, size);
    }

    uint8_t class_id = (uint8_t)(cls - arena->slab_classes);

    /* K1 修复: 持锁遍历，防止并发 decommit */
    phmas_lock_acquire(&arena->slab_locks[class_id]);

    /* 遍历 partial 链表 (K3: 每步验证页有效性)
       M7 修复: PHMAS_SLAB_FAST_SCAN_MAX 限制扫描页数，防止 O(n) 退化 */
    uint32_t pg = arena->slab_partial[class_id];
    int scan_count = 0;

    while (pg != PHMAS_PG_NULL && scan_count < PHMAS_SLAB_FAST_SCAN_MAX) {
        scan_count++;
        uintptr_t sa = (uintptr_t)phmas_pg_to_addr(arena, pg);
        /* K3 guard: 验证页地址在池范围内 */
        if (sa < phmas_data_start(arena) ||
            sa >= (uintptr_t)arena + arena->L) {
            /* M3 修复: 地址损坏但无法安全 unlink (prev/next 在读不到的内存中)。
               停止遍历——已遍历过的节点链表完整，后续节点不可达，
               但保留它们好过丢弃整条链表。 */
            break;
        }
        phmas_slab_header_t* slab = (phmas_slab_header_t*)sa;
        /* K3 guard: 验证 magic */
        if (slab->magic != PHMAS_SLAB_MAGIC) {
            /* M3: magic 损坏。验证邻居指针有效性后再执行 unlink。
               原代码先修改链表指针 (head/prev->next/next->prev)
               后发现 unsafe → 清空整条链表。改进: 先验证所有邻居，
               通过后再修改，避免半完成 unlink 导致的链表状态不可恢复。 */
            uint32_t next_pg = slab->next_slab;
            uint32_t prev_pg = slab->prev_slab;
            int safe = 1;

            /* 先验证所有邻居地址有效性，不修改任何指针 */
            if (prev_pg != PHMAS_PG_NULL) {
                uintptr_t psa = (uintptr_t)phmas_pg_to_addr(arena, prev_pg);
                if (psa < phmas_data_start(arena) ||
                    psa >= (uintptr_t)arena + arena->L) {
                    safe = 0;
                }
            }
            if (next_pg != PHMAS_PG_NULL && safe) {
                uintptr_t nsa = (uintptr_t)phmas_pg_to_addr(arena, next_pg);
                if (nsa < phmas_data_start(arena) ||
                    nsa >= (uintptr_t)arena + arena->L) {
                    safe = 0;
                }
            }

            if (!safe) {
                /* 邻居地址损坏: 无法安全修复链表。停止遍历。
                   保留已访问节点的完整性，不丢弃整条链表。
                   slab_partial 头可能仍指向损坏节点 → 后续遍历
                   再次检测到此节点并再次 break，直到该节点
                   通过其他路径被摘除 (如作为新页的 next_slab 被覆盖)。 */
                break;
            }

            /* 安全: 执行 unlink */
            if (prev_pg != PHMAS_PG_NULL) {
                phmas_slab_header_t* pslab =
                    (phmas_slab_header_t*)phmas_pg_to_addr(arena, prev_pg);
                pslab->next_slab = next_pg;
            } else {
                arena->slab_partial[class_id] = next_pg;
            }
            if (next_pg != PHMAS_PG_NULL) {
                phmas_slab_header_t* nslab =
                    (phmas_slab_header_t*)phmas_pg_to_addr(arena, next_pg);
                nslab->prev_slab = prev_pg;
            }

            slab->next_slab = PHMAS_PG_NULL;
            slab->prev_slab = PHMAS_PG_NULL;
            pg = next_pg;
            continue;
        }

        uint16_t free_cnt = atomic_load(&slab->num_free);
        if (free_cnt == 0) {
            pg = slab->next_slab;
            continue;
        }

        /* 访问位图 (持锁，安全) */
        volatile uint32_t* bitmap =
            (volatile uint32_t*)((char*)slab + cls->bitmap_offset);

        uint16_t slot;
        if (phmas_slab_bitmap_find_and_set(bitmap, cls->bitmap_words, &slot)) {
            /* 分配成功 */
            uint16_t old_free = atomic_fetch_sub(&slab->num_free, 1);

            /* 如果 page 刚好变满，从 partial 摘除 */
            if (old_free == 1) {
                uint32_t prev = slab->prev_slab;
                uint32_t next = slab->next_slab;
                if (prev != PHMAS_PG_NULL) {
                    phmas_slab_header_t* pslab =
                        (phmas_slab_header_t*)phmas_pg_to_addr(arena, prev);
                    pslab->next_slab = next;
                } else {
                    arena->slab_partial[class_id] = next;
                }
                if (next != PHMAS_PG_NULL) {
                    phmas_slab_header_t* nslab =
                        (phmas_slab_header_t*)phmas_pg_to_addr(arena, next);
                    nslab->prev_slab = prev;
                }
                /* H2: 摘除后清零，确保后续能重新加入 */
                slab->next_slab = PHMAS_PG_NULL;
                slab->prev_slab = PHMAS_PG_NULL;
            }

            phmas_lock_release(&arena->slab_locks[class_id]);

            /* 计算槽地址 */
            uintptr_t addr = (uintptr_t)slab + cls->data_offset
                             + (uintptr_t)slot * cls->slot_size;
            return (void*)addr;
        }
        /* 位图满 (并发 free 后又并发 alloc 清的槽已被占) */
        pg = slab->next_slab;
    }

    /* 无空闲槽: 分配新页 */
    uint32_t new_pg = phmas_slab_alloc_page(arena, class_id);
    if (new_pg == PHMAS_PG_NULL) {
        /* 碰撞: 释放锁 → steal → 重获取 (遵循锁层级 1→2→3) */
        phmas_lock_release(&arena->slab_locks[class_id]);
        if (!phmas_steal_try(heap, arena->P)) {
            return NULL; /* OOM */
        }
        phmas_lock_acquire(&arena->slab_locks[class_id]);
        /* 重试: 可能其他线程在 steal 期间释放了槽位
           M3 修复: 损坏节点仅 unlink，不摧毁整条链表 */
        pg = arena->slab_partial[class_id];
        while (pg != PHMAS_PG_NULL) {
            uintptr_t sa2 = (uintptr_t)phmas_pg_to_addr(arena, pg);
            if (sa2 < phmas_data_start(arena) ||
                sa2 >= (uintptr_t)arena + arena->L) {
                pg = PHMAS_PG_NULL; /* 无法安全读取 next_slab，停止遍历 */
                continue;
            }
            phmas_slab_header_t* slab = (phmas_slab_header_t*)sa2;
            if (slab->magic != PHMAS_SLAB_MAGIC) {
                /* M3: 摘除此节点。先验证邻居指针有效性再 unlink，
                   防止损坏的 pg 值导致写入任意内存 → 连锁损坏。 */
                uint32_t npg = slab->next_slab;
                uint32_t ppg = slab->prev_slab;
                int safe = 1;

                if (ppg != PHMAS_PG_NULL) {
                    uintptr_t psa = (uintptr_t)phmas_pg_to_addr(arena, ppg);
                    if (psa < phmas_data_start(arena) ||
                        psa >= (uintptr_t)arena + arena->L) {
                        safe = 0;
                    }
                }
                if (npg != PHMAS_PG_NULL && safe) {
                    uintptr_t nsa = (uintptr_t)phmas_pg_to_addr(arena, npg);
                    if (nsa < phmas_data_start(arena) ||
                        nsa >= (uintptr_t)arena + arena->L) {
                        safe = 0;
                    }
                }

                if (safe) {
                    if (ppg != PHMAS_PG_NULL) {
                        phmas_slab_header_t* pslab =
                            (phmas_slab_header_t*)phmas_pg_to_addr(arena, ppg);
                        pslab->next_slab = npg;
                    } else {
                        arena->slab_partial[class_id] = npg;
                    }
                    if (npg != PHMAS_PG_NULL) {
                        phmas_slab_header_t* nslab =
                            (phmas_slab_header_t*)phmas_pg_to_addr(arena, npg);
                        nslab->prev_slab = ppg;
                    }
                } else {
                    /* 邻居地址无效，清空链表头防止后续遍历访问损坏节点 */
                    arena->slab_partial[class_id] = PHMAS_PG_NULL;
                }
                slab->next_slab = PHMAS_PG_NULL;
                slab->prev_slab = PHMAS_PG_NULL;
                pg = (safe) ? npg : PHMAS_PG_NULL;
                continue;
            }
            if (atomic_load(&slab->num_free) > 0) {
                volatile uint32_t* bitmap =
                    (volatile uint32_t*)((char*)slab + cls->bitmap_offset);
                uint16_t slot;
                if (phmas_slab_bitmap_find_and_set(bitmap, cls->bitmap_words, &slot)) {
                    atomic_fetch_sub(&slab->num_free, 1);
                    phmas_lock_release(&arena->slab_locks[class_id]);
                    uintptr_t addr = (uintptr_t)slab + cls->data_offset
                                     + (uintptr_t)slot * cls->slot_size;
                    return (void*)addr;
                }
            }
            pg = slab->next_slab;
        }
        /* 再次尝试分配新页 */
        new_pg = phmas_slab_alloc_page(arena, class_id);
        if (new_pg == PHMAS_PG_NULL) {
            phmas_lock_release(&arena->slab_locks[class_id]);
            return NULL;
        }
    }

    phmas_slab_header_t* new_slab =
        (phmas_slab_header_t*)phmas_pg_to_addr(arena, new_pg);

    /* 插入 partial 链表头 */
    new_slab->next_slab = arena->slab_partial[class_id];
    new_slab->prev_slab = PHMAS_PG_NULL;
    if (arena->slab_partial[class_id] != PHMAS_PG_NULL) {
        phmas_slab_header_t* head =
            (phmas_slab_header_t*)phmas_pg_to_addr(arena, arena->slab_partial[class_id]);
        head->prev_slab = new_pg;
    }
    arena->slab_partial[class_id] = new_pg;

    /* 从新页分配 (持锁，安全) */
    volatile uint32_t* bitmap =
        (volatile uint32_t*)((char*)new_slab + cls->bitmap_offset);
    uint16_t slot = 0;
    int found = phmas_slab_bitmap_find_and_set(bitmap, cls->bitmap_words, &slot);
    (void)found;
    atomic_fetch_sub(&new_slab->num_free, 1);

    phmas_lock_release(&arena->slab_locks[class_id]);

    uintptr_t addr = (uintptr_t)new_slab + cls->data_offset
                     + (uintptr_t)slot * cls->slot_size;
    return (void*)addr;
}

/* ============================================================
 * phmas_slab_free —— 释放 (K1 修复: 全程持锁)
 *
 * 1. 获取 slab_locks[class_id]
 * 2. 验证 magic + class_id + slot
 * 3. 清除位图位 + 递增 num_free
 * 4. 若全空: 从链表摘除 + decommit
 * 5. 若从满变非满: 加入 partial 链表
 * ============================================================ */

void phmas_slab_free(phmas_t* heap, void* ptr) {
    arena_t* arena = phmas_arena(heap);

    uint32_t pg = phmas_addr_to_pg(arena, ptr);
    phmas_slab_header_t* slab =
        (phmas_slab_header_t*)phmas_pg_to_addr(arena, pg);

    if (slab->magic != PHMAS_SLAB_MAGIC) return;

    uint8_t class_id = slab->class_id;
    if (class_id >= arena->num_slab_classes) return;
    phmas_slab_class_t* cls = &arena->slab_classes[class_id];

    /* 计算槽号 (持锁前完成，仅依赖不变字段) */
    int slot_i = phmas_slab_ptr_to_slot(slab, cls, ptr);
    if (slot_i < 0) return;
    uint16_t slot = (uint16_t)slot_i;

    /* K1 修复: 持锁进行所有页面修改 */
    phmas_lock_acquire(&arena->slab_locks[class_id]);

    /* 二次验证 magic (并发 decommit 可能已清零) */
    if (slab->magic != PHMAS_SLAB_MAGIC) {
        phmas_lock_release(&arena->slab_locks[class_id]);
        return;
    }

    /* 清除位图位 */
    volatile uint32_t* bitmap =
        (volatile uint32_t*)((char*)slab + cls->bitmap_offset);
    phmas_slab_bitmap_clear(bitmap, slot);

    /* 递增空闲计数 */
    uint16_t old_free = atomic_fetch_add(&slab->num_free, 1);

    if (old_free + 1 == cls->num_slots) {
        /* 页完全空闲: 从 partial 链表摘除 */
        uint32_t prev = slab->prev_slab;
        uint32_t next = slab->next_slab;
        if (prev != PHMAS_PG_NULL) {
            phmas_slab_header_t* pslab =
                (phmas_slab_header_t*)phmas_pg_to_addr(arena, prev);
            pslab->next_slab = next;
        } else {
            arena->slab_partial[class_id] = next;
        }
        if (next != PHMAS_PG_NULL) {
            phmas_slab_header_t* nslab =
                (phmas_slab_header_t*)phmas_pg_to_addr(arena, next);
            nslab->prev_slab = prev;
        }

        /* H2: 清零指针 */
        slab->next_slab = PHMAS_PG_NULL;
        slab->prev_slab = PHMAS_PG_NULL;

        /* C1 修复: 在持锁区间内完成 LIFO push + magic 清零。
           原代码在锁外修改 slab_free_pages[class_id] 和 magic，
           与 slab_alloc_page 锁内读-改-写形成 data race。
           magic 必须在锁内清零——否则 alloc thread 从 free_pages
           取走页面后，free thread 的 magic=0 会覆盖 alloc 的初始化。 */
        slab->next_slab = arena->slab_free_pages[class_id];
        arena->slab_free_pages[class_id] = pg;
        slab->magic = 0;  /* 必须在锁内: 防止与 slab_alloc_page 竞争 */

        /* M4 修复: decommit 移入锁内。
           原代码在锁外 decommit —— alloc thread 可能从 free_pages 取出
           此页并初始化后，free thread 的 decommit 才到达 → 清零已初始化页面。
           锁内 decommit 虽延长临界区，但整页回收是低频路径，可接受。 */
        /* C7: 检查 decommit 返回值。失败时记录错误供诊断，
           页仍可安全复用 (magic 已清零，slab_alloc_page 会重新 commit+memset)。 */
        {
            int dc_rc = PLATFORM_DECOMMIT((void*)slab, arena->P);
            if (dc_rc != 0) {
                arena->last_error = PHMAS_ERROR_OOM;
            }
        }
        phmas_lock_release(&arena->slab_locks[class_id]);
        return;

    } else if (old_free == 0) {
        /* 页从满变非满: 加入 partial 链表头 */
        /* H2+K1: 检查不在链表中 (next/prev 均为 PG_NULL) */
        if (slab->next_slab == PHMAS_PG_NULL &&
            slab->prev_slab == PHMAS_PG_NULL &&
            arena->slab_partial[class_id] != pg) {

            slab->next_slab = arena->slab_partial[class_id];
            slab->prev_slab = PHMAS_PG_NULL;
            if (arena->slab_partial[class_id] != PHMAS_PG_NULL) {
                phmas_slab_header_t* head =
                    (phmas_slab_header_t*)phmas_pg_to_addr(
                        arena, arena->slab_partial[class_id]);
                head->prev_slab = pg;
            }
            arena->slab_partial[class_id] = pg;
        }
    }

    phmas_lock_release(&arena->slab_locks[class_id]);
}

/* ============================================================
 * phmas_slab_realloc —— Slab 内调整大小
 * ============================================================ */

void* phmas_slab_realloc(phmas_t* heap, void* ptr, size_t new_size) {
    arena_t* arena = phmas_arena(heap);

    uint32_t pg = phmas_addr_to_pg(arena, ptr);
    phmas_slab_header_t* slab =
        (phmas_slab_header_t*)phmas_pg_to_addr(arena, pg);

    /* M9 修复: 先验证 magic 再读取 class_id。
       phmas_slab_free 和 phmas_slab_usable_size 已有此检查。 */
    if (slab->magic != PHMAS_SLAB_MAGIC) return NULL;

    uint8_t class_id = slab->class_id;

    /* M8 修复: class_id 边界检查 */
    if (class_id >= arena->num_slab_classes) return NULL;

    phmas_slab_class_t* cls = &arena->slab_classes[class_id];

    /* 若新尺寸 <= 当前槽大小，原地不动 */
    if (new_size <= cls->slot_size) return ptr;

    /* 检查新尺寸是否仍在 Slab 范围内 */
    phmas_slab_class_t* new_cls = phmas_find_class(arena, new_size);
    if (new_cls != NULL) {
        void* new_ptr = phmas_slab_alloc(heap, new_size);
        if (!new_ptr) return NULL;
        memcpy(new_ptr, ptr, cls->slot_size);
        phmas_slab_free(heap, ptr);
        return new_ptr;
    }

    /* 超出 Slab 范围，走 Large */
    void* new_ptr = phmas_large_alloc(heap, new_size);
    if (!new_ptr) return NULL;
    memcpy(new_ptr, ptr, cls->slot_size);
    phmas_slab_free(heap, ptr);
    return new_ptr;
}

/* ============================================================
 * phmas_slab_usable_size
 * ============================================================ */

size_t phmas_slab_usable_size(phmas_t* heap, void* ptr) {
    arena_t* arena = phmas_arena(heap);
    uint32_t pg = phmas_addr_to_pg(arena, ptr);
    phmas_slab_header_t* slab =
        (phmas_slab_header_t*)phmas_pg_to_addr(arena, pg);

    if (slab->magic != PHMAS_SLAB_MAGIC) return 0;

    uint8_t class_id = slab->class_id;
    if (class_id >= arena->num_slab_classes) return 0;
    return arena->slab_classes[class_id].slot_size;
}
