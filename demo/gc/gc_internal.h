/**
 * GC Internal Data Structures
 *
 * NOT exposed to the VM — the VM only sees gc.h.
 */

#ifndef GC_INTERNAL_H
#define GC_INTERNAL_H

#include "gc.h"

/* ================================================================
 * Page-level tracking (for Slab objects)
 *
 * Instead of a flat intrusive linked list (BASE-PLAN's approach),
 * we use per-page bitmaps. Objects from phmas_malloc (small/medium)
 * are tracked by page; large (mmap) objects get individual entries.
 * ================================================================ */

#define GC_PAGE_SIZE       4096
#define GC_MIN_OBJECT_SIZE 16
#define GC_OBJS_PER_PAGE   (GC_PAGE_SIZE / GC_MIN_OBJECT_SIZE)  /* 256 */

/* Thresholds for allocation routing */
#define GC_LARGE_THRESHOLD  2048    /* ≥ this: PHMAS large path */
#define GC_HUGE_THRESHOLD   (64 * 1024)  /* ≥ this: PHMAS mmap path */

/* Mark stack: pre-allocated working memory to avoid recursive GC/OOM */
#define GC_MARK_STACK_SIZE (1024 * 1024)  /* 1 MB, ~128K pointers */

typedef struct GC_PageMeta {
    uint64_t alloc_bitmap[GC_OBJS_PER_PAGE / 64];  /* 1 = allocated */
    uint64_t mark_bitmap[GC_OBJS_PER_PAGE / 64];   /* 1 = marked */
    uint32_t obj_size;          /* uniform object size for this page, 0 = mixed */
    uint32_t alloc_count;       /* number of allocated slots */
    struct GC_PageMeta* next;   /* global page linked list */
    uint8_t* page_start;        /* page base address within pool */
    uint32_t page_index;        /* page index for debugging */
} GC_PageMeta;

/* ================================================================
 * Large object list (mmap-backed objects)
 * ================================================================ */

typedef struct GC_LargeObj {
    GC_Header header;
    struct GC_LargeObj* next;
} GC_LargeObj;

/* ================================================================
 * Root registration
 * ================================================================ */

#define GC_MAX_ROOTS 256

typedef struct GC_RootEntry {
    void* obj;
    struct GC_RootEntry* next;
} GC_RootEntry;

/* ================================================================
 * GC Instance
 * ================================================================ */

#define GC_MAX_TYPES 256

struct GC_Instance {
    /* PAL instance for thread/sync primitives */
    pal_t* pal;

    /* Backend allocator */
    GC_Allocator allocator;

    /* Object tracking */
    GC_PageMeta* page_list;        /* all slab pages */
    GC_LargeObj* large_list;       /* all large (mmap) objects */
    uint32_t total_pages;
    uint32_t total_large_objs;

    /* Type descriptors */
    GC_TypeDescriptor* type_descriptors[GC_MAX_TYPES];

    /* Roots */
    GC_RootEntry* root_list;

    /* VM callback */
    GC_RootScanner root_scanner;
    void* root_scanner_ctx;

    /* STW protocol — Two-Phase Generation Counter Barrier */
    pal_atomic32_t safepoint_request;    /* current GC generation, 0 = no STW */
    pal_atomic32_t threads_in_wait;      /* threads that have reached SafePoint */
    pal_atomic32_t total_threads;        /* registered mutator threads */
    pal_atomic32_t gc_generation_counter;/* monotonically increasing GC gen */
    pal_mutex_t*   stw_mutex;
    pal_cond_t*    stw_cond;

    /* Mark work memory (pre-allocated at init) */
    void** mark_stack;
    uint32_t mark_stack_capacity;
    uint32_t mark_stack_top;

    /* Grey set for iterative marking */
    void** grey_stack;
    uint32_t grey_stack_capacity;
    uint32_t grey_stack_head;
    uint32_t grey_stack_tail;

    /* OOM integration */
    pal_atomic32_t oom_flagged;

    /* Configuration */
    double gc_threshold;          /* heap occupancy threshold to trigger GC */
    size_t bytes_since_last_gc;   /* bytes allocated since last collection */
    size_t gc_trigger_bytes;      /* trigger GC when bytes_since_last_gc exceeds this */

    /* Statistics */
    GC_Stats stats;
    uint64_t last_gc_start_time;

    /* Finalizer queue */
    GC_Header* finalizer_queue;

    /* Card table for remembered set (Phase 6+) */
    uint8_t* card_table;
    size_t   card_table_size;

    /* State */
    bool initialized;
};

/* ================================================================
 * Internal helpers
 * ================================================================ */

/** Find or create the PageMeta for the page containing `ptr`. */
GC_PageMeta* gc_find_page(GC_Instance* gc, void* ptr);

/** Register a new page. */
GC_PageMeta* gc_register_page(GC_Instance* gc, uint8_t* page_start, uint32_t obj_size);

/** Get the slot index of `obj` within its page. */
uint32_t gc_slot_index(GC_PageMeta* page, void* obj);

/** Check if a pointer is tracked by the large object list. */
GC_LargeObj* gc_find_large(GC_Instance* gc, void* ptr);

/** Mark phase: trace from roots. */
void gc_mark_phase(GC_Instance* gc);

/** Sweep phase: free unreachable objects. */
void gc_sweep_phase(GC_Instance* gc);

/** Push onto grey stack. */
void gc_grey_push(GC_Instance* gc, void* obj);

/** Pop from grey stack. Returns NULL if empty. */
void* gc_grey_pop(GC_Instance* gc);

/** Trace all pointers within `obj` using its type descriptor. */
void gc_trace_object(GC_Instance* gc, void* obj, uint32_t type_id);

/** Trigger STW protocol. Returns true if we actually ran GC. */
bool gc_trigger_stw(GC_Instance* gc);

/** Check if GC should be triggered proactively. */
bool gc_should_trigger(GC_Instance* gc);

/** Process the finalizer queue. */
void gc_process_finalizers(GC_Instance* gc);

#endif /* GC_INTERNAL_H */
