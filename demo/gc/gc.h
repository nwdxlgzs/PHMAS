/**
 * GC — Garbage Collector Public Interface
 *
 * Mark-Sweep GC with STW (Stop-The-World) safe-point protocol.
 * Built on top of PHMAS via a vtable allocator interface.
 * All GC internal allocations go through the allocator vtable (PHMAS-backed).
 */

#ifndef GC_H
#define GC_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "../pal/pal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declarations */
typedef struct GC_Instance GC_Instance;
typedef struct GC_TypeDescriptor GC_TypeDescriptor;
typedef struct GC_Stats GC_Stats;

/* ================================================================
 * GC Allocator VTable
 *
 * Abstracts the memory backend (PHMAS, system malloc, or mock).
 * The GC never calls phmas_* directly — it goes through this vtable.
 * The GC also uses this vtable for its OWN internal allocations
 * (mark stack, page metadata, root entries, etc.).
 * ================================================================ */

typedef struct {
    void*  (*alloc)         (void* ctx, size_t size);
    void*  (*alloc_aligned) (void* ctx, size_t alignment, size_t size);
    void   (*free)          (void* ctx, void* ptr);
    void*  (*mmap)          (void* ctx, void* hint, size_t len, int prot, int flags, int fd, int64_t offset);
    int    (*munmap)        (void* ctx, void* addr, size_t len);
    void*  (*mremap)        (void* ctx, void* old_addr, size_t old_len, size_t new_len, int flags);
    size_t (*usable_size)   (void* ctx, void* ptr);
    void   (*get_stats)     (void* ctx, void* stats_out);
    void*  ctx;  /* Points to phmas_t* or mock context */
} GC_Allocator;

/* ================================================================
 * GC Type Descriptor
 *
 * Registered by the VM at initialization. Tells the GC which byte
 * offsets within an object hold GC-managed pointers.
 *
 * Two tracing mechanisms:
 * 1. Fixed-offset pointers: pointer_offsets[] array
 * 2. Custom tracer: for dynamic containers (arrays, maps, closures)
 *    Set GC_TYPE_HAS_CUSTOM_TRACER flag and provide custom_tracer.
 *    The custom tracer receives (gc, obj) and should call gc_mark_object
 *    for each GC-managed pointer within the container.
 * ================================================================ */

/* Type descriptor flags */
#define GC_TYPE_HAS_CUSTOM_TRACER 0x0001

/* Custom object tracer — for containers with dynamic children.
 * Called during mark phase AFTER fixed-offset pointer fields are traced.
 * `obj` is the user object pointer (past the GC_Header). */
typedef void (*GC_ObjTracer)(GC_Instance* gc, void* obj);

struct GC_TypeDescriptor {
    uint32_t type_id;
    const char* type_name;
    uint16_t pointer_offset_count;
    uint16_t flags;                  /* GC_TYPE_HAS_CUSTOM_TRACER, etc. */
    GC_ObjTracer custom_tracer;      /* for dynamic containers (arrays, maps, closures) */
    /* Flexible array: pointer_offsets[pointer_offset_count] */
    uint16_t pointer_offsets[];
};

/* ================================================================
 * GC Header
 *
 * Placed immediately before every GC-managed object.
 * 16 bytes — must stay 16-byte aligned for PHMAS compatibility.
 * ================================================================ */

/* Flag bits in size_and_flags[3:0] */
#define GC_FLAG_MARKED         0x01
#define GC_FLAG_PINNED         0x02
#define GC_FLAG_HAS_FINALIZER  0x04
#define GC_FLAG_IS_MMAP        0x08

typedef struct GC_Header {
    uint64_t size_and_flags;   /* [63:4] object size in 16B units, [3:0] flags */
    uint32_t type_id;          /* maps to GC_TypeDescriptor */
    uint32_t mmap_length;      /* only valid when GC_FLAG_IS_MMAP: original mmap page count */
} GC_Header;

/* Compile-time size check — must be 16 bytes */
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(GC_Header) == 16, "GC_Header must be 16 bytes");
#endif

/* ================================================================
 * GC Statistics
 * ================================================================ */

struct GC_Stats {
    /* Capacity */
    size_t   heap_size;
    size_t   bytes_allocated;
    size_t   bytes_live;
    size_t   bytes_freed;
    uint32_t object_count;
    uint32_t page_count;
    uint32_t large_object_count;

    /* Timing */
    uint64_t last_gc_time_us;
    uint64_t total_gc_time_us;
    uint64_t max_pause_us;

    /* Triggers */
    uint32_t gc_count;
    uint32_t alloc_failure_gc;
    uint32_t threshold_gc;
    uint32_t explicit_gc;

    /* Effectiveness */
    double   survival_ratio;
    size_t   fragmentation_bytes;
};

/* ================================================================
 * GC Callbacks (registered by VM)
 * ================================================================ */

/**
 * Root scanner: called during GC mark phase to find all root objects.
 * The VM should iterate all threads' stacks and the global variable table,
 * calling gc_mark_object() for each GC-managed pointer found.
 */
typedef void (*GC_RootScanner)(GC_Instance* gc, void* vm_context);

/* ================================================================
 * GC Lifecycle API
 * ================================================================ */

/** Create a new GC instance. Allocated through the allocator vtable. */
GC_Instance* gc_create(pal_t* pal, const GC_Allocator* allocator, size_t heap_size);

/** Initialize a GC instance (zero external allocation variant). */
int gc_init(GC_Instance* gc, pal_t* pal, const GC_Allocator* allocator, size_t heap_size);

/** Destroy a GC instance. Frees internal working memory via allocator but NOT managed objects. */
void gc_destroy(GC_Instance* gc);

/** Register a type descriptor. Must be called before any object of this type is allocated. */
void gc_register_type(GC_Instance* gc, const GC_TypeDescriptor* desc);

/** Register the VM's root scanner callback. */
void gc_register_root_scanner(GC_Instance* gc, GC_RootScanner scanner, void* vm_context);

/* ================================================================
 * GC Allocation API (called by VM)
 * ================================================================ */

/** Allocate a GC-managed object. Returns pointer PAST the GC_Header. */
void* gc_alloc(GC_Instance* gc, size_t size, uint32_t type_id);

/** Allocate a GC-managed object via mmap (page-aligned, zero metadata). */
void* gc_alloc_mmap(GC_Instance* gc, size_t size, uint32_t type_id);

/** Register an object as a GC root (pinned, won't be collected). */
void gc_add_root(GC_Instance* gc, void* obj);

/** Unregister a GC root. */
void gc_remove_root(GC_Instance* gc, void* obj);

/* ================================================================
 * GC Mark API (called by VM root scanner and type tracers)
 * ================================================================ */

/** Mark an object as reachable. Safe to call with NULL. */
void gc_mark_object(GC_Instance* gc, void* obj);

/** Mark an object pointer if non-NULL (convenience for custom tracers). */
void gc_mark_value(GC_Instance* gc, void* obj);

/* ================================================================
 * GC Trigger API
 * ================================================================ */

/** Explicitly trigger a full STW GC cycle. Returns bytes freed. */
size_t gc_force(GC_Instance* gc);

/** Check if a GC is currently in progress. */
bool gc_is_in_progress(GC_Instance* gc);

/** Get the current safepoint request generation (0 = no STW). */
uint32_t gc_safepoint_request(GC_Instance* gc);

/** Enter STW — called by mutator threads at SafePoints. Blocks until GC completes. */
void gc_safepoint_enter(GC_Instance* gc, volatile uint32_t* thread_generation);

/** Called when a thread enters/exits a blocking state (mutex wait, I/O).
 *  Threads in blocking state are excluded from the STW thread count. */
void gc_thread_enter_blocking(GC_Instance* gc);
void gc_thread_leave_blocking(GC_Instance* gc);

/** Register/unregister a thread with the GC's thread count. */
void gc_thread_register(GC_Instance* gc);
void gc_thread_unregister(GC_Instance* gc);

/* ================================================================
 * GC OOM Integration
 * ================================================================ */

/** OOM warning callback — VM should trigger GC soon. */
void gc_oom_warning(void* ctx);

/** Set the GC trigger threshold (0.0–1.0, default 0.75). */
void gc_set_threshold(GC_Instance* gc, double threshold);

/* ================================================================
 * GC Statistics
 * ================================================================ */

/** Get GC statistics. */
void gc_get_stats(GC_Instance* gc, GC_Stats* out);

/* ================================================================
 * Helpers
 * ================================================================ */

/** Get the GC_Header from an object pointer. */
static inline GC_Header* gc_header(void* obj) {
    return (GC_Header*)((char*)obj - sizeof(GC_Header));
}

/** Get the object pointer from a GC_Header. */
static inline void* gc_object(GC_Header* header) {
    return (void*)((char*)header + sizeof(GC_Header));
}

/** Get object size in bytes from flags field. */
static inline size_t gc_object_size(GC_Header* header) {
    return (size_t)((header->size_and_flags >> 4) * 16);
}

#ifdef __cplusplus
}
#endif

#endif /* GC_H */
