/**
 * VM Core — Lifecycle, Allocation, Root Scanning
 */

#include "vm.h"
#include "compiler.h"
#include "../gc/gc_internal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* For PHMAS integration — include relative to parent */
#include "../../include/phmas/phmas.h"

/* phmas_t is opaque in phmas.h; actual sizeof(phmas_t) is ~200 bytes.
 * We reserve a full page (4096) to keep the arena page-aligned:
 * phmas_init requires page alignment for its pg↔addr calculations. */
#define PHMAS_HEAP_META_SIZE 4096

/* Forward declarations for ObjFunc (defined in dispatch.c / natives.c) */
typedef struct ObjString ObjString;
typedef struct ObjFunc {
    GC_Header       header;
    uint32_t        arity;
    uint32_t        code_count;
    uint32_t*       code;
    uint32_t        const_count;
    Value*          constants;
    ObjString*      name;
    uint32_t        upvalue_count;
} ObjFunc;

/* From dispatch.c */
extern VM_Thread* vm_thread_create(VM_Instance* vm, uint32_t id);
extern void       vm_thread_destroy(VM_Thread* thread);
extern int        vm_thread_execute(VM_Thread* thread, ObjFunc* func);

/* From thread.c */
extern void       vm_thread_scan_stack(GC_Instance* gc, VM_Thread* thread);

/* OOM bridge: PHMAS calls this → forwards to GC */
static void vm_oom_bridge(phmas_t* h, size_t remaining_gap, const char* reason) {
    (void)h; (void)remaining_gap; (void)reason;
    extern GC_Instance* gc_oom_singleton;
    if (gc_oom_singleton) {
        pal_atomic_store(&gc_oom_singleton->oom_flagged, 1);
    }
}

/* ================================================================
 * PHMAS-backed GC Allocator
 * ================================================================ */

static void* phmas_alloc(void* ctx, size_t size) {
    return phmas_malloc((phmas_t*)ctx, size);
}

static void* phmas_alloc_aligned(void* ctx, size_t alignment, size_t size) {
    return phmas_aligned_alloc((phmas_t*)ctx, alignment, size);
}

static void phmas_free_wrap(void* ctx, void* ptr) {
    phmas_free((phmas_t*)ctx, ptr);
}

static void* phmas_mmap_wrap(void* ctx, void* hint, size_t len, int prot, int flags, int fd, int64_t offset) {
    (void)fd; (void)offset;
    return phmas_mmap((phmas_t*)ctx, hint, len, prot, flags, 0, 0);
}

static int phmas_munmap_wrap(void* ctx, void* addr, size_t len) {
    return phmas_munmap((phmas_t*)ctx, addr, len);
}

static void* phmas_mremap_wrap(void* ctx, void* old_addr, size_t old_len, size_t new_len, int flags) {
    return phmas_mremap((phmas_t*)ctx, old_addr, old_len, new_len, flags);
}

static size_t phmas_usable_wrap(void* ctx, void* ptr) {
    return phmas_usable_size((phmas_t*)ctx, ptr);
}

static void phmas_stats_wrap(void* ctx, void* out) {
    phmas_stats((phmas_t*)ctx, (phmas_stats_t*)out);
}

static GC_Allocator make_phmas_allocator(phmas_t* heap) {
    GC_Allocator a;
    a.alloc         = phmas_alloc;
    a.alloc_aligned = phmas_alloc_aligned;
    a.free          = phmas_free_wrap;
    a.mmap          = phmas_mmap_wrap;
    a.munmap        = phmas_munmap_wrap;
    a.mremap        = phmas_mremap_wrap;
    a.usable_size   = phmas_usable_wrap;
    a.get_stats     = phmas_stats_wrap;
    a.ctx           = heap;
    return a;
}

/* ================================================================
 * VM Lifecycle
 * ================================================================ */

static void vm_default_config(VM_Config* config) {
    memset(config, 0, sizeof(VM_Config));
    config->heap_size           = 64 * 1024 * 1024;  /* 64 MB */
    config->thread_stack_size   = 128 * 1024;        /* 128 KB per thread */
    config->nursery_size        = 0;                 /* disabled */
    config->gc_threshold        = 0.75;
    config->safepoint_interval  = 200;
    config->enable_debug        = false;
}

/* Forward declaration */
void vm_register_types(VM_Instance* vm);

VM_Instance* vm_create_with_config(void* pool_base, size_t pool_size, const VM_Config* config) {
    /* Minimum: 1 page metadata + arena(2 meta + 1 data + 1 gap) = ~20KB */
    if (!pool_base || pool_size < 20 * 1024) return NULL;

    /* Embed phmas_t at the start of the memory pool.
     * The first PHMAS_HEAP_META_SIZE bytes of pool_base hold the PHMAS
     * metadata; the remainder is the allocatable region.
     * This enables true multi-VM support — each VM instance carries its own
     * phmas_t inside its own pool, zero external allocation. */
    phmas_t* heap = (phmas_t*)pool_base;
    if (phmas_init(heap, (char*)pool_base + PHMAS_HEAP_META_SIZE,
                   pool_size - PHMAS_HEAP_META_SIZE, 4096, NULL) != 0) {
        return NULL;
    }

    /* Create PAL instance (routes thread/mutex/cond allocs through PHMAS) */
    pal_t* pal = pal_create(heap);

    /* Allocate VM_Instance from the PHMAS pool */
    VM_Instance* vm = (VM_Instance*)phmas_malloc(heap, sizeof(VM_Instance));
    if (!vm) {
        pal_destroy(pal);
        phmas_destroy(heap);
        return NULL;
    }
    memset(vm, 0, sizeof(VM_Instance));
    memset(vm->native_hash, 0xFF, sizeof(vm->native_hash));
    vm->pal = pal;

    /* Copy configuration */
    if (config) {
        vm->config = *config;
    } else {
        vm_default_config(&vm->config);
    }
    vm->pool_base = pool_base;
    vm->pool_size = pool_size;

    /* Set up OOM callback chain */
    extern GC_Instance* gc_oom_singleton;
    gc_oom_singleton = NULL;  /* will be set after GC creation */
    phmas_set_oom_callback(heap, vm_oom_bridge);

    /* Create GC Allocator vtable */
    GC_Allocator allocator = make_phmas_allocator(heap);

    /* Create GC instance (allocated through the allocator vtable → PHMAS) */
    vm->gc = gc_create(pal, &allocator, pool_size);
    if (!vm->gc) {
        pal_destroy(pal);
        phmas_destroy(heap);
        return NULL;
    }
    gc_oom_singleton = vm->gc;

    vm->allocator = allocator;
    gc_set_threshold(vm->gc, vm->config.gc_threshold);

    /* Create synchronization primitives */
    vm->thread_registry_lock = pal_mutex_create(pal);
    vm->global_lock = pal_mutex_create(pal);
    if (!vm->thread_registry_lock || !vm->global_lock) {
        gc_destroy(vm->gc);
        pal_destroy(pal);
        phmas_destroy(heap);
        return NULL;
    }

    /* Register type descriptors with GC (allocated from PHMAS pool) */
    vm_register_types(vm);

    /* Register root scanner */
    gc_register_root_scanner(vm->gc, vm_scan_roots, vm);

    /* Register built-in natives */
    vm_register_natives(vm);

    vm->initialized = true;
    return vm;
}

VM_Instance* vm_create(void* pool_base, size_t pool_size) {
    return vm_create_with_config(pool_base, pool_size, NULL);
}

void vm_destroy(VM_Instance* vm) {
    if (!vm) return;

    vm->running = false;
    vm->initialized = false;

    /* Get heap before destroying GC */
    phmas_t* heap = (phmas_t*)vm->allocator.ctx;

    /* Destroy GC (frees its internal allocator-backed structures) */
    gc_destroy(vm->gc);

    /* Destroy PAL primitives */
    pal_mutex_destroy(vm->thread_registry_lock);
    pal_mutex_destroy(vm->global_lock);

    /* Destroy PAL instance (frees itself via PHMAS) */
    pal_destroy(vm->pal);

    /* Free VM_Instance via PHMAS, then destroy PHMAS metadata.
     * heap is embedded in pool_base — phmas_destroy zeroes metadata
     * but does not free it (phmas_init semantic). */
    if (heap) {
        phmas_free(heap, vm);
        phmas_destroy(heap);
        /* heap is part of pool_base — caller owns the pool, do not free */
    }
    extern GC_Instance* gc_oom_singleton;
    gc_oom_singleton = NULL;
}

/* ================================================================
 * Allocation Helpers
 * ================================================================ */

void* vm_alloc_object(VM_Instance* vm, size_t size, uint32_t type_id) {
    if (!vm || !vm->gc) return NULL;
    void* obj = gc_alloc(vm->gc, size, type_id);
    if (obj) {
        vm->stats.objects_allocated++;
    }
    return obj;
}

/* ================================================================
 * Native Registration
 * ================================================================ */

/* ================================================================
 * Native name hashing — O(1) lookup via 256-slot hash table.
 * DJB2 hash reduced to uint8_t, linear-probed.
 * ================================================================ */

static uint8_t hash_name(const char* name, uint32_t len) {
    uint32_t h = 5381;
    for (uint32_t i = 0; i < len; i++)
        h = ((h << 5) + h) + (unsigned char)name[i];
    return (uint8_t)(h & 0xFF);
}

int vm_register_native(VM_Instance* vm, const char* name, NativeFunc func) {
    if (!vm || !name || !func) return -1;
    if (vm->native_count >= 255) return -1;

    uint32_t idx = vm->native_count++;
    vm->natives[idx] = func;

    /* Insert into hash table — linear probe until empty slot */
    uint32_t nlen = (uint32_t)strlen(name);
    uint8_t h = hash_name(name, nlen);
    while (vm->native_hash[h] != 0xFF)
        h = (uint8_t)((h + 1) & 0xFF);
    vm->native_hash[h] = (uint8_t)idx;

    return (int)idx;
}

int vm_find_native(VM_Instance* vm, const char* name) {
    if (!vm || !name) return -1;

    uint32_t nlen = (uint32_t)strlen(name);
    uint8_t h = hash_name(name, nlen);

    for (int i = 0; i < 256; i++) {
        if (vm->native_hash[h] == 0xFF) return -1;
        uint32_t idx = vm->native_hash[h];
        if (vm->native_names && vm->native_names[idx] &&
            strcmp(vm->native_names[idx], name) == 0) {
            return (int)idx;
        }
        h = (uint8_t)((h + 1) & 0xFF);
    }
    return -1;
}

/** Like vm_find_native but matches only the first `len` chars of `name`.
 *  Needed because parser token starts are not null-terminated. */
int vm_find_native_n(VM_Instance* vm, const char* name, uint32_t len) {
    if (!vm || !name || len == 0) return -1;

    uint8_t h = hash_name(name, len);

    for (int i = 0; i < 256; i++) {
        if (vm->native_hash[h] == 0xFF) return -1;
        uint32_t idx = vm->native_hash[h];
        if (vm->native_names && vm->native_names[idx]) {
            size_t nlen = strlen(vm->native_names[idx]);
            if (nlen == len && memcmp(vm->native_names[idx], name, len) == 0) {
                return (int)idx;
            }
        }
        h = (uint8_t)((h + 1) & 0xFF);
    }
    return -1;
}

/* ================================================================
 * Globals
 * ================================================================ */

int vm_global_slot(VM_Instance* vm, const char* name) {
    if (!vm || !name || !name[0]) return -1;
    return vm_global_slot_n(vm, name, (uint32_t)strlen(name));
}

int vm_global_slot_n(VM_Instance* vm, const char* name, uint32_t len) {
    if (!vm || !name || len == 0) return -1;

    /* Linear search for existing global (match by length + memcmp) */
    for (uint32_t i = 0; i < vm->global_count; i++) {
        if (vm->global_names[i]) {
            size_t nlen = strlen(vm->global_names[i]);
            if (nlen == len && memcmp(vm->global_names[i], name, len) == 0) {
                return (int)i;
            }
        }
    }

    /* Create new global slot — copy the name into PHMAS-managed memory */
    if (vm->global_count >= MAX_GLOBALS) return -1;
    phmas_t* heap = (phmas_t*)vm->allocator.ctx;
    char* name_copy = (char*)phmas_malloc(heap, len + 1);
    if (!name_copy) return -1;
    memcpy(name_copy, name, len);
    name_copy[len] = '\0';

    uint32_t slot = vm->global_count++;
    vm->global_names[slot] = name_copy;
    vm->global_values[slot] = val_nil();
    return (int)slot;
}

/* ================================================================
 * GC Root Scanner
 *
 * Called by the GC during the mark phase. Iterates all VM threads'
 * stacks and the global variable table, marking every GC-managed
 * pointer reachable from roots.
 * ================================================================ */

void vm_scan_roots(GC_Instance* gc, void* vm_context) {
    VM_Instance* vm = (VM_Instance*)vm_context;
    if (!vm || !gc) return;

    /* 1. Scan global variables — mark GC-managed values in the globals table */
    for (uint32_t i = 0; i < vm->global_count; i++) {
        if (val_is_gc_managed(vm->global_values[i])) {
            gc_mark_object(gc, vm->global_values[i].as_obj);
        }
    }

    /* 2. Scan each thread's stack (calls vm_thread_scan_stack from thread.c) */
    pal_mutex_lock(vm->thread_registry_lock);
    for (uint32_t i = 0; i < 256; i++) {
        VM_Thread* thread = vm->threads[i];
        if (!thread) continue;
        vm_thread_scan_stack(gc, thread);
    }
    pal_mutex_unlock(vm->thread_registry_lock);

    /* 3. Native function objects are not GC-managed — they're C function pointers */
}

/* ================================================================
 * FuncProto → ObjFunc conversion
 *
 * Allocates a GC-managed ObjFunc with inline code + constants.
 * The caller's FuncProto (calloc'd) is freed separately.
 * ================================================================ */

static ObjFunc* funcproto_to_objfunc(VM_Instance* vm, FuncProto* fp) {
    if (!vm || !fp || fp->code_count == 0) return NULL;

    /* Recursively convert nested protos first */
    ObjFunc** nested_funcs = NULL;
    if (fp->nested_count > 0) {
        nested_funcs = (ObjFunc**)calloc(fp->nested_count, sizeof(ObjFunc*));
        for (uint32_t i = 0; i < fp->nested_count; i++) {
            nested_funcs[i] = funcproto_to_objfunc(vm, fp->nested[i]);
        }
    }

    /* Allocate ObjFunc + code + constants as one GC object.
     * The TYPE_FUNC custom tracer scans constants[] for GC pointers;
     * code[] is raw uint32_t and never traced. */
    size_t code_bytes   = fp->code_count * sizeof(uint32_t);
    size_t const_bytes  = fp->const_count * sizeof(Value);
    size_t total        = sizeof(ObjFunc) + code_bytes + const_bytes;

    ObjFunc* func = (ObjFunc*)vm_alloc_object(vm, total, 7 /* TYPE_FUNC */);
    if (!func) { free(nested_funcs); return NULL; }

    func->arity         = fp->arity;
    func->code_count    = fp->code_count;
    func->const_count   = fp->const_count;
    func->upvalue_count = fp->upvalue_count;
    func->name          = NULL; /* top-level script has no name */

    /* Inline code array immediately after ObjFunc */
    func->code = (uint32_t*)(func + 1);
    memcpy(func->code, fp->code, code_bytes);

    /* Inline constants after code */
    func->constants = (Value*)((char*)(func + 1) + code_bytes);
    memcpy(func->constants, fp->constants, const_bytes);

    /* Replace VAL_FUNC markers in constants with actual ObjFunc pointers.
     * The parser stored VAL_FUNC with nested_index in as_obj for OP_CLOSURE.
     * All GC-managed objects store as_obj = (char*)real_ptr + sizeof(GC_Header),
     * so that dispatch's uniform (char*)as_obj - sizeof(GC_Header) round-trips
     * back to the real GC-header-aligned pointer.  Same convention as
     * val_obj(VAL_STRING, s + sizeof(GC_Header)) for strings, etc. */
    if (nested_funcs) {
        for (uint32_t i = 0; i < fp->const_count; i++) {
            if (func->constants[i].type == VAL_FUNC) {
                uint32_t nested_idx = (uint32_t)(uintptr_t)func->constants[i].as_obj;
                if (nested_idx < fp->nested_count && nested_funcs[nested_idx]) {
                    /* +sizeof(GC_Header) matches the convention used by every
                     * other GC-managed type (ObjString, ObjArray, etc.) so that
                     * dispatch's (char*)as_obj - sizeof(GC_Header) round-trips
                     * back to the correct struct pointer. */
                    func->constants[i] = val_obj(VAL_FUNC,
                        (char*)nested_funcs[nested_idx] + sizeof(GC_Header));
                }
            }
        }
        free(nested_funcs);
    }

    return func;
}

/* ================================================================
 * Execute Proto (for pre-compiled bytecode / -r flag)
 * ================================================================ */

int vm_execute_proto(VM_Instance* vm, FuncProto* proto) {
    if (!vm || !proto || proto->code_count == 0) return 1;

    ObjFunc* func = funcproto_to_objfunc(vm, proto);

    /* Free the transient FuncProto.  When loaded from bytecode
     * (vm_load_bytecode), all fields are PHMAS-allocated, so we use
     * phmas_free — NOT funcproto_free (which assumes libc calloc).
     * The name may point to a static literal ("<script>"); skip it
     * in that case (heuristic: name != "<script>"). */
    {
        phmas_t* heap = (phmas_t*)vm->allocator.ctx;
        if (proto->name && strcmp(proto->name, "<script>") != 0)
            phmas_free(heap, (void*)proto->name);
        if (proto->code)   phmas_free(heap, proto->code);
        if (proto->constants) phmas_free(heap, proto->constants);
        phmas_free(heap, proto);
    }

    if (!func) return 1;

    VM_Thread* thread = vm_thread_create(vm, 1);
    if (!thread) return 1;

    int result = vm_thread_execute(thread, func);
    vm_thread_destroy(thread);
    return result;
}

/* ================================================================
 * Execute Source
 * ================================================================ */

int vm_execute_string(VM_Instance* vm, const char* source, const char* filename) {
    if (!vm || !source) return 1;

    /* Compile */
    Compiler compiler;
    compiler_init(&compiler, vm, source, filename ? filename : "<string>");

    FuncProto* proto = compiler_compile(&compiler);
    if (!proto || compiler.had_error) {
        if (proto) funcproto_free(proto);
        return 1;
    }

    /* Convert compiler output to GC-managed ObjFunc */
    ObjFunc* func = funcproto_to_objfunc(vm, proto);
    funcproto_free(proto);
    if (!func) return 1;

    /* Create a VM thread and execute */
    VM_Thread* thread = vm_thread_create(vm, 1);
    if (!thread) return 1;

    int result = vm_thread_execute(thread, func);
    vm_thread_destroy(thread);
    return result;
}

int vm_execute_file(VM_Instance* vm, const char* path) {
    if (!vm || !path) return 1;

    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Error: cannot open file '%s'\n", path);
        return 1;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    /* Use PHMAS for file buffer (temporary, freed after compile) */
    phmas_t* heap = (phmas_t*)vm->allocator.ctx;
    char* source = (char*)phmas_malloc(heap, (size_t)size + 1);
    if (!source) { fclose(f); return 1; }

    size_t nread = fread(source, 1, (size_t)size, f);
    source[nread] = '\0';
    fclose(f);

    int result = vm_execute_string(vm, source, path);
    phmas_free(heap, source);
    return result;
}
