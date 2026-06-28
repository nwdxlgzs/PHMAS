/**
 * GC Allocation — Three-tier routing through PHMAS
 *
 * Small  (< 2KB):  phmas_malloc → slab fast path, page-level bitmap tracking
 * Medium (2KB-64KB): phmas_malloc → large chunk path, page-level tracking
 * Huge   (≥ 64KB): phmas_mmap → zero-metadata pages, large object list
 */

#include "gc_internal.h"
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * Mark Object (entry point for root scanner and tracer)
 * ================================================================ */

void gc_mark_object(GC_Instance* gc, void* obj) {
    if (!gc || !obj) return;

    GC_Header* header = gc_header(obj);

    /* Already marked? Skip */
    if (header->size_and_flags & GC_FLAG_MARKED) return;

    /* Set marked flag in header */
    header->size_and_flags |= GC_FLAG_MARKED;

    /* Also set mark in page-level bitmap (canonical source for sweep) */
    GC_PageMeta* page = gc_find_page(gc, header);
    if (page) {
        uint32_t slot = gc_slot_index(page, header);
        if (slot < GC_OBJS_PER_PAGE) {
            uint32_t word_idx = slot / 64;
            uint64_t bit = 1ULL << (slot % 64);
            page->mark_bitmap[word_idx] |= bit;
        }
    }

    /* Push onto grey stack for tracing */
    gc_grey_push(gc, obj);
}

/* ================================================================
 * Mark Value (for use by custom container tracers)
 * ================================================================ */

void gc_mark_value(GC_Instance* gc, void* obj) {
    if (obj) {
        gc_mark_object(gc, obj);
    }
}

/* ================================================================
 * Small Object Allocation (through phmas_malloc)
 * ================================================================ */

static void* gc_alloc_small(GC_Instance* gc, size_t size, uint32_t type_id) {
    /* Round size up to 16-byte alignment */
    size_t total = sizeof(GC_Header) + size;
    total = (total + 15) & ~15;

    /* Overflow check */
    if (total < size) return NULL;

    void* raw = gc->allocator.alloc(gc->allocator.ctx, total);
    if (!raw) {
        /* Try triggering GC and retry */
        if (gc_trigger_stw(gc)) {
            raw = gc->allocator.alloc(gc->allocator.ctx, total);
        }
        if (!raw) return NULL;
    }

    /* Initialize GC_Header */
    GC_Header* header = (GC_Header*)raw;
    size_t size_16 = total / 16;
    header->size_and_flags = ((uint64_t)size_16 << 4);
    header->type_id = type_id;
    header->mmap_length = 0;

    /* Track in page-level bitmap */
    GC_PageMeta* page = gc_find_page(gc, raw);
    if (!page) {
        /* New page — register it */
        page = gc_register_page(gc, (uint8_t*)((uintptr_t)raw & ~(GC_PAGE_SIZE - 1)), 0);
    }
    if (page) {
        uint32_t slot = gc_slot_index(page, raw);
        if (slot < GC_OBJS_PER_PAGE) {
            uint32_t word_idx = slot / 64;
            uint64_t bit = 1ULL << (slot % 64);
            page->alloc_bitmap[word_idx] |= bit;
            page->alloc_count++;
        }
    }

    gc->stats.bytes_allocated += total;
    gc->stats.object_count++;
    gc->bytes_since_last_gc += total;

    /* Proactive GC check */
    if (gc_should_trigger(gc)) {
        /* Set flag — next SafePoint will trigger GC */
        pal_atomic_store(&gc->oom_flagged, 1);
    }

    return gc_object(header);
}

/* ================================================================
 * Huge Object Allocation (through phmas_mmap)
 * ================================================================ */

void* gc_alloc_mmap(GC_Instance* gc, size_t size, uint32_t type_id) {
    if (!gc) return NULL;

    /* mmap always allocates full pages */
    size_t total = sizeof(GC_Header) + size;
    total = (total + GC_PAGE_SIZE - 1) & ~(GC_PAGE_SIZE - 1);

    /* Try mmap allocation */
    void* raw = gc->allocator.mmap(gc->allocator.ctx, NULL, total, 3, 0, 0, 0); /* PROT_READ|PROT_WRITE = 3 */

    if (!raw) {
        /* Try GC and retry */
        if (gc_trigger_stw(gc)) {
            raw = gc->allocator.mmap(gc->allocator.ctx, NULL, total, 3, 0, 0, 0);
        }
        if (!raw) return NULL;
    }

    /* Initialize GC_Header */
    GC_Header* header = (GC_Header*)raw;
    size_t npages = total / GC_PAGE_SIZE;
    header->size_and_flags = ((uint64_t)npages << 4) | GC_FLAG_IS_MMAP;
    header->type_id = type_id;
    header->mmap_length = (uint32_t)npages;

    /* Track in large object list */
    GC_LargeObj* lobj = (GC_LargeObj*)raw;
    lobj->next = gc->large_list;
    gc->large_list = lobj;
    gc->total_large_objs++;

    gc->stats.bytes_allocated += total;
    gc->stats.object_count++;
    gc->stats.large_object_count++;
    gc->bytes_since_last_gc += total;

    if (gc_should_trigger(gc)) {
        pal_atomic_store(&gc->oom_flagged, 1);
    }

    return gc_object(header);
}

/* ================================================================
 * General Allocation — Route by size
 * ================================================================ */

void* gc_alloc(GC_Instance* gc, size_t size, uint32_t type_id) {
    if (!gc || size == 0) return NULL;

    /* Route to appropriate allocation path */
    if (size >= GC_HUGE_THRESHOLD) {
        return gc_alloc_mmap(gc, size, type_id);
    } else {
        return gc_alloc_small(gc, size, type_id);
    }
}

/* ================================================================
 * Finalizer Management
 * ================================================================ */

void gc_process_finalizers(GC_Instance* gc) {
    if (!gc || !gc->finalizer_queue) return;

    GC_Header* curr = gc->finalizer_queue;
    gc->finalizer_queue = NULL;

    while (curr) {
        GC_Header* next = NULL;
        /* Get next from the large object list or skip */
        /* In a real implementation, we'd have a linked list through the finalizer queue */
        /* For now, just clear the finalizer flag */
        curr->size_and_flags &= ~GC_FLAG_HAS_FINALIZER;
        curr = next;
    }
}
