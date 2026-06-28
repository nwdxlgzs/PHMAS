/**
 * VM Thread Management
 *
 * OS-thread-based execution model (MVP). Each VM thread maps 1:1 to an
 * OS thread. Thread lifecycle, SafePoint integration, and root scanning
 * for the GC are all handled here.
 *
 * Future: Phase 6+ introduces M:N hybrid scheduling.
 */

#include "vm.h"
#include "opcodes.h"
#include "compiler.h"
#include "../gc/gc_internal.h"
#include "../../include/phmas/phmas.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ================================================================
 * Forward declarations from dispatch.c
 * ================================================================ */

extern VM_Thread* vm_thread_create(VM_Instance* vm, uint32_t id);
extern void vm_thread_destroy(VM_Thread* thread);
extern int  vm_thread_execute(VM_Thread* thread, ObjFunc* func);

/* Forward declarations for object types */
typedef struct ObjFunc    ObjFunc;
typedef struct ObjClosure ObjClosure;
typedef struct ObjString  ObjString;
typedef struct ObjArray   ObjArray;
typedef struct ObjMap     ObjMap;

/* GC_Header is at (char*)this - sizeof(GC_Header).
 * The _gc_type_tag field below is a TYPE TAG ONLY — it is NOT the real GC header. */
struct ObjString {
    GC_Header _gc_type_tag;
    uint32_t  len;
    uint32_t  hash;
    char      data[];
};

/* GC_Header is at (char*)this - sizeof(GC_Header).
 * The _gc_type_tag field below is a TYPE TAG ONLY — it is NOT the real GC header. */
struct ObjFunc {
    GC_Header   _gc_type_tag;
    uint32_t    arity;
    uint32_t    code_count;
    uint32_t*   code;
    uint32_t    const_count;
    Value*      constants;
    ObjString*  name;
    uint32_t    upvalue_count;
};

/* ================================================================
 * Thread entry point
 * ================================================================ */

typedef struct {
    VM_Instance* vm;
    VM_Thread*   thread;
    ObjFunc*     func;
    uint32_t     arg_count;
    Value*       args;       /* args to copy onto new thread stack */
} ThreadEntry;

static void vm_thread_entry(void* arg) {
    ThreadEntry* entry = (ThreadEntry*)arg;
    VM_Thread* thread = entry->thread;

    /* Copy arguments onto the new thread's stack */
    if (entry->args && entry->arg_count > 0) {
        for (uint32_t i = 0; i < entry->arg_count; i++) {
            *thread->sp++ = entry->args[i];
        }
    }

    /* Execute the function */
    int result = vm_thread_execute(thread, entry->func);

    /* Cleanup */
    thread->state = THREAD_TERMINATED;

    (void)result;
    /* Result is discarded for detached threads; joinable threads
     * store it for later retrieval. */
}

/* ================================================================
 * Thread creation
 * ================================================================ */

VM_Thread* vm_spawn_thread(VM_Instance* vm, ObjFunc* func) {
    return vm_spawn_thread_with_args(vm, func, 0, NULL);
}

VM_Thread* vm_spawn_thread_with_args(VM_Instance* vm, ObjFunc* func,
                                      uint32_t arg_count, const Value* args) {
    if (!vm || !func) return NULL;

    pal_mutex_lock(vm->thread_registry_lock);

    /* Find a free slot */
    uint32_t slot = 0;
    for (; slot < 256; slot++) {
        if (vm->threads[slot] == NULL) break;
    }
    if (slot >= 256) {
        pal_mutex_unlock(vm->thread_registry_lock);
        return NULL;
    }

    /* Create the VM thread */
    uint32_t thread_id = vm->thread_count + 1;
    VM_Thread* thread = vm_thread_create(vm, thread_id);
    if (!thread) {
        pal_mutex_unlock(vm->thread_registry_lock);
        return NULL;
    }

    vm->threads[slot] = thread;
    vm->thread_count++;
    if (vm->thread_count > vm->stats.peak_thread_count) {
        vm->stats.peak_thread_count = vm->thread_count;
    }

    pal_mutex_unlock(vm->thread_registry_lock);

    /* Prepare thread entry from PHMAS pool */
    ThreadEntry* entry = (ThreadEntry*)phmas_malloc(
        (phmas_t*)vm->allocator.ctx, sizeof(ThreadEntry));
    if (!entry) {
        pal_mutex_lock(vm->thread_registry_lock);
        vm->threads[slot] = NULL;
        vm->thread_count--;
        pal_mutex_unlock(vm->thread_registry_lock);
        vm_thread_destroy(thread);
        return NULL;
    }
    memset(entry, 0, sizeof(ThreadEntry));
    entry->vm = vm;
    entry->thread = thread;
    entry->func = func;

    /* Copy args into the entry (they'll be copied onto the thread stack in vm_thread_entry) */
    if (arg_count > 0 && args) {
        entry->arg_count = arg_count;
        entry->args = (Value*)phmas_malloc(
            (phmas_t*)vm->allocator.ctx, arg_count * sizeof(Value));
        if (entry->args) {
            memcpy(entry->args, args, arg_count * sizeof(Value));
        }
    }

    /* Create the OS thread */
    thread->os_thread = pal_thread_create(vm->pal, vm_thread_entry, entry,
                                          vm->config.thread_stack_size);
    if (!thread->os_thread) {
        phmas_free((phmas_t*)vm->allocator.ctx, entry);
        pal_mutex_lock(vm->thread_registry_lock);
        vm->threads[slot] = NULL;
        vm->thread_count--;
        pal_mutex_unlock(vm->thread_registry_lock);
        vm_thread_destroy(thread);
        return NULL;
    }

    thread->state = THREAD_RUNNING;
    return thread;
}

/* ================================================================
 * Join a thread
 * ================================================================ */

void vm_join_thread(VM_Instance* vm, VM_Thread* thread) {
    if (!vm || !thread) return;

    pal_thread_join(thread->os_thread);

    /* Remove from registry */
    pal_mutex_lock(vm->thread_registry_lock);
    for (uint32_t i = 0; i < 256; i++) {
        if (vm->threads[i] == thread) {
            vm->threads[i] = NULL;
            vm->thread_count--;
            break;
        }
    }
    pal_mutex_unlock(vm->thread_registry_lock);

    vm_thread_destroy(thread);
}

/* ================================================================
 * SafePoint — state save/restore
 * ================================================================ */

void vm_thread_save_state(VM_Thread* thread) {
    /* State is already in thread->ip, thread->sp, thread->fp.
     * The compiler ensures SafePoints only occur at positions where
     * all GC roots on the stack are in consistent locations.
     *
     * For the MVP, thread register state is implicit in the struct fields
     * that the dispatch loop updates continuously. No explicit save needed.
     */
    (void)thread;
}

void vm_thread_restore_state(VM_Thread* thread) {
    /* State is restored automatically when the dispatch loop resumes.
     * thread->ip, thread->sp, and thread->fp were preserved during STW.
     */
    (void)thread;
}

/* ================================================================
 * GC Root Scanning — Thread Stack
 *
 * Called by vm_scan_roots during GC mark phase. Walks every Value
 * on the active thread stack and marks each GC-managed pointer.
 * ================================================================ */

void vm_thread_scan_stack(GC_Instance* gc, VM_Thread* thread) {
    if (!gc || !thread) return;
    if (thread->state == THREAD_TERMINATED) return;

    /* Scan the operand stack: from stack bottom to sp */
    Value* bottom = thread->stack;
    Value* top = thread->sp;

    for (Value* slot = bottom; slot < top; slot++) {
        if (val_is_gc_managed(*slot)) {
            gc_mark_object(gc, slot->as_obj);
        }
    }

    /* Scan call frame locals */
    /* The frame locals are a subset of the stack, so scanning the
     * full stack above also covers all frame locals.
     *
     * However, we also need to mark the closure objects for each frame,
     * since they are GC-managed and not necessarily referenced from the stack.
     */
    for (uint32_t i = 0; i < thread->frame_count && i < 256; i++) {
        if (thread->frames[i].closure) {
            gc_mark_object(gc, (char*)thread->frames[i].closure + sizeof(GC_Header));
        }
    }
}

/* ================================================================
 * Update vm_scan_roots in vm.c to scan thread stacks
 *
 * This is a more complete version that replaces the stub in vm.c.
 * Called by the GC during mark phase.
 * ================================================================ */

void vm_scan_roots_full(GC_Instance* gc, void* vm_context) {
    VM_Instance* vm = (VM_Instance*)vm_context;
    if (!vm || !gc) return;

    /* 1. Mark global variables — scan GC-managed values in globals table */
    for (uint32_t i = 0; i < vm->global_count; i++) {
        if (val_is_gc_managed(vm->global_values[i])) {
            gc_mark_object(gc, vm->global_values[i].as_obj);
        }
    }

    /* 2. Scan each registered thread's stack */
    pal_mutex_lock(vm->thread_registry_lock);
    for (uint32_t i = 0; i < 256; i++) {
        VM_Thread* thread = vm->threads[i];
        if (!thread) continue;
        vm_thread_scan_stack(gc, thread);
    }
    pal_mutex_unlock(vm->thread_registry_lock);

    /* 3. Native function handles are not GC-managed */
}

/* ================================================================
 * Thread ID helper
 * ================================================================ */

uint32_t vm_thread_id(VM_Thread* thread) {
    return thread ? thread->id : 0;
}

/* ================================================================
 * Active thread count (for GC STW accounting)
 * ================================================================ */

uint32_t vm_active_thread_count(VM_Instance* vm) {
    if (!vm) return 0;
    uint32_t count = 0;
    pal_mutex_lock(vm->thread_registry_lock);
    for (uint32_t i = 0; i < 256; i++) {
        if (vm->threads[i] && vm->threads[i]->state == THREAD_RUNNING) {
            count++;
        }
    }
    pal_mutex_unlock(vm->thread_registry_lock);
    return count;
}
