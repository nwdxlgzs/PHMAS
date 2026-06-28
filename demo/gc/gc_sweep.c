/**
 * GC Sweep Phase
 *
 * Walks page-level bitmaps and the large object list, freeing
 * unreachable (allocated but not marked) objects.
 *
 * Small/medium objects: compare alloc_bitmap vs mark_bitmap per page.
 *   Unmarked slots → phmas_free.
 * Huge (mmap) objects: iterate large_list.
 *   Unmarked → phmas_munmap with stored mmap_length.
 *
 * After sweep, all survivor objects have their mark bits cleared.
 */

#include "gc_internal.h"
#include <string.h>

/* ================================================================
 * Sweep — Page-level (small/medium objects)
 * ================================================================ */

static void gc_sweep_page(GC_Instance* gc, GC_PageMeta* page) {
    if (!gc || !page) return;

    for (uint32_t w = 0; w < GC_OBJS_PER_PAGE / 64; w++) {
        uint64_t alloc = page->alloc_bitmap[w];
        if (alloc == 0) continue; /* no objects allocated in this word */

        uint64_t mark = page->mark_bitmap[w];
        uint64_t dead = alloc & ~mark; /* allocated but not marked */

        while (dead) {
            /* Find lowest set bit (first dead object) */
            int bit = __builtin_ctzll(dead); /* GCC/Clang builtin; use BitScanForward on MSVC */
            uint64_t dead_bit = 1ULL << bit;

            /* Calculate object address */
            uint32_t slot = w * 64 + (uint32_t)bit;
            uint32_t obj_size = page->obj_size > 0 ? page->obj_size : GC_MIN_OBJECT_SIZE;
            uint8_t* obj_addr = page->page_start + slot * obj_size;

            GC_Header* header = (GC_Header*)obj_addr;

#ifdef GC_DEBUG
            /* Poison memory before freeing */
            size_t usable = gc_object_size(header);
            memset(gc_object(header), 0xDE, usable);
#endif

            /* Free the object */
            gc->allocator.free(gc->allocator.ctx, obj_addr);

            /* Update statistics.
             * gc_object_size() returns the total allocation (GC_Header + payload),
             * matching what gc_alloc_small added to bytes_allocated. */
            size_t freed_size = gc_object_size(header);
            gc->stats.bytes_freed += freed_size;
            gc->stats.bytes_allocated -= freed_size;

            /* Clear alloc bit */
            page->alloc_bitmap[w] &= ~dead_bit;
            page->alloc_count--;

            /* Move to next dead bit */
            dead &= ~dead_bit;
        }

        /* Clear mark bits for survivors (prepare for next GC cycle).
         * Also clear the header GC_FLAG_MARKED for each survivor object. */
        uint64_t survivors = alloc & mark;
        while (survivors) {
            int bit = __builtin_ctzll(survivors);
            uint32_t slot = w * 64 + (uint32_t)bit;
            uint32_t obj_size = page->obj_size > 0 ? page->obj_size : GC_MIN_OBJECT_SIZE;
            uint8_t* obj_addr = page->page_start + slot * obj_size;
            GC_Header* hdr = (GC_Header*)obj_addr;
            hdr->size_and_flags &= ~GC_FLAG_MARKED;
            survivors &= survivors - 1;
        }
        page->mark_bitmap[w] = 0;
    }
}

/* ================================================================
 * Sweep — Large objects (mmap-backed)
 * ================================================================ */

static void gc_sweep_large(GC_Instance* gc) {
    if (!gc) return;

    GC_LargeObj** curr = &gc->large_list;
    while (*curr) {
        GC_LargeObj* lobj = *curr;
        GC_Header* header = &lobj->header;

        if (!(header->size_and_flags & GC_FLAG_MARKED)) {
            /* Dead object — free it */
            *curr = lobj->next;

            size_t total_size;
            if (header->size_and_flags & GC_FLAG_IS_MMAP) {
                /* mmap object — use strict (addr, length) pairing */
                uint32_t npages = header->mmap_length;
                size_t len = (size_t)npages * GC_PAGE_SIZE;

#ifdef GC_DEBUG
                /* Poison before munmap.
                 * gc_object_size() encodes total/16 for small objs;
                 * for mmap objects use mmap_length directly. */
                memset(gc_object(header), 0xDE,
                       (size_t)npages * GC_PAGE_SIZE - sizeof(GC_Header));
#endif

                gc->allocator.munmap(gc->allocator.ctx, (void*)header, len);
                total_size = len;
            } else {
                /* Regular allocation (defensive — currently all large_list objs are mmap) */
                gc->allocator.free(gc->allocator.ctx, (void*)header);
                total_size = gc_object_size(header);
            }

            gc->stats.bytes_freed += total_size;
            gc->stats.bytes_allocated -= total_size;
            gc->total_large_objs--;
        } else {
            /* Live object — clear mark for next cycle */
            header->size_and_flags &= ~GC_FLAG_MARKED;
            curr = &lobj->next;
        }
    }
}

/* ================================================================
 * Sweep Phase Entry Point
 * ================================================================ */

void gc_sweep_phase(GC_Instance* gc) {
    if (!gc) return;

    /* Sweep page-level objects */
    GC_PageMeta* page = gc->page_list;
    while (page) {
        gc_sweep_page(gc, page);
        page = page->next;
    }

    /* Sweep large (mmap) objects */
    gc_sweep_large(gc);

    /* Recalculate survival ratio */
    if (gc->stats.bytes_live + gc->stats.bytes_freed > 0) {
        gc->stats.survival_ratio = (double)gc->stats.bytes_live /
            (double)(gc->stats.bytes_live + gc->stats.bytes_freed);
    } else {
        gc->stats.survival_ratio = 0.0;
    }
}
