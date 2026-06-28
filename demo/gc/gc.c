/**
 * GC Core — Lifecycle, STW Protocol, Type Registration
 */

#include "gc_internal.h"
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * Lifecycle
 * ================================================================ */

GC_Instance* gc_create(pal_t* pal, const GC_Allocator* allocator, size_t heap_size) {
    GC_Instance* gc = (GC_Instance*)allocator->alloc(allocator->ctx, sizeof(GC_Instance));
    if (!gc) return NULL;
    memset(gc, 0, sizeof(GC_Instance));
    if (gc_init(gc, pal, allocator, heap_size) != 0) {
        allocator->free(allocator->ctx, gc);
        return NULL;
    }
    return gc;
}

int gc_init(GC_Instance* gc, pal_t* pal, const GC_Allocator* allocator, size_t heap_size) {
    if (!gc || !allocator) return -1;

    memset(gc, 0, sizeof(GC_Instance));
    gc->pal = pal;
    gc->allocator = *allocator;

    /* STW protocol primitives */
    gc->stw_mutex = pal_mutex_create(pal);
    if (!gc->stw_mutex) return -1;

    gc->stw_cond = pal_cond_create(pal);
    if (!gc->stw_cond) {
        pal_mutex_destroy(gc->stw_mutex);
        return -1;
    }

    /* Mark stack (pre-allocated via allocator to avoid recursive OOM) */
    gc->mark_stack_capacity = GC_MARK_STACK_SIZE / sizeof(void*);
    {
        size_t sz = gc->mark_stack_capacity * sizeof(void*);
        gc->mark_stack = (void**)gc->allocator.alloc(gc->allocator.ctx, sz);
        if (gc->mark_stack) memset(gc->mark_stack, 0, sz);
        else { pal_cond_destroy(gc->stw_cond); pal_mutex_destroy(gc->stw_mutex); return -1; }
    }

    /* Grey stack (same size as mark stack) */
    gc->grey_stack_capacity = gc->mark_stack_capacity;
    {
        size_t sz = gc->grey_stack_capacity * sizeof(void*);
        gc->grey_stack = (void**)gc->allocator.alloc(gc->allocator.ctx, sz);
        if (gc->grey_stack) memset(gc->grey_stack, 0, sz);
        else {
            gc->allocator.free(gc->allocator.ctx, gc->mark_stack);
            pal_cond_destroy(gc->stw_cond); pal_mutex_destroy(gc->stw_mutex);
            return -1;
        }
    }

    gc->stats.heap_size = heap_size;
    gc->gc_threshold = 0.75;
    gc->gc_trigger_bytes = (size_t)((double)heap_size * gc->gc_threshold);

    /* STW protocol initial state */
    pal_atomic_store(&gc->safepoint_request, 0);
    pal_atomic_store(&gc->threads_in_wait, 0);
    pal_atomic_store(&gc->total_threads, 0);
    pal_atomic_store(&gc->gc_generation_counter, 0);
    pal_atomic_store(&gc->oom_flagged, 0);

    gc->initialized = true;
    return 0;
}

void gc_destroy(GC_Instance* gc) {
    if (!gc) return;

    /* Note: does NOT free managed objects — the pool is released separately.
     * Only frees GC internal working memory. */

    if (gc->mark_stack) gc->allocator.free(gc->allocator.ctx, gc->mark_stack);
    if (gc->grey_stack) gc->allocator.free(gc->allocator.ctx, gc->grey_stack);
    if (gc->card_table) gc->allocator.free(gc->allocator.ctx, gc->card_table);

    pal_cond_destroy(gc->stw_cond);
    pal_mutex_destroy(gc->stw_mutex);

    /* Free page metadata */
    GC_PageMeta* page = gc->page_list;
    while (page) {
        GC_PageMeta* next = page->next;
        gc->allocator.free(gc->allocator.ctx, page);
        page = next;
    }

    /* Free root entries */
    GC_RootEntry* root = gc->root_list;
    while (root) {
        GC_RootEntry* next = root->next;
        gc->allocator.free(gc->allocator.ctx, root);
        root = next;
    }

    gc->initialized = false;
}

/* ================================================================
 * Type Registration
 * ================================================================ */

void gc_register_type(GC_Instance* gc, const GC_TypeDescriptor* desc) {
    if (!gc || !desc || desc->type_id >= GC_MAX_TYPES) return;
    gc->type_descriptors[desc->type_id] = (GC_TypeDescriptor*)desc;
}

/* ================================================================
 * Root Scanner Registration
 * ================================================================ */

void gc_register_root_scanner(GC_Instance* gc, GC_RootScanner scanner, void* vm_context) {
    if (!gc) return;
    gc->root_scanner = scanner;
    gc->root_scanner_ctx = vm_context;
}

/* ================================================================
 * Root Management
 * ================================================================ */

void gc_add_root(GC_Instance* gc, void* obj) {
    if (!gc || !obj) return;
    GC_RootEntry* entry = (GC_RootEntry*)gc->allocator.alloc(gc->allocator.ctx, sizeof(GC_RootEntry));
    if (!entry) return;
    memset(entry, 0, sizeof(GC_RootEntry));
    entry->obj = obj;
    entry->next = gc->root_list;
    gc->root_list = entry;
}

void gc_remove_root(GC_Instance* gc, void* obj) {
    if (!gc || !obj) return;
    GC_RootEntry** curr = &gc->root_list;
    while (*curr) {
        if ((*curr)->obj == obj) {
            GC_RootEntry* dead = *curr;
            *curr = dead->next;
            gc->allocator.free(gc->allocator.ctx, dead);
            return;
        }
        curr = &(*curr)->next;
    }
}

/* ================================================================
 * STW Protocol — Two-Phase Generation Counter Barrier
 *
 * Eliminates the TOCTOU race in BASE-PLAN's simple flag approach.
 * Each mutator carries a safepoint_generation counter.
 * Mutators that arrive after the GC finishes see request == 0 and skip.
 * ================================================================ */

uint32_t gc_safepoint_request(GC_Instance* gc) {
    return pal_atomic_load(&gc->safepoint_request);
}

bool gc_is_in_progress(GC_Instance* gc) {
    return pal_atomic_load(&gc->safepoint_request) != 0;
}

void gc_safepoint_enter(GC_Instance* gc, volatile uint32_t* thread_generation) {
    uint32_t req = pal_atomic_load(&gc->safepoint_request);

    /* No STW in progress, or this thread already responded */
    if (req == 0 || *thread_generation == req) {
        return;
    }

    /* Record that we're responding to this GC generation */
    *thread_generation = req;

    /* Last-thread-signals pattern: last mutator to arrive wakes the GC */
    uint32_t prev = pal_atomic_fetch_sub(&gc->threads_in_wait, 1);
    if (prev == 1) {
        /* We were the last thread — wake the GC */
        pal_mutex_lock(gc->stw_mutex);
        pal_cond_signal(gc->stw_cond);
        pal_mutex_unlock(gc->stw_mutex);
    }

    /* Wait for GC to finish (while-loop guards against spurious wakeup) */
    pal_mutex_lock(gc->stw_mutex);
    while (pal_atomic_load(&gc->safepoint_request) == req) {
        pal_cond_wait(gc->stw_cond, gc->stw_mutex);
    }
    pal_mutex_unlock(gc->stw_mutex);
}

void gc_thread_register(GC_Instance* gc) {
    pal_atomic_inc(&gc->total_threads);
}

void gc_thread_unregister(GC_Instance* gc) {
    pal_atomic_dec(&gc->total_threads);
}

void gc_thread_enter_blocking(GC_Instance* gc) {
    /* Thread entering blocking state (mutex wait, I/O).
     * Decrement total_threads so GC doesn't wait for us.
     * If there's a STW in progress, we need to account for that too. */
    uint32_t req = pal_atomic_load(&gc->safepoint_request);
    if (req != 0) {
        /* STW in progress — we're leaving the runnable set.
         * If we were counted, we need to decrement threads_in_wait. */
        pal_atomic_fetch_sub(&gc->threads_in_wait, 1);
    }
    pal_atomic_dec(&gc->total_threads);
}

void gc_thread_leave_blocking(GC_Instance* gc) {
    pal_atomic_inc(&gc->total_threads);
    /* Check if there's a pending STW we need to respond to */
    uint32_t req = pal_atomic_load(&gc->safepoint_request);
    if (req != 0) {
        /* STW is in progress — we need to participate.
         * The GC will see total_threads increased and wait.
         * We'll hit a SafePoint soon enough. */
    }
}

/* ================================================================
 * Trigger STW
 * ================================================================ */

bool gc_trigger_stw(GC_Instance* gc) {
    if (!gc->initialized) return false;

    /* Allocate a new GC generation number */
    uint32_t gen = pal_atomic_inc(&gc->gc_generation_counter);

    /* Record start time */
    gc->last_gc_start_time = pal_time_us();

    /* Set the safepoint request — mutators will see this at SafePoints */
    pal_atomic_store(&gc->safepoint_request, gen);

    /* Set the countdown: total_threads mutators need to stop */
    uint32_t total = pal_atomic_load(&gc->total_threads);
    pal_atomic_store(&gc->threads_in_wait, total);

    /* If there are no mutator threads, we can proceed directly */
    if (total == 0) {
        gc_mark_phase(gc);
        gc_sweep_phase(gc);
        pal_atomic_store(&gc->safepoint_request, 0);

        uint64_t elapsed = pal_time_us() - gc->last_gc_start_time;
        gc->stats.last_gc_time_us = elapsed;
        gc->stats.total_gc_time_us += elapsed;
        if (elapsed > gc->stats.max_pause_us) gc->stats.max_pause_us = elapsed;
        gc->stats.gc_count++;

        return true;
    }

    /* Wait for all mutators to arrive at SafePoints */
    pal_mutex_lock(gc->stw_mutex);
    while (pal_atomic_load(&gc->threads_in_wait) > 0) {
        pal_cond_wait(gc->stw_cond, gc->stw_mutex);
    }
    pal_mutex_unlock(gc->stw_mutex);

    /* All threads are paused — run the GC cycle */
    gc_mark_phase(gc);
    gc_sweep_phase(gc);

    /* Process finalizers */
    gc_process_finalizers(gc);

    /* Clear the request — mutators will see this and exit their wait loops */
    pal_atomic_store(&gc->safepoint_request, 0);

    /* Wake all mutators */
    pal_cond_broadcast(gc->stw_cond);

    /* Update statistics */
    uint64_t elapsed = pal_time_us() - gc->last_gc_start_time;
    gc->stats.last_gc_time_us = elapsed;
    gc->stats.total_gc_time_us += elapsed;
    if (elapsed > gc->stats.max_pause_us) gc->stats.max_pause_us = elapsed;
    gc->stats.gc_count++;
    gc->stats.explicit_gc++;

    /* Reset triggers */
    gc->stats.bytes_freed = 0;  /* Will be accumulated during sweep */
    gc->stats.bytes_live = 0;
    gc->bytes_since_last_gc = 0;
    pal_atomic_store(&gc->oom_flagged, 0);

    return true;
}

size_t gc_force(GC_Instance* gc) {
    if (!gc) return 0;
    size_t before = gc->stats.bytes_allocated;
    gc_trigger_stw(gc);
    return before - gc->stats.bytes_allocated;
}

/* ================================================================
 * Proactive Trigger Check
 * ================================================================ */

bool gc_should_trigger(GC_Instance* gc) {
    if (!gc) return false;

    /* OOM warning from PHMAS */
    if (pal_atomic_load(&gc->oom_flagged)) return true;

    /* Byte allocation threshold exceeded */
    if (gc->bytes_since_last_gc >= gc->gc_trigger_bytes) return true;

    return false;
}

void gc_set_threshold(GC_Instance* gc, double threshold) {
    if (!gc) return;
    if (threshold < 0.1) threshold = 0.1;
    if (threshold > 0.95) threshold = 0.95;
    gc->gc_threshold = threshold;
    gc->gc_trigger_bytes = (size_t)((double)gc->stats.heap_size * threshold);
}

/* ================================================================
 * OOM Warning
 * ================================================================ */

void gc_oom_warning(void* ctx) {
    GC_Instance* gc = (GC_Instance*)ctx;
    if (gc) {
        pal_atomic_store(&gc->oom_flagged, 1);
    }
}

/* PHMAS-compatible callback bridge (signature: void(phmas_t*, size_t, const char*)) */
void gc_oom_warning_inner(void* heap, size_t remaining_gap, const char* reason) {
    (void)remaining_gap;
    (void)reason;
    /* Walk through registered GC instances — for MVP, store a singleton */
    /* In a real implementation, we'd have a registry. For now, the VM
     * creates the GC and the callback is wired in vm_create. */
    /* Since PHMAS doesn't pass a context pointer in its callback,
     * we need a different approach. Use a simple static pointer. */
    extern GC_Instance* gc_oom_singleton;
    if (gc_oom_singleton) {
        pal_atomic_store(&gc_oom_singleton->oom_flagged, 1);
    }
    (void)heap;
}

/* Singleton for OOM callback (set by VM during init) */
GC_Instance* gc_oom_singleton = NULL;

/* ================================================================
 * Page Management
 * ================================================================ */

GC_PageMeta* gc_find_page(GC_Instance* gc, void* ptr) {
    if (!gc || !ptr) return NULL;
    uint8_t* addr = (uint8_t*)ptr;
    GC_PageMeta* page = gc->page_list;
    while (page) {
        uint8_t* page_start = page->page_start;
        if (addr >= page_start && addr < page_start + GC_PAGE_SIZE) {
            return page;
        }
        page = page->next;
    }
    return NULL;
}

GC_PageMeta* gc_register_page(GC_Instance* gc, uint8_t* page_start, uint32_t obj_size) {
    GC_PageMeta* page = (GC_PageMeta*)gc->allocator.alloc(gc->allocator.ctx, sizeof(GC_PageMeta));
    if (!page) return NULL;
    memset(page, 0, sizeof(GC_PageMeta));

    page->page_start = page_start;
    page->obj_size = obj_size;
    page->page_index = gc->total_pages++;

    /* Prepend to global page list */
    page->next = gc->page_list;
    gc->page_list = page;

    gc->stats.page_count++;
    return page;
}

uint32_t gc_slot_index(GC_PageMeta* page, void* obj) {
    if (!page || !obj) return 0;
    uintptr_t offset = (uintptr_t)((uint8_t*)obj - page->page_start);
    if (page->obj_size > 0) {
        return (uint32_t)(offset / page->obj_size);
    }
    return (uint32_t)(offset / GC_MIN_OBJECT_SIZE);
}

GC_LargeObj* gc_find_large(GC_Instance* gc, void* ptr) {
    if (!gc || !ptr) return NULL;
    GC_LargeObj* lobj = gc->large_list;
    while (lobj) {
        if (gc_object(&lobj->header) == ptr) return lobj;
        lobj = lobj->next;
    }
    return NULL;
}

/* ================================================================
 * Grey Stack (iterative marking)
 * ================================================================ */

void gc_grey_push(GC_Instance* gc, void* obj) {
    if (!gc || !obj) return;
    if (gc->grey_stack_tail >= gc->grey_stack_capacity) {
        /* Grey stack overflow — resize or fall back to recursion */
        return;
    }
    gc->grey_stack[gc->grey_stack_tail++] = obj;
}

void* gc_grey_pop(GC_Instance* gc) {
    if (!gc || gc->grey_stack_head >= gc->grey_stack_tail) return NULL;
    return gc->grey_stack[gc->grey_stack_head++];
}
