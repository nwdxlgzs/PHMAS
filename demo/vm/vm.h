/**
 * VM — Virtual Machine Public Interface
 *
 * Bytecode VM with Mark-Sweep GC, multi-threaded execution (OS threads),
 * and SafePoint-based STW protocol.
 */

#ifndef VM_H
#define VM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "value.h"
#include "../gc/gc.h"
#include "../pal/pal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declarations */
typedef struct VM_Instance VM_Instance;
typedef struct VM_Thread VM_Thread;
typedef struct VM_Config VM_Config;
typedef struct VM_Stats VM_Stats;
typedef struct ObjFunc ObjFunc;
typedef struct FuncProto FuncProto;

/* ================================================================
 * Native Function Type
 * ================================================================ */

typedef bool (*NativeFunc)(VM_Instance* vm, VM_Thread* thread, int nargs);

/* ================================================================
 * VM Configuration
 * ================================================================ */

struct VM_Config {
    size_t heap_size;           /* PHMAS pool size (default 64MB) */
    size_t thread_stack_size;   /* per-thread operand stack (default 128KB in Values) */
    size_t nursery_size;        /* nursery size for generational GC (Phase 6+, 0=disabled) */
    double gc_threshold;        /* GC trigger threshold (default 0.75) */
    uint32_t safepoint_interval; /* long basic block safepoint interval (default 200) */
    bool enable_debug;          /* enable line tracking and debug hooks */
};

/* ================================================================
 * VM Statistics
 * ================================================================ */

struct VM_Stats {
    uint64_t instructions_executed;
    uint64_t objects_allocated;
    uint32_t peak_thread_count;
    uint32_t panics;
    uint64_t total_gc_pause_us;
};

/* ================================================================
 * VM Thread
 *
 * OS-thread-based execution unit. Stack, instruction pointer,
 * call frames, and STW protocol state.
 * ================================================================ */

/* Forward declarations for call frame */
typedef struct ObjClosure ObjClosure;

typedef struct CallFrame {
    ObjClosure* closure;
    uint8_t*    ip;
    Value*      sp_base;
    Value*      locals;
    uint32_t    local_count;
    struct CallFrame* prev;
} CallFrame;

#define MAX_CALL_FRAMES 256

struct VM_Thread {
    uint32_t         id;
    pal_thread_t*    os_thread;
    VM_Instance*     vm;

    /* Bytecode execution state */
    uint8_t*         ip;
    Value*           sp;
    Value*           stack;
    uint32_t         stack_size;
    CallFrame*       fp;
    CallFrame        frames[MAX_CALL_FRAMES];
    uint32_t         frame_count;

    /* STW protocol */
    pal_atomic32_t   safepoint_generation;
    int              state;  /* 0=running, 1=waiting, 2=safepoint, 3=blocked, 4=terminated */

    /* Exception handling */
    uint8_t*         catch_handler_ip;     /* ip to jump to on throw (landing pad) */
    Value*           catch_handler_sp;     /* sp to restore on throw */
    uint32_t         catch_handler_frames; /* frame count to restore on throw */
    bool             has_catch_handler;    /* whether a handler is registered */
};

/* Thread states */
#define THREAD_RUNNING     0
#define THREAD_WAITING     1
#define THREAD_SAFEPOINT   2
#define THREAD_BLOCKED     3
#define THREAD_TERMINATED  4

/* ================================================================
 * VM Instance
 * ================================================================ */

struct VM_Instance {
    /* Platform abstraction */
    pal_t*       pal;               /* PAL instance (PHMAS-backed) */

    /* Memory management */
    GC_Instance* gc;                /* bound GC instance */
    void*        pool_base;         /* PHMAS memory pool base */
    size_t       pool_size;         /* total pool size */
    GC_Allocator allocator;         /* GC backend vtable */

    /* Threads */
    VM_Thread*   threads[256];      /* thread registry */
    uint32_t     thread_count;
    pal_mutex_t* thread_registry_lock;

    /* Globals — simple fixed-size table (MVP) */
    #define MAX_GLOBALS 256
    Value        global_values[MAX_GLOBALS];
    const char*  global_names[MAX_GLOBALS];
    uint32_t     global_count;
    pal_mutex_t* global_lock;

    /* Natives */
    NativeFunc   natives[256];
    const char** native_names;
    uint32_t     native_count;
    uint8_t      native_hash[256];  /* hash→index table (0xFF = empty) */

    /* Type descriptors (registered with GC at init) */
    GC_TypeDescriptor* type_descs[256];

    /* Compilation cache */
    /* ... Phase 3+ */

    /* Source map (for error backtraces) */
    /* ... */

    /* Configuration */
    VM_Config    config;

    /* Statistics */
    VM_Stats     stats;

    /* State */
    bool         initialized;
    bool         running;
};

/* ================================================================
 * VM Lifecycle
 * ================================================================ */

/** Create a VM instance with default configuration. */
VM_Instance* vm_create(void* pool_base, size_t pool_size);

/** Create a VM instance with custom configuration. */
VM_Instance* vm_create_with_config(void* pool_base, size_t pool_size, const VM_Config* config);

/** Destroy the VM instance. */
void vm_destroy(VM_Instance* vm);

/** Register a native function. Returns its index, or -1 on error. */
int vm_register_native(VM_Instance* vm, const char* name, NativeFunc func);

/** Look up a native function by name. Returns -1 if not found. */
int vm_find_native(VM_Instance* vm, const char* name);

/** Like vm_find_native but matches only first `len` chars (for non-null-terminated tokens). */
int vm_find_native_n(VM_Instance* vm, const char* name, uint32_t len);

/** Look up or create a global variable slot. */
int vm_global_slot(VM_Instance* vm, const char* name);

/** Like vm_global_slot but for non-null-terminated token names. */
int vm_global_slot_n(VM_Instance* vm, const char* name, uint32_t len);

/* ================================================================
 * VM Execution
 * ================================================================ */

/** Compile and execute a source string in the main thread. Returns exit code. */
int vm_execute_string(VM_Instance* vm, const char* source, const char* filename);

/** Compile and execute a file. Returns exit code. */
int vm_execute_file(VM_Instance* vm, const char* path);

/** Dump compiled bytecode to .pdc file. VM instance is needed for global var names. Returns 0 on success. */
int vm_dump_bytecode(VM_Instance* vm, FuncProto* proto, const char* path);

/** Load compiled bytecode from .pdc file. Returns FuncProto or NULL. */
FuncProto* vm_load_bytecode(VM_Instance* vm, const char* path);

/** Execute a compiled FuncProto directly (for -r flag). Returns exit code. */
int vm_execute_proto(VM_Instance* vm, FuncProto* proto);

/* ================================================================
 * VM Internal (exposed for cross-module use)
 * ================================================================ */

/** Register all built-in native functions with the VM. */
void vm_register_natives(VM_Instance* vm);

/** Spawn a new VM thread to execute a function. */
VM_Thread* vm_spawn_thread(VM_Instance* vm, struct ObjFunc* func);

/** Spawn a new VM thread with arguments passed to the function. */
VM_Thread* vm_spawn_thread_with_args(VM_Instance* vm, struct ObjFunc* func,
                                      uint32_t arg_count, const Value* args);

/** Join a spawned thread. */
void vm_join_thread(VM_Instance* vm, VM_Thread* thread);

/** Panic the current thread with an error message. Never returns. */
void vm_panic(VM_Instance* vm, VM_Thread* thread, const char* format, ...);

/** Allocate a GC-managed object of the given type. */
void* vm_alloc_object(VM_Instance* vm, size_t size, uint32_t type_id);

/** GC root scanner callback (registered with GC). */
void vm_scan_roots(GC_Instance* gc, void* vm_context);

#ifdef __cplusplus
}
#endif

#endif /* VM_H */
