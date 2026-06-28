/**
 * GC Mark Phase
 *
 * Iterative mark using a grey stack (prevents C stack overflow on deep
 * object graphs). Uses the type descriptor table to trace pointer fields
 * without knowing VM-internal types.
 */

#include "gc_internal.h"
#include <string.h>

/* ================================================================
 * Trace Object Internals
 *
 * Uses the registered type descriptor to find all GC-managed pointers
 * within `obj` and mark each transitively.
 * ================================================================ */

void gc_trace_object(GC_Instance* gc, void* obj, uint32_t type_id) {
    if (!gc || !obj) return;

    GC_TypeDescriptor* desc = gc->type_descriptors[type_id];
    if (!desc || desc->pointer_offset_count == 0) {
        /* This type has no internal pointers — nothing to trace */
        return;
    }

    /* For each pointer offset, mark the target object */
    for (uint16_t i = 0; i < desc->pointer_offset_count; i++) {
        uint16_t offset = desc->pointer_offsets[i];
        void** slot = (void**)((char*)obj + offset);
        if (*slot) {
            gc_mark_object(gc, *slot);
        }
    }

    /* Custom tracer for dynamic containers (arrays, maps, closures) */
    if ((desc->flags & GC_TYPE_HAS_CUSTOM_TRACER) && desc->custom_tracer) {
        desc->custom_tracer(gc, obj);
    }
}

/* ================================================================
 * Mark Phase
 *
 * 1. Mark all registered roots
 * 2. Call the VM's root scanner (thread stacks, globals)
 * 3. Iteratively pop from grey stack and trace each object
 * 4. Handle mark stack overflow (fallback not yet implemented)
 * ================================================================ */

void gc_mark_phase(GC_Instance* gc) {
    if (!gc) return;

    /* Reset grey stack */
    gc->grey_stack_head = 0;
    gc->grey_stack_tail = 0;

    /* 1. Mark registered roots */
    GC_RootEntry* root = gc->root_list;
    while (root) {
        gc_mark_object(gc, root->obj);
        root = root->next;
    }

    /* 2. Call the VM's root scanner (thread stacks, global variables, upvalues) */
    if (gc->root_scanner) {
        gc->root_scanner(gc, gc->root_scanner_ctx);
    }

    /* 3. Iterative mark: pop grey objects, trace their internal pointers */
    void* obj;
    while ((obj = gc_grey_pop(gc)) != NULL) {
        GC_Header* header = gc_header(obj);
        gc_trace_object(gc, obj, header->type_id);
    }

    /* 4. Count live bytes for statistics */
    gc->stats.bytes_live = 0;
    gc->stats.object_count = 0;

    /* Count live objects in pages */
    GC_PageMeta* page = gc->page_list;
    while (page) {
        for (uint32_t w = 0; w < GC_OBJS_PER_PAGE / 64; w++) {
            uint64_t alloc = page->alloc_bitmap[w];
            uint64_t mark  = page->mark_bitmap[w];
            /* Count objects that are both allocated and marked */
            uint64_t live = alloc & mark;
            while (live) {
                gc->stats.bytes_live += page->obj_size > 0 ? page->obj_size : GC_MIN_OBJECT_SIZE;
                gc->stats.object_count++;
                live &= live - 1; /* clear lowest set bit */
            }
        }
        page = page->next;
    }

    /* Count live large objects */
    GC_LargeObj* lobj = gc->large_list;
    while (lobj) {
        if (lobj->header.size_and_flags & GC_FLAG_MARKED) {
            size_t sz = (lobj->header.size_and_flags >> 4) * GC_PAGE_SIZE;
            gc->stats.bytes_live += sz;
            gc->stats.object_count++;
        }
        lobj = lobj->next;
    }
}

/* ================================================================
 * Mark Stack Overflow (stub — Phase 2 enhancement)
 *
 * When the grey stack overflows, we fall back to a pointer-reversal
 * (Deutsch-Schorr-Waite) algorithm. Not yet implemented for MVP.
 * ================================================================ */

/* Stub: extend grey stack or fall back to recursion */
