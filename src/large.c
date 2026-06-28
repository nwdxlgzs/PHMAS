/* ============================================================
 * PHMAS — Large 对象分配器
 *
 * 负责 >= LARGE_THRESHOLD 的大对象分配。
 * C1/C4/M1/M2/K3 修复已整合。
 * ============================================================ */

#include "internals.h"
#include <string.h>

#define CHUNK_MIN_SIZE  ((size_t)PHMAS_LARGE_THRESHOLD)
#define CHUNK_OVERHEAD  ((size_t)sizeof(phmas_chunk_header_t))

static uint32_t phmas_large_bin_index(size_t size);
static void     phmas_large_bin_insert(arena_t* arena, phmas_chunk_header_t* ch);
static void     phmas_large_bin_remove(arena_t* arena, phmas_chunk_header_t* ch);
static phmas_chunk_header_t* phmas_large_find_fit(arena_t* arena, size_t size);
static phmas_chunk_header_t* phmas_top_extend(phmas_t* heap, size_t size);
static phmas_chunk_header_t* phmas_large_coalesce(arena_t* arena, phmas_chunk_header_t* ch);

/* ---- Bin 索引 ---- */
static uint32_t phmas_large_bin_index(size_t size) {
    if (size < CHUNK_MIN_SIZE) size = CHUNK_MIN_SIZE;
    uint32_t fl = 0, base_fl = 0; size_t v = size;
    while (v >>= 1) fl++;
    v = CHUNK_MIN_SIZE; while (v >>= 1) base_fl++;
    uint32_t bin = fl - base_fl;
    if (bin >= PHMAS_LARGE_BIN_COUNT) bin = PHMAS_LARGE_BIN_COUNT - 1;
    return bin;
}

/* ---- Chunk ↔ offset ---- */
static uint32_t phmas_chunk_to_offset(arena_t* arena, phmas_chunk_header_t* ch) {
    return (uint32_t)((uintptr_t)ch - (uintptr_t)arena);
}
static phmas_chunk_header_t* phmas_offset_to_chunk(arena_t* arena, uint32_t off) {
    if (off == 0) return NULL;
    return (phmas_chunk_header_t*)((char*)arena + off);
}

/* ---- K3+C6: Chunk 合法性验证 ----
   C6: 先 ensure_accessible 再读 size → decommitted 页零填充 → size=0 → 拒绝 */
static int phmas_chunk_is_valid(arena_t* arena, phmas_chunk_header_t* ch) {
    uintptr_t pe = (uintptr_t)arena + arena->L, ca = (uintptr_t)ch;
    if (ca < phmas_data_start(arena) || ca >= pe) return 0;
    phmas_chunk_ensure_accessible(arena, ch);
    uint64_t sz = phmas_chunk_size(ch);
    if (sz < CHUNK_MIN_SIZE + CHUNK_OVERHEAD || ca + sz > pe) return 0;
    return 1;
}

/* ---- Bin 操作 ---- */
static void phmas_large_bin_insert(arena_t* arena, phmas_chunk_header_t* ch) {
    uint32_t bin = phmas_large_bin_index(phmas_chunk_size(ch));
    uint32_t off = phmas_chunk_to_offset(arena, ch);
    uint32_t ho = arena->large_bins[bin];
    arena->large_bins[bin] = off;
    uint32_t* np = (uint32_t*)((char*)ch + CHUNK_OVERHEAD);
    uint32_t* pp = np + 1;
    *np = ho; *pp = 0;
    if (ho) {
        /* K2 guard: validate old head before dereferencing */
        uintptr_t ha = (uintptr_t)arena + ho;
        if (ha >= phmas_data_start(arena) &&
            ha < (uintptr_t)arena + arena->L) {
            phmas_chunk_header_t* h = phmas_offset_to_chunk(arena, ho);
            *(uint32_t*)((char*)h + CHUNK_OVERHEAD + 4) = off;
        }
    }
}

static void phmas_large_bin_remove(arena_t* arena, phmas_chunk_header_t* ch) {
    uint32_t bin = phmas_large_bin_index(phmas_chunk_size(ch));
    uint32_t* np = (uint32_t*)((char*)ch + CHUNK_OVERHEAD);
    uint32_t* pp = np + 1;
    uint32_t no = *np, po = *pp;
    uintptr_t pe = (uintptr_t)arena + arena->L;

    /* H5+H6 修复: 重构为无 early return，始终更新 bin head + 清理自身指针。
       邻居指针损坏时跳过对应修复，继续处理剩余操作。 */

    /* 修复前驱的 next 指针 (或更新 bin head) */
    if (po) {
        uintptr_t pa = (uintptr_t)arena + po;
        if (pa >= phmas_data_start(arena) && pa < pe) {
            *(uint32_t*)((char*)phmas_offset_to_chunk(arena, po) + CHUNK_OVERHEAD) = no;
        }
        /* else: prev pointer 损坏，跳过 prev->next 修复 */
    } else {
        arena->large_bins[bin] = no;
    }

    /* 修复后继的 prev 指针 */
    if (no) {
        uintptr_t na = (uintptr_t)arena + no;
        if (na >= phmas_data_start(arena) && na < pe) {
            *(uint32_t*)((char*)phmas_offset_to_chunk(arena, no) + CHUNK_OVERHEAD + 4) = po;
        }
        /* else: next pointer 损坏，跳过 next->prev 修复 */
    }

    /* 始终清除被摘除 chunk 的链表指针，防止悬垂引用 */
    *np = 0; *pp = 0;
}

/* ---- First-Fit 查找 (M8: 循环检测防止损坏链表导致死锁) ---- */
#define FIND_FIT_MAX_TRAVERSAL 1024
static phmas_chunk_header_t* phmas_large_find_fit(arena_t* arena, size_t size) {
    uintptr_t pa = (uintptr_t)arena, pe = pa + arena->L;
    for (uint32_t b = phmas_large_bin_index(size); b < PHMAS_LARGE_BIN_COUNT; b++) {
        uint32_t off = arena->large_bins[b];
        int steps = 0;
        while (off) {
            /* M8: 循环检测 —— 损坏的 next 指针可能在有效 chunk 间形成环。
               持 malloc_lock 下无限循环 → 整个 large 子系统死锁。 */
            if (++steps > FIND_FIT_MAX_TRAVERSAL) break;
            /* K2: validate chunk before dereferencing */
            uintptr_t ca = pa + off;
            if (ca < phmas_data_start(arena) || ca >= pe) break;
            phmas_chunk_header_t* ch = phmas_offset_to_chunk(arena, off);
            uint64_t csz = phmas_chunk_size(ch);
            if (csz < CHUNK_MIN_SIZE + CHUNK_OVERHEAD || ca + csz > pe) break;
            if (csz >= size) return ch;
            off = *(uint32_t*)((char*)ch + CHUNK_OVERHEAD);
        }
    }
    return NULL;
}
#undef FIND_FIT_MAX_TRAVERSAL

/* ---- M1: Top 扩展前驱探测 ----
   C6 修复: top_addr-8 所在页可能已 decommit (slab 回收页在 malloc_top 紧下方)。
   读取前先 commit 确保可访问。phmas_chunk_is_in_slab_page 已改用位图 (零读)。 */
static int phmas_top_prev_is_free(arena_t* arena, uintptr_t top_addr) {
    uintptr_t ds = phmas_data_start(arena);
    if (top_addr <= ds) return 0;

    /* C6: top_addr-8 所在页可能已 decommit，确保 commit 后再读 */
    uintptr_t tail_page = phmas_align_down(top_addr - sizeof(uint64_t), arena->P);
    if (arena->platform_ops && arena->platform_ops->commit) {
        arena->platform_ops->commit((void*)tail_page, arena->P);
    }

    uint64_t* t = (uint64_t*)(top_addr - sizeof(uint64_t));
    uint64_t ps = *t;
    if (ps == PHMAS_SLAB_END_MAGIC) return 0;
    if (ps < CHUNK_MIN_SIZE + CHUNK_OVERHEAD || ps > (top_addr - ds)) return 0;
    phmas_chunk_header_t* p = (phmas_chunk_header_t*)(top_addr - ps);
    if ((uintptr_t)p < ds) return 0;
    /* K3+C6: 使用位图验证，无需读目标页 */
    if (phmas_chunk_is_in_slab_page(arena, p)) return 0;
    phmas_chunk_ensure_accessible(arena, p); /* C6 defense-in-depth */
    return !phmas_chunk_inuse(p);
}

/* ---- C1: Top 扩展 (CAS) ---- */
static phmas_chunk_header_t* phmas_top_extend(phmas_t* heap, size_t size) {
    arena_t* arena = phmas_arena(heap);
    size_t es = PHMAS_MAX(size + CHUNK_OVERHEAD, arena->P);
    es = PHMAS_ALIGN_UP(es, PHMAS_MAX_ALIGN);
    uintptr_t ot, nt, mb;

    ot = atomic_load(&arena->malloc_top);
    nt = ot + es;
    mb = atomic_load(&arena->mmap_bottom);
    if (nt > mb) {
        phmas_lock_release(&arena->malloc_lock);
        if (!phmas_steal_try(heap, es)) {
            /* K2: 兄弟线程可能已完成 steal */
            uintptr_t cmt = atomic_load(&arena->malloc_top);
            if (cmt + es > atomic_load(&arena->mmap_bottom)) {
                phmas_lock_acquire(&arena->malloc_lock);
                return NULL;
            }
        }
        phmas_lock_acquire(&arena->malloc_lock);
        ot = atomic_load(&arena->malloc_top);
        nt = ot + es;
        if (nt > atomic_load(&arena->mmap_bottom)) return NULL;
    }

    /* C1: CAS 循环推进 malloc_top。
       K2: CAS 只保护 malloc_top，mmap_bottom 可能被 mmap 线程
       并发降低。post-CAS 验证黄金不变式；若打破则持双锁修复。 */
    uintptr_t claimed = ot;
    for (;;) {
        nt = claimed + es;
        if (nt > atomic_load(&arena->mmap_bottom)) return NULL;
        if (atomic_compare_exchange_weak(&arena->malloc_top, &claimed, nt))
            break;
    }

    /* K2 post-CAS: 验证 mmap_bottom 未被并发降低 */
    if (nt > atomic_load(&arena->mmap_bottom)) {
        /* 不变式打破: 持双锁修复 (不释放 malloc_lock) */
        phmas_lock_acquire(&arena->mmap_lock);
        /* 重新确认碰撞 */
        uintptr_t mb_now = atomic_load(&arena->mmap_bottom);
        if (nt > mb_now) {
            /* 内联 steal: 尝试提升 mmap_bottom */
            uint32_t head_pg = arena->mmap_free_head;
            if (head_pg != PHMAS_PG_NULL) {
                void* head_addr = phmas_pg_to_addr(arena, head_pg);
                if ((uintptr_t)head_addr == mb_now) {
                    phmas_mmap_free_node_t* hn = phmas_mmap_node(arena, head_pg);
                    size_t avail = (size_t)hn->npages * arena->P;
                    if (avail >= nt - mb_now) {
                        phmas_mmap_bin_remove(arena, head_pg);
                        phmas_mmap_addr_list_remove(arena, head_pg);
                        atomic_store(&arena->mmap_bottom, mb_now + avail);
                        atomic_store(&arena->steal_failures, 0);
                    }
                }
            }
        }
        phmas_lock_release(&arena->mmap_lock);
        /* 再次验证；若仍失败，尝试 CAS 回退 (C2 修复) */
        if (nt > atomic_load(&arena->mmap_bottom)) {
            uintptr_t expected = nt;
            atomic_compare_exchange_strong(&arena->malloc_top, &expected, claimed);
            return NULL;
        }
    }

    phmas_chunk_header_t* ch = (phmas_chunk_header_t*)claimed;
    phmas_chunk_set(ch, es, phmas_top_prev_is_free(arena, claimed) ? 0 : PHMAS_CHUNK_PREV_INUSE);
    return ch;
}

/* ---- K3+M2: 相邻合并 (concurrency-safe) ---- */
static phmas_chunk_header_t* phmas_large_coalesce(arena_t* arena, phmas_chunk_header_t* ch) {
    size_t size = phmas_chunk_size(ch);

    /* 后继合并 (C6: next/n2 可能落在 decommitted slab 页上) */
    phmas_chunk_header_t* next = phmas_next_chunk(ch);
    if ((uintptr_t)next < atomic_load(&arena->malloc_top)) {
        /* K3: next 非 slab 页 + 合法性验证 */
        if (!phmas_chunk_is_in_slab_page(arena, next) &&
            phmas_chunk_is_valid(arena, next) && !phmas_chunk_inuse(next)) {
            phmas_large_bin_remove(arena, next);  /* C6: is_valid 已 ensure_accessible */
            size += phmas_chunk_size(next);
            phmas_chunk_set(ch, size, phmas_chunk_flags(ch));
            /* 标记被吸收的 next 为 INUSE */
            phmas_chunk_set(next, phmas_chunk_size(next),
                            phmas_chunk_flags(next) | PHMAS_CHUNK_INUSE);
            phmas_chunk_header_t* n2 = phmas_next_chunk(ch);
            if ((uintptr_t)n2 < atomic_load(&arena->malloc_top)) {
                phmas_chunk_ensure_accessible(arena, n2);
                uint8_t nf = phmas_chunk_flags(n2);
                phmas_chunk_set(n2, phmas_chunk_size(n2), nf & ~PHMAS_CHUNK_PREV_INUSE);
            }
        }
    }

    /* 前驱合并 */
    if (!phmas_chunk_prev_inuse(ch)) {
        phmas_chunk_header_t* prev = phmas_prev_chunk(arena, ch);
        /* K3: prev 非 slab 页 + 合法性验证 */
        if (prev && prev != ch &&
            !phmas_chunk_is_in_slab_page(arena, prev) &&
            phmas_chunk_is_valid(arena, prev) && !phmas_chunk_inuse(prev)) {
            phmas_large_bin_remove(arena, prev);
            size_t psz = phmas_chunk_size(prev);
            /* M2: 保留 prev 原始 PREV_INUSE */
            phmas_chunk_set(prev, psz + size, phmas_chunk_flags(prev));
            phmas_chunk_set(ch, size, phmas_chunk_flags(ch) | PHMAS_CHUNK_INUSE);
            ch = prev;
        }
    }

    phmas_chunk_write_tail(ch);
    return ch;
}

/* ---- 分配 ---- */
void* phmas_large_alloc(phmas_t* heap, size_t size) {
    arena_t* arena = phmas_arena(heap);
    size_t as = size + CHUNK_OVERHEAD;
    phmas_lock_acquire(&arena->malloc_lock);

    phmas_chunk_header_t* ch = phmas_large_find_fit(arena, as);
    if (ch) {
        phmas_large_bin_remove(arena, ch);
        size_t csz = phmas_chunk_size(ch), rem = csz - as;
        if (rem >= CHUNK_MIN_SIZE + CHUNK_OVERHEAD) {
            phmas_chunk_header_t* uc = (phmas_chunk_header_t*)((char*)ch + rem);
            phmas_chunk_set(uc, as, PHMAS_CHUNK_INUSE);
            phmas_chunk_set(ch, rem, phmas_chunk_flags(ch));
            phmas_chunk_write_tail(ch);
            phmas_large_bin_insert(arena, ch);
            phmas_chunk_header_t* nx = phmas_next_chunk(uc);
            if ((uintptr_t)nx < atomic_load(&arena->malloc_top)) {
                phmas_chunk_ensure_accessible(arena, nx); /* C6 */
                phmas_chunk_set(nx, phmas_chunk_size(nx),
                                phmas_chunk_flags(nx) | PHMAS_CHUNK_PREV_INUSE);
            }
            phmas_lock_release(&arena->malloc_lock);
            return phmas_chunk_to_ptr(uc);
        } else {
            phmas_chunk_set(ch, csz, PHMAS_CHUNK_INUSE | phmas_chunk_flags(ch));
            phmas_chunk_header_t* nx = phmas_next_chunk(ch);
            if ((uintptr_t)nx < atomic_load(&arena->malloc_top)) {
                phmas_chunk_ensure_accessible(arena, nx); /* C6 */
                phmas_chunk_set(nx, phmas_chunk_size(nx),
                                phmas_chunk_flags(nx) | PHMAS_CHUNK_PREV_INUSE);
            }
            phmas_lock_release(&arena->malloc_lock);
            return phmas_chunk_to_ptr(ch);
        }
    }

    ch = phmas_top_extend(heap, as);
    if (!ch) { phmas_lock_release(&arena->malloc_lock); return NULL; }
    size_t csz = phmas_chunk_size(ch), rem = csz - as;
    if (rem >= CHUNK_MIN_SIZE + CHUNK_OVERHEAD) {
        phmas_chunk_set(ch, as, PHMAS_CHUNK_INUSE | phmas_chunk_flags(ch));
        phmas_chunk_header_t* rm = phmas_next_chunk(ch);
        phmas_chunk_set(rm, rem, PHMAS_CHUNK_PREV_INUSE);
        phmas_chunk_write_tail(rm);
        phmas_large_bin_insert(arena, rm);
    } else {
        phmas_chunk_set(ch, csz, PHMAS_CHUNK_INUSE | phmas_chunk_flags(ch));
    }
    phmas_lock_release(&arena->malloc_lock);
    return phmas_chunk_to_ptr(ch);
}

/* ---- C4: 释放 (锁内 double-free 检查) ---- */
void phmas_large_free(phmas_t* heap, void* ptr) {
    arena_t* arena = phmas_arena(heap);
    phmas_chunk_header_t* ch = phmas_ptr_to_chunk(ptr);
    phmas_lock_acquire(&arena->malloc_lock);
    if (!phmas_chunk_inuse(ch)) { phmas_lock_release(&arena->malloc_lock); return; }
    if (!phmas_chunk_is_valid(arena, ch)) { phmas_lock_release(&arena->malloc_lock); return; }

    uint64_t sz = phmas_chunk_size(ch);
    phmas_chunk_set(ch, sz, phmas_chunk_flags(ch) & ~PHMAS_CHUNK_INUSE);
    phmas_chunk_header_t* next = phmas_next_chunk(ch);
    if ((uintptr_t)next < atomic_load(&arena->malloc_top)) {
        phmas_chunk_ensure_accessible(arena, next); /* C6 */
        phmas_chunk_set(next, phmas_chunk_size(next),
                        phmas_chunk_flags(next) & ~PHMAS_CHUNK_PREV_INUSE);
    }
    phmas_chunk_write_tail(ch);
    ch = phmas_large_coalesce(arena, ch);
    phmas_large_bin_insert(arena, ch);
    phmas_lock_release(&arena->malloc_lock);
}

/* ---- realloc ---- */
void* phmas_large_realloc(phmas_t* heap, void* ptr, size_t new_size) {
    arena_t* arena = phmas_arena(heap);
    phmas_chunk_header_t* ch = phmas_ptr_to_chunk(ptr);
    size_t old_sz = phmas_chunk_size(ch) - CHUNK_OVERHEAD;
    size_t na = new_size + CHUNK_OVERHEAD, csz = phmas_chunk_size(ch);

    if (na <= csz) {
        size_t rem = csz - na;
        if (rem >= CHUNK_MIN_SIZE + CHUNK_OVERHEAD) {
            phmas_lock_acquire(&arena->malloc_lock);
            phmas_chunk_set(ch, na, PHMAS_CHUNK_INUSE | phmas_chunk_flags(ch));
            phmas_chunk_header_t* rm = phmas_next_chunk(ch);
            phmas_chunk_set(rm, rem, PHMAS_CHUNK_PREV_INUSE);
            phmas_chunk_write_tail(rm);
            rm = phmas_large_coalesce(arena, rm);
            phmas_large_bin_insert(arena, rm);
            phmas_chunk_header_t* n2 = phmas_next_chunk(rm);
            if ((uintptr_t)n2 < atomic_load(&arena->malloc_top)) {
                phmas_chunk_ensure_accessible(arena, n2); /* C6 */
                phmas_chunk_set(n2, phmas_chunk_size(n2),
                                phmas_chunk_flags(n2) & ~PHMAS_CHUNK_PREV_INUSE);
            }
            phmas_lock_release(&arena->malloc_lock);
        }
        return ptr;
    }

    phmas_lock_acquire(&arena->malloc_lock);
    phmas_chunk_header_t* nx = phmas_next_chunk(ch);
    /* K3: 验证 nx 不是 slab 页 (防止 slab-large 交叠 corruption) */
    /* C6: is_valid 内置 ensure_accessible → nx 读取安全 */
    if ((uintptr_t)nx < atomic_load(&arena->malloc_top) &&
        !phmas_chunk_is_in_slab_page(arena, nx) &&
        phmas_chunk_is_valid(arena, nx) && !phmas_chunk_inuse(nx)) {
        if (csz + phmas_chunk_size(nx) >= na) {
            phmas_large_bin_remove(arena, nx);
            phmas_chunk_set(ch, csz + phmas_chunk_size(nx),
                            PHMAS_CHUNK_INUSE | phmas_chunk_flags(ch));
            phmas_chunk_header_t* nn = phmas_next_chunk(ch);
            if ((uintptr_t)nn < atomic_load(&arena->malloc_top)) {
                phmas_chunk_ensure_accessible(arena, nn); /* C6 */
                phmas_chunk_set(nn, phmas_chunk_size(nn),
                                phmas_chunk_flags(nn) | PHMAS_CHUNK_PREV_INUSE);
            }
            phmas_lock_release(&arena->malloc_lock);
            return ptr;
        }
    }
    phmas_lock_release(&arena->malloc_lock);

    void* np = (new_size < PHMAS_LARGE_THRESHOLD)
               ? phmas_slab_alloc(heap, new_size)
               : phmas_large_alloc(heap, new_size);
    if (!np) return NULL;
    memcpy(np, ptr, old_sz);
    phmas_large_free(heap, ptr);
    return np;
}

/* ---- usable_size (L8: 添加基本验证，防止垃圾指针读取) ---- */
size_t phmas_large_usable_size(phmas_t* heap, void* ptr) {
    arena_t* arena = phmas_arena(heap);
    phmas_chunk_header_t* ch = phmas_ptr_to_chunk(ptr);
    /* 验证 chunk 地址在池内且 size 合法 (与 phmas_chunk_is_valid 一致) */
    uintptr_t ca = (uintptr_t)ch;
    if (ca < phmas_data_start(arena) || ca >= (uintptr_t)arena + arena->L)
        return 0;
    phmas_chunk_ensure_accessible(arena, ch); /* C6 */
    uint64_t sz = phmas_chunk_size(ch);
    if (sz < CHUNK_MIN_SIZE + CHUNK_OVERHEAD || ca + sz > (uintptr_t)arena + arena->L)
        return 0;
    return sz - CHUNK_OVERHEAD;
}
