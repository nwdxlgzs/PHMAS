/**
 * VM Native (Built-in) Functions
 *
 * All built-in functions registered with the VM at initialization.
 * Each native receives (VM_Instance*, VM_Thread*, nargs) and
 * returns true on success, false on error (panic already called).
 *
 * Stack convention on entry:
 *   The top `nargs` values on the operand stack are arguments.
 *   The function should pop all args, execute, and push the result (if any).
 *
 * Native functions are NOT GC-managed — they are C function pointers.
 */

#include "vm.h"
#include "opcodes.h"
#include "compiler.h"
#include "../gc/gc_internal.h"
#include "../../include/phmas/phmas.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

/* ================================================================
 * Object type forward declarations (shared with dispatch.c)
 * ================================================================ */

typedef struct ObjString  ObjString;
typedef struct ObjArray   ObjArray;
typedef struct ObjMap     ObjMap;
typedef struct ObjFunc    ObjFunc;
typedef struct ObjClosure ObjClosure;
typedef struct ObjMutex   ObjMutex;
typedef struct ObjThread  ObjThread;
typedef struct ObjUpvalue ObjUpvalue;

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
struct ObjArray {
    GC_Header _gc_type_tag;
    uint32_t  length;
    uint32_t  capacity;
    Value*    elements;
};

/* GC_Header is at (char*)this - sizeof(GC_Header).
 * The _gc_type_tag field below is a TYPE TAG ONLY — it is NOT the real GC header. */
struct ObjMap {
    GC_Header _gc_type_tag;
    uint32_t  count;
    uint32_t  capacity;
    uint32_t  tombstones;
    Value     entries[];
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

/* GC_Header is at (char*)this - sizeof(GC_Header).
 * The _gc_type_tag field below is a TYPE TAG ONLY — it is NOT the real GC header. */
struct ObjMutex {
    GC_Header   _gc_type_tag;
    pal_mutex_t* mutex;
};

/* GC_Header is at (char*)this - sizeof(GC_Header).
 * The _gc_type_tag field below is a TYPE TAG ONLY — it is NOT the real GC header. */
struct ObjThread {
    GC_Header   _gc_type_tag;
    VM_Thread*  vm_thread;
};

/* ================================================================
 * Type IDs
 * ================================================================ */

#define TYPE_STRING  4
#define TYPE_ARRAY   5
#define TYPE_MAP     6
#define TYPE_FUNC    7
#define TYPE_MUTEX   9
#define TYPE_THREAD  10

/* ================================================================
 * Helpers: get objects from Value
 * ================================================================ */

static inline ObjString* as_string(Value v) {
    if (v.type != VAL_STRING || !v.as_obj) return NULL;
    return (ObjString*)((char*)v.as_obj - sizeof(GC_Header));
}

static inline ObjArray* as_array(Value v) {
    if (v.type != VAL_ARRAY || !v.as_obj) return NULL;
    return (ObjArray*)((char*)v.as_obj - sizeof(GC_Header));
}

static inline ObjMap* as_map(Value v) {
    if (v.type != VAL_MAP || !v.as_obj) return NULL;
    return (ObjMap*)((char*)v.as_obj - sizeof(GC_Header));
}

static inline ObjFunc* as_func(Value v) {
    if (v.type != VAL_FUNC || !v.as_obj) return NULL;
    return (ObjFunc*)((char*)v.as_obj - sizeof(GC_Header));
}

static inline ObjMutex* as_mutex(Value v) {
    if (v.type != VAL_MUTEX || !v.as_obj) return NULL;
    return (ObjMutex*)((char*)v.as_obj - sizeof(GC_Header));
}

static inline ObjThread* as_thread(Value v) {
    if (v.type != VAL_THREAD || !v.as_obj) return NULL;
    return (ObjThread*)((char*)v.as_obj - sizeof(GC_Header));
}

/* ================================================================
 * Stack helpers for natives
 * ================================================================ */

/* Stack helpers shared with dispatch.c */
extern void  push(VM_Thread* thread, Value v);
extern Value pop(VM_Thread* thread);
extern Value peek(VM_Thread* thread, int distance);

/* ================================================================
 * Object allocation from dispatch.c
 * ================================================================ */

extern ObjString* objstring_alloc_vm(VM_Instance* vm, const char* chars, uint32_t len);
extern ObjArray*  objarray_alloc_vm(VM_Instance* vm, uint32_t init_cap);
extern ObjMap*    objmap_alloc_vm(VM_Instance* vm, uint32_t init_cap);

/* Thread spawning from thread.c */
extern VM_Thread* vm_spawn_thread(VM_Instance* vm, ObjFunc* func);
extern VM_Thread* vm_spawn_thread_with_args(VM_Instance* vm, ObjFunc* func,
                                             uint32_t arg_count, const Value* args);
extern void       vm_join_thread(VM_Instance* vm, VM_Thread* thread);
extern void       vm_thread_scan_stack(GC_Instance* gc, VM_Thread* thread);
extern uint32_t   vm_thread_id(VM_Thread* thread);

/* PHMAS-backed temp buffer helpers (replaces malloc/free for natives) */
static inline void* native_temp_alloc(VM_Instance* vm, size_t sz) {
    phmas_t* heap = (phmas_t*)vm->allocator.ctx;
    return phmas_malloc(heap, sz);
}
static inline void native_temp_free(VM_Instance* vm, void* p) {
    phmas_t* heap = (phmas_t*)vm->allocator.ctx;
    phmas_free(heap, p);
}

/* ================================================================
 * I/O Functions
 * ================================================================ */

/** Internal: write values to stdout. */
static void write_values(VM_Thread* thread, int nargs) {
    for (int i = 0; i < nargs; i++) {
        Value v = peek(thread, nargs - 1 - i);
        switch (v.type) {
            case VAL_NIL:
                fputs("nil", stdout);
                break;
            case VAL_BOOL:
                fputs(v.as_bool ? "true" : "false", stdout);
                break;
            case VAL_INT:
                fprintf(stdout, "%lld", (long long)v.as_int);
                break;
            case VAL_FLOAT:
                fprintf(stdout, "%g", v.as_float);
                break;
            case VAL_STRING: {
                ObjString* s = as_string(v);
                if (s) fwrite(s->data, 1, s->len, stdout);
                break;
            }
            default:
                fprintf(stdout, "<%s>", val_type_name(v.type));
                break;
        }
        if (i < nargs - 1) fputc(' ', stdout);
    }
}

/** print(...args) — print to stdout, space-separated, NO trailing newline. */
static bool native_print(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm;
    write_values(thread, nargs);
    fflush(stdout);
    for (int i = 0; i < nargs; i++) pop(thread);
    push(thread, val_nil());
    return true;
}

/** println(...args) — print with trailing newline. */
static bool native_println(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm;
    write_values(thread, nargs);
    fputc('\n', stdout);
    fflush(stdout);
    for (int i = 0; i < nargs; i++) pop(thread);
    push(thread, val_nil());
    return true;
}

/** read_line() → string — read one line from stdin (blocking, no newline). */
static bool native_read_line(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)nargs;

    char buf[4096];
    if (!fgets(buf, (int)sizeof(buf), stdin)) {
        /* EOF or error */
        push(thread, val_nil());
        return true;
    }

    /* Strip trailing newline */
    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1] == '\n') {
        buf[--len] = '\0';
    }
    if (len > 0 && buf[len - 1] == '\r') {
        buf[--len] = '\0';
    }

    ObjString* s = objstring_alloc_vm(vm, buf, (uint32_t)len);
    if (!s) {
        push(thread, val_nil());
        return true;
    }

    push(thread, val_obj(VAL_STRING, (char*)s + sizeof(GC_Header)));
    return true;
}

/* ================================================================
 * Type Conversion Functions
 * ================================================================ */

/** str(x) → string */
static bool native_str(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        push(thread, val_nil());
        return true;
    }

    Value v = peek(thread, 0);
    pop(thread);

    char buf[512];
    switch (v.type) {
        case VAL_NIL:
            strcpy(buf, "nil");
            break;
        case VAL_BOOL:
            strcpy(buf, v.as_bool ? "true" : "false");
            break;
        case VAL_INT:
            snprintf(buf, sizeof(buf), "%lld", (long long)v.as_int);
            break;
        case VAL_FLOAT:
            snprintf(buf, sizeof(buf), "%g", v.as_float);
            break;
        case VAL_STRING: {
            /* Already a string — return as-is */
            push(thread, v);
            return true;
        }
        default:
            snprintf(buf, sizeof(buf), "<%s>", val_type_name(v.type));
            break;
    }

    size_t len = strlen(buf);
    if (len > UINT32_MAX) len = UINT32_MAX;
    ObjString* s = objstring_alloc_vm(vm, buf, (uint32_t)len);
    if (!s) {
        push(thread, val_nil());
        return true;
    }
    push(thread, val_obj(VAL_STRING, (char*)s + sizeof(GC_Header)));
    return true;
}

/** int(x) → int */
static bool native_int(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm;
    if (nargs < 1) { push(thread, val_int(0)); return true; }

    Value v = peek(thread, 0);
    pop(thread);

    switch (v.type) {
        case VAL_INT:
            push(thread, v);
            break;
        case VAL_FLOAT:
            push(thread, val_int((int64_t)v.as_float));
            break;
        case VAL_STRING: {
            ObjString* s = as_string(v);
            if (s) {
                char tmp[256];
                uint32_t len = s->len < 255 ? s->len : 255;
                if (len > UINT32_MAX) len = UINT32_MAX;
                memcpy(tmp, s->data, len);
                tmp[len] = '\0';
                push(thread, val_int(strtoll(tmp, NULL, 0)));
            } else {
                push(thread, val_int(0));
            }
            break;
        }
        case VAL_BOOL:
            push(thread, val_int(v.as_bool ? 1 : 0));
            break;
        default:
            push(thread, val_int(0));
            break;
    }
    return true;
}

/** float(x) → float */
static bool native_float(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm;
    if (nargs < 1) { push(thread, val_float(0.0)); return true; }

    Value v = peek(thread, 0);
    pop(thread);

    switch (v.type) {
        case VAL_INT:
            push(thread, val_float((double)v.as_int));
            break;
        case VAL_FLOAT:
            push(thread, v);
            break;
        case VAL_STRING: {
            ObjString* s = as_string(v);
            if (s) {
                char tmp[256];
                uint32_t len = s->len < 255 ? s->len : 255;
                if (len > UINT32_MAX) len = UINT32_MAX;
                memcpy(tmp, s->data, len);
                tmp[len] = '\0';
                push(thread, val_float(strtod(tmp, NULL)));
            } else {
                push(thread, val_float(0.0));
            }
            break;
        }
        default:
            push(thread, val_float(0.0));
            break;
    }
    return true;
}

/** typeof(x) → string */
static bool native_typeof(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) { push(thread, val_nil()); return true; }

    Value v = peek(thread, 0);
    pop(thread);

    const char* tn = val_type_name(v.type);
    size_t len = strlen(tn);
    if (len > UINT32_MAX) len = UINT32_MAX;
    ObjString* s = objstring_alloc_vm(vm, tn, (uint32_t)len);
    if (!s) {
        push(thread, val_nil());
        return true;
    }
    push(thread, val_obj(VAL_STRING, (char*)s + sizeof(GC_Header)));
    return true;
}

/* ================================================================
 * Array / Map Functions
 * ================================================================ */

/** len(x) → int */
static bool native_len(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm;
    if (nargs < 1) { push(thread, val_int(-1)); return true; }

    Value v = peek(thread, 0);
    pop(thread);

    switch (v.type) {
        case VAL_STRING: {
            ObjString* s = as_string(v);
            push(thread, val_int(s ? (int64_t)s->len : 0));
            break;
        }
        case VAL_ARRAY: {
            ObjArray* a = as_array(v);
            push(thread, val_int(a ? (int64_t)a->length : 0));
            break;
        }
        case VAL_MAP: {
            ObjMap* m = as_map(v);
            push(thread, val_int(m ? (int64_t)m->count : 0));
            break;
        }
        default:
            push(thread, val_int(-1));
            break;
    }
    return true;
}

/** push(arr, val) — append to array, returns val */
static bool native_push(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 2) {
        push(thread, val_nil());
        return true;
    }

    Value val = peek(thread, 0);   /* second arg */
    Value arr = peek(thread, 1);   /* first arg */
    pop(thread);
    pop(thread);

    if (arr.type != VAL_ARRAY) {
        vm_panic(vm, thread, "push() requires array as first argument");
        push(thread, val_nil());
        return false;
    }

    ObjArray* a = as_array(arr);
    if (!a) {
        push(thread, val_nil());
        return false;
    }

    /* Grow if needed */
    if (a->length >= a->capacity) {
        uint32_t new_cap = a->capacity * 2;
        if (new_cap < 8) new_cap = 8;
        size_t new_size = new_cap * sizeof(Value);
        Value* new_elements = (Value*)vm_alloc_object(vm, new_size, TYPE_ARRAY);
        if (!new_elements) {
            vm_panic(vm, thread, "out of memory in push()");
            push(thread, val_nil());
            return false;
        }
        memcpy(new_elements, a->elements, a->length * sizeof(Value));
        a->elements = new_elements;
        a->capacity = new_cap;
    }

    a->elements[a->length++] = val;
    push(thread, val);
    return true;
}

/** pop(arr) → val */
static bool native_pop(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        push(thread, val_nil());
        return true;
    }

    Value arr = peek(thread, 0);
    pop(thread);

    if (arr.type != VAL_ARRAY) {
        vm_panic(vm, thread, "pop() requires array");
        push(thread, val_nil());
        return false;
    }

    ObjArray* a = as_array(arr);
    if (!a || a->length == 0) {
        vm_panic(vm, thread, "pop from empty array");
        push(thread, val_nil());
        return false;
    }

    Value v = a->elements[--a->length];
    push(thread, v);
    return true;
}

/** map_keys(m) → array */
static bool native_map_keys(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        push(thread, val_nil());
        return true;
    }

    Value mv = peek(thread, 0);
    pop(thread);

    if (mv.type != VAL_MAP) {
        vm_panic(vm, thread, "map_keys() requires map");
        push(thread, val_nil());
        return false;
    }

    ObjMap* m = as_map(mv);
    if (!m) {
        push(thread, val_nil());
        return false;
    }

    /* Create result array */
    ObjArray* result = objarray_alloc_vm(vm, m->count > 0 ? m->count : 8);
    if (!result) {
        push(thread, val_nil());
        return false;
    }

    uint32_t cap = m->capacity;
    for (uint32_t i = 0; i < cap; i++) {
        Value key = m->entries[i * 2];
        if (key.type != VAL_NIL) {
            if (result->length >= result->capacity) {
                uint32_t new_cap = result->capacity * 2;
                Value* new_elements = (Value*)vm_alloc_object(vm, new_cap * sizeof(Value), TYPE_ARRAY);
                if (!new_elements) break;
                memcpy(new_elements, result->elements, result->length * sizeof(Value));
                result->elements = new_elements;
                result->capacity = new_cap;
            }
            result->elements[result->length++] = key;
        }
    }

    push(thread, val_obj(VAL_ARRAY, (char*)result + sizeof(GC_Header)));
    return true;
}

/* ================================================================
 * Concurrency Functions
 * ================================================================ */

/** thread_create(fn, [args...]) → thread */
static bool native_thread_create(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        vm_panic(vm, thread, "thread_create() requires a function argument");
        push(thread, val_nil());
        return false;
    }

    Value fn = peek(thread, nargs - 1);
    if (fn.type != VAL_FUNC) {
        vm_panic(vm, thread, "thread_create() requires a function, got %s",
                 val_type_name(fn.type));
        for (int i = 0; i < nargs; i++) pop(thread);
        push(thread, val_nil());
        return false;
    }

    ObjFunc* func = as_func(fn);

    /* Save extra args (fn is at peek(nargs-1); the other nargs-1
     * args at peek(0)..peek(nargs-2) need to be extracted in the
     * correct order: peek(nargs-2) = first arg, peek(0) = last arg. */
    uint32_t arg_count = (uint32_t)(nargs - 1);
    Value* extra_args = NULL;
    if (arg_count > 0) {
        extra_args = (Value*)native_temp_alloc(vm, arg_count * sizeof(Value));
        if (!extra_args) {
            for (int i = 0; i < nargs; i++) pop(thread);
            push(thread, val_nil());
            return false;
        }
        for (uint32_t i = 0; i < arg_count; i++) {
            extra_args[i] = peek(thread, (int)(arg_count - 1 - i));
        }
    }

    /* Pop all args from caller stack */
    for (int i = 0; i < nargs; i++) pop(thread);

    /* Spawn the thread with args */
    VM_Thread* new_thread = vm_spawn_thread_with_args(vm, func, arg_count, extra_args);
    if (extra_args) {
        native_temp_free(vm, extra_args);
    }
    if (!new_thread) {
        vm_panic(vm, thread, "failed to create thread");
        push(thread, val_nil());
        return false;
    }

    /* Create a thread handle object */
    ObjThread* th = (ObjThread*)vm_alloc_object(vm, sizeof(ObjThread), TYPE_THREAD);
    if (!th) {
        push(thread, val_nil());
        return false;
    }
    th->vm_thread = new_thread;

    push(thread, val_obj(VAL_THREAD, (char*)th + sizeof(GC_Header)));
    return true;
}

/** thread_join(t) → val */
static bool native_thread_join(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        push(thread, val_nil());
        return true;
    }

    Value tv = peek(thread, 0);
    pop(thread);

    if (tv.type != VAL_THREAD) {
        vm_panic(vm, thread, "thread_join() requires thread handle");
        push(thread, val_nil());
        return false;
    }

    ObjThread* ot = as_thread(tv);
    if (!ot || !ot->vm_thread) {
        push(thread, val_nil());
        return true;
    }

    vm_join_thread(vm, ot->vm_thread);
    ot->vm_thread = NULL;

    push(thread, val_nil()); /* MVP: no return value from joined threads */
    return true;
}

/** mutex_create() → mutex */
static bool native_mutex_create(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)nargs;

    ObjMutex* m = (ObjMutex*)vm_alloc_object(vm, sizeof(ObjMutex), TYPE_MUTEX);
    if (!m) {
        vm_panic(vm, thread, "out of memory creating mutex");
        push(thread, val_nil());
        return false;
    }

    m->mutex = pal_mutex_create(vm->pal);
    if (!m->mutex) {
        vm_panic(vm, thread, "failed to create mutex");
        push(thread, val_nil());
        return false;
    }

    push(thread, val_obj(VAL_MUTEX, (char*)m + sizeof(GC_Header)));
    return true;
}

/** mutex_lock(m) */
static bool native_mutex_lock(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        push(thread, val_nil());
        return true;
    }

    Value mv = peek(thread, 0);
    pop(thread);

    if (mv.type != VAL_MUTEX) {
        vm_panic(vm, thread, "mutex_lock() requires mutex");
        push(thread, val_nil());
        return false;
    }

    ObjMutex* m = as_mutex(mv);
    if (!m || !m->mutex) {
        push(thread, val_nil());
        return false;
    }

    /* Thread entering blocking state */
    gc_thread_enter_blocking(vm->gc);
    pal_mutex_lock(m->mutex);
    gc_thread_leave_blocking(vm->gc);

    push(thread, val_nil());
    return true;
}

/** mutex_unlock(m) */
static bool native_mutex_unlock(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        push(thread, val_nil());
        return true;
    }

    Value mv = peek(thread, 0);
    pop(thread);

    if (mv.type != VAL_MUTEX) {
        vm_panic(vm, thread, "mutex_unlock() requires mutex");
        push(thread, val_nil());
        return false;
    }

    ObjMutex* m = as_mutex(mv);
    if (!m || !m->mutex) {
        push(thread, val_nil());
        return false;
    }

    pal_mutex_unlock(m->mutex);
    push(thread, val_nil());
    return true;
}

/** mutex_trylock(m) → bool */
static bool native_mutex_trylock(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        push(thread, val_bool(false));
        return true;
    }

    Value mv = peek(thread, 0);
    pop(thread);

    if (mv.type != VAL_MUTEX) {
        vm_panic(vm, thread, "mutex_trylock() requires mutex");
        push(thread, val_nil());
        return false;
    }

    ObjMutex* m = as_mutex(mv);
    if (!m || !m->mutex) {
        push(thread, val_bool(false));
        return false;
    }

    int rc = pal_mutex_trylock(m->mutex);
    push(thread, val_bool(rc == 0));
    return true;
}

/* ================================================================
 * System Functions
 * ================================================================ */

/** time_ms() → int */
static bool native_time_ms(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; (void)nargs;
    push(thread, val_int((int64_t)pal_time_ms()));
    return true;
}

/** gc_force() */
static bool native_gc_force(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)nargs;
    size_t freed = gc_force(vm->gc);
    push(thread, val_int((int64_t)freed));
    return true;
}

/** Helper: create a string value from a C string. */
static Value make_string_val(VM_Instance* vm, const char* s) {
    ObjString* obj = objstring_alloc_vm(vm, s, (uint32_t)strlen(s));
    return obj ? val_obj(VAL_STRING, (char*)obj + sizeof(GC_Header)) : val_nil();
}

/** Helper: insert a key-value pair into an ObjMap (simple hash).
 *  Returns true on success, false if map is full. */
static bool map_insert_simple(ObjMap* m, Value key, Value val) {
    uint32_t cap = m->capacity;
    uint32_t mask = cap - 1;
    /* Hash string keys by their FNV hash; int keys by value */
    uint32_t h = 0;
    if (key.type == VAL_STRING) {
        ObjString* ks = (ObjString*)((char*)key.as_obj - sizeof(GC_Header));
        if (ks) h = ks->hash;
    } else {
        h = (uint32_t)(uintptr_t)key.as_obj;
    }
    uint32_t idx = h & mask;
    for (uint32_t i = 0; i < cap; i++) {
        uint32_t slot = (idx + i) & mask;
        Value* ek = &m->entries[slot * 2];
        if (ek->type == VAL_NIL || val_equals(*ek, key)) {
            if (ek->type == VAL_NIL) m->count++;
            *ek = key;
            m->entries[slot * 2 + 1] = val;
            return true;
        }
    }
    return false;
}

/** gc_stats() → map */
static bool native_gc_stats(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)nargs;

    GC_Stats stats;
    gc_get_stats(vm->gc, &stats);

    ObjMap* m = objmap_alloc_vm(vm, 16);
    if (!m) { push(thread, val_nil()); return false; }

    map_insert_simple(m, make_string_val(vm, "heap_size"),        val_int((int64_t)stats.heap_size));
    map_insert_simple(m, make_string_val(vm, "bytes_allocated"),  val_int((int64_t)stats.bytes_allocated));
    map_insert_simple(m, make_string_val(vm, "bytes_live"),       val_int((int64_t)stats.bytes_live));
    map_insert_simple(m, make_string_val(vm, "bytes_freed"),      val_int((int64_t)stats.bytes_freed));
    map_insert_simple(m, make_string_val(vm, "object_count"),     val_int((int64_t)stats.object_count));
    map_insert_simple(m, make_string_val(vm, "gc_count"),         val_int((int64_t)stats.gc_count));
    map_insert_simple(m, make_string_val(vm, "last_gc_time_us"),  val_int((int64_t)stats.last_gc_time_us));

    push(thread, val_obj(VAL_MAP, (char*)m + sizeof(GC_Header)));
    return true;
}

/** sleep(ms) */
static bool native_sleep(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        push(thread, val_nil());
        return true;
    }

    Value v = peek(thread, 0);
    pop(thread);

    int64_t ms = 0;
    if (v.type == VAL_INT) ms = v.as_int;
    else if (v.type == VAL_FLOAT) ms = (int64_t)v.as_float;

    if (ms > 0) {
        gc_thread_enter_blocking(vm->gc);
        pal_sleep_ms((uint32_t)(ms > 60000 ? 60000 : ms));
        gc_thread_leave_blocking(vm->gc);
    }

    push(thread, val_nil());
    return true;
}

/* ================================================================
 * Error Functions
 * ================================================================ */

/** throw(msg) */
static bool native_throw(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        vm_panic(vm, thread, "throw");
        return false;
    }

    Value v = peek(thread, 0);

    if (v.type == VAL_STRING) {
        ObjString* s = as_string(v);
        if (s) {
            vm_panic(vm, thread, "%.*s", (int)s->len, s->data);
        } else {
            vm_panic(vm, thread, "throw");
        }
    } else {
        vm_panic(vm, thread, "throw: %s", val_type_name(v.type));
    }

    return false; /* never reached */
}

/** panic(msg) */
static bool native_panic(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) {
        vm_panic(vm, thread, "panic");
        return false;
    }

    Value v = peek(thread, 0);

    if (v.type == VAL_STRING) {
        ObjString* s = as_string(v);
        if (s) {
            vm_panic(vm, thread, "panic: %.*s", (int)s->len, s->data);
        } else {
            vm_panic(vm, thread, "panic");
        }
    } else {
        vm_panic(vm, thread, "panic: %s", val_type_name(v.type));
    }

    return false; /* never reached */
}

/* ================================================================
 * Native Registration Table
 *
 * Called by vm_create to register all built-in functions.
 * Each entry has a name, function pointer, and index assignment.
 * ================================================================ */

typedef struct {
    const char* name;
    NativeFunc  func;
    int         index;  /* -1 = auto-assign */
} NativeEntry;

/* ================================================================
 * STRING OPERATIONS
 * ================================================================ */

static bool native_str_upper(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) { push(thread, val_nil()); return true; }
    Value v = peek(thread, 0); pop(thread);
    ObjString* s = as_string(v);
    if (!s) { push(thread, val_nil()); return true; }
    ObjString* r = objstring_alloc_vm(vm, s->data, s->len);
    if (!r) { push(thread, val_nil()); return true; }
    for (uint32_t i = 0; i < s->len; i++)
        if (s->data[i] >= 'a' && s->data[i] <= 'z') r->data[i] = (char)(s->data[i] - 32);
    push(thread, val_obj(VAL_STRING, (char*)r + sizeof(GC_Header)));
    return true;
}
static bool native_str_lower(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) { push(thread, val_nil()); return true; }
    Value v = peek(thread, 0); pop(thread);
    ObjString* s = as_string(v);
    if (!s) { push(thread, val_nil()); return true; }
    ObjString* r = objstring_alloc_vm(vm, s->data, s->len);
    if (!r) { push(thread, val_nil()); return true; }
    for (uint32_t i = 0; i < s->len; i++)
        if (s->data[i] >= 'A' && s->data[i] <= 'Z') r->data[i] = (char)(s->data[i] + 32);
    push(thread, val_obj(VAL_STRING, (char*)r + sizeof(GC_Header)));
    return true;
}
static bool native_str_trim(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) { push(thread, val_nil()); return true; }
    Value v = peek(thread, 0); pop(thread);
    ObjString* s = as_string(v);
    if (!s) { push(thread, val_nil()); return true; }
    const char* p = s->data; uint32_t len = s->len;
    while (len > 0 && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) { p++; len--; }
    while (len > 0 && (p[len-1] == ' ' || p[len-1] == '\t' || p[len-1] == '\n' || p[len-1] == '\r')) len--;
    ObjString* r = objstring_alloc_vm(vm, p, len);
    push(thread, r ? val_obj(VAL_STRING, (char*)r + sizeof(GC_Header)) : val_nil());
    return true;
}
static bool native_str_contains(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 2) { push(thread, val_bool(false)); return true; }
    Value vs = peek(thread, 1), vsub = peek(thread, 0);
    pop(thread); pop(thread);
    ObjString* s = as_string(vs), *sub = as_string(vsub);
    if (!s || !sub || sub->len > s->len) { push(thread, val_bool(false)); return true; }
    for (uint32_t i = 0; i <= s->len - sub->len; i++)
        if (memcmp(s->data + i, sub->data, sub->len) == 0) { push(thread, val_bool(true)); return true; }
    push(thread, val_bool(false));
    return true;
}
static bool native_str_starts_with(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 2) { push(thread, val_bool(false)); return true; }
    Value vs = peek(thread, 1), vp = peek(thread, 0);
    pop(thread); pop(thread);
    ObjString *s = as_string(vs), *p = as_string(vp);
    bool r = s && p && s->len >= p->len && memcmp(s->data, p->data, p->len) == 0;
    push(thread, val_bool(r)); return true;
}
static bool native_str_ends_with(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 2) { push(thread, val_bool(false)); return true; }
    Value vs = peek(thread, 1), vp = peek(thread, 0);
    pop(thread); pop(thread);
    ObjString *s = as_string(vs), *p = as_string(vp);
    bool r = s && p && s->len >= p->len && memcmp(s->data + s->len - p->len, p->data, p->len) == 0;
    push(thread, val_bool(r)); return true;
}
static bool native_str_replace(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 3) { push(thread, val_nil()); return true; }
    Value vs = peek(thread, 2), vo = peek(thread, 1), vn = peek(thread, 0);
    pop(thread); pop(thread); pop(thread);
    ObjString *s = as_string(vs), *old = as_string(vo), *nnew = as_string(vn);
    if (!s || !old || !nnew) { push(thread, vs); return true; }
    /* Edge case: empty old string -> return s unchanged */
    if (old->len == 0) { push(thread, vs); return true; }
    /* Worst-case buffer: every occurrence of old replaced by nnew,
       plus any unmatched chars from s. */
    size_t max_replacements = (size_t)(s->len / old->len) + 1;
    size_t maxlen = s->len + max_replacements * nnew->len;
    if (maxlen < 256) maxlen = 256;
    char* buf = (char*)native_temp_alloc(vm,maxlen + 1);
    if (!buf) { push(thread, vs); return true; }
    uint32_t w = 0;
    for (uint32_t i = 0; i < s->len; ) {
        if (memcmp(s->data + i, old->data, old->len) == 0) {
            memcpy(buf + w, nnew->data, nnew->len); w += nnew->len; i += old->len;
        } else { buf[w++] = s->data[i++]; }
    }
    ObjString* r = objstring_alloc_vm(vm, buf, w);
    native_temp_free(vm, buf);
    push(thread, r ? val_obj(VAL_STRING, (char*)r + sizeof(GC_Header)) : vs);
    return true;
}

/** Helper: grow an ObjArray if at capacity. Returns true on success, false on OOM. */
static bool array_grow_if_needed(VM_Instance* vm, ObjArray* arr) {
    if (arr->length < arr->capacity) return true;
    uint32_t new_cap = arr->capacity * 2;
    if (new_cap < 8) new_cap = 8;
    Value* new_elements = (Value*)vm_alloc_object(vm, new_cap * sizeof(Value), TYPE_ARRAY);
    if (!new_elements) return false;
    memcpy(new_elements, arr->elements, arr->length * sizeof(Value));
    arr->elements = new_elements;
    arr->capacity = new_cap;
    return true;
}

static bool native_str_split(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 2) { push(thread, val_nil()); return true; }
    Value vs = peek(thread, 1), vd = peek(thread, 0);
    pop(thread); pop(thread);
    ObjString *s = as_string(vs), *d = as_string(vd);
    ObjArray* arr = objarray_alloc_vm(vm, 8);
    if (!arr) { push(thread, val_nil()); return true; }
    if (s && d && d->len > 0 && d->len <= s->len) {
        uint32_t start = 0;
        for (uint32_t i = 0; i <= s->len; ) {
            if (i <= s->len - d->len && memcmp(s->data + i, d->data, d->len) == 0) {
                ObjString* part = objstring_alloc_vm(vm, s->data + start, i - start);
                if (!array_grow_if_needed(vm, arr)) break;
                if (part) arr->elements[arr->length++] = val_obj(VAL_STRING, (char*)part + sizeof(GC_Header));
                i += d->len; start = i;
            } else { i++; }
        }
        /* Append the final segment after the last delimiter */
        if (start <= s->len) {
            ObjString* part = objstring_alloc_vm(vm, s->data + start, s->len - start);
            if (part && array_grow_if_needed(vm, arr))
                arr->elements[arr->length++] = val_obj(VAL_STRING, (char*)part + sizeof(GC_Header));
        }
    }
    push(thread, val_obj(VAL_ARRAY, (char*)arr + sizeof(GC_Header)));
    return true;
}
static bool native_str_join(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 2) { push(thread, val_nil()); return true; }
    Value va = peek(thread, 1), vs = peek(thread, 0);
    pop(thread); pop(thread);
    ObjArray* arr = as_array(va); ObjString* sep = as_string(vs);
    if (!arr || !sep) { push(thread, val_nil()); return true; }
    size_t total = 0;
    for (uint32_t i = 0; i < arr->length; i++) {
        ObjString* es = as_string(arr->elements[i]);
        if (es) total += es->len;
    }
    if (arr->length > 1) total += sep->len * (arr->length - 1);
    char* buf = (char*)native_temp_alloc(vm,total + 1);
    if (!buf) { push(thread, val_nil()); return true; }
    uint32_t w = 0;
    for (uint32_t i = 0; i < arr->length; i++) {
        ObjString* es = as_string(arr->elements[i]);
        if (es) { memcpy(buf + w, es->data, es->len); w += es->len; }
        if (i + 1 < arr->length) { memcpy(buf + w, sep->data, sep->len); w += sep->len; }
    }
    ObjString* r = objstring_alloc_vm(vm, buf, w);
    native_temp_free(vm, buf);
    push(thread, r ? val_obj(VAL_STRING, (char*)r + sizeof(GC_Header)) : val_nil());
    return true;
}

/* ================================================================
 * MATH OPERATIONS
 * ================================================================ */

static double arg_as_double(VM_Thread* thread, int pos, int nargs, double def) {
    if (pos >= nargs) return def;
    Value v = peek(thread, nargs - 1 - pos);
    if (v.type == VAL_INT) return (double)v.as_int;
    if (v.type == VAL_FLOAT) return v.as_float;
    return def;
}

static bool native_math_abs(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 1) { push(thread, val_int(0)); return true; }
    Value v = peek(thread, 0); pop(thread);
    if (v.type == VAL_INT) {
        if (v.as_int == INT64_MIN) {
            /* -INT64_MIN overflows int64 (two's complement asymmetry) */
            push(thread, val_float(-(double)INT64_MIN));
        } else {
            push(thread, val_int(v.as_int < 0 ? -v.as_int : v.as_int));
        }
    }
    else if (v.type == VAL_FLOAT) push(thread, val_float(v.as_float < 0 ? -v.as_float : v.as_float));
    else push(thread, val_int(0));
    return true;
}
static bool native_math_min(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm;
    if (nargs < 1) { push(thread, val_int(0)); return true; }
    double best = arg_as_double(thread, 0, nargs, 0);
    for (int i = 1; i < nargs; i++) {
        double v = arg_as_double(thread, i, nargs, 0);
        if (v < best) best = v;
    }
    for (int i = 0; i < nargs; i++) pop(thread);
    push(thread, val_float(best));
    return true;
}
static bool native_math_max(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm;
    if (nargs < 1) { push(thread, val_int(0)); return true; }
    double best = arg_as_double(thread, 0, nargs, 0);
    for (int i = 1; i < nargs; i++) {
        double v = arg_as_double(thread, i, nargs, 0);
        if (v > best) best = v;
    }
    for (int i = 0; i < nargs; i++) pop(thread);
    push(thread, val_float(best));
    return true;
}
static bool native_math_sqrt(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; double x = arg_as_double(thread, 0, nargs, 0); pop(thread);
    push(thread, val_float(sqrt(x < 0 ? 0 : x))); return true;
}
static bool native_math_sin(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; double x = arg_as_double(thread, 0, nargs, 0); pop(thread);
    push(thread, val_float(sin(x))); return true;
}
static bool native_math_cos(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; double x = arg_as_double(thread, 0, nargs, 0); pop(thread);
    push(thread, val_float(cos(x))); return true;
}
static bool native_math_tan(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; double x = arg_as_double(thread, 0, nargs, 0); pop(thread);
    push(thread, val_float(tan(x))); return true;
}
static bool native_math_floor(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; double x = arg_as_double(thread, 0, nargs, 0); pop(thread);
    push(thread, val_int((int64_t)floor(x))); return true;
}
static bool native_math_ceil(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; double x = arg_as_double(thread, 0, nargs, 0); pop(thread);
    push(thread, val_int((int64_t)ceil(x))); return true;
}
static bool native_math_round(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; double x = arg_as_double(thread, 0, nargs, 0); pop(thread);
    push(thread, val_int((int64_t)round(x))); return true;
}
static bool native_math_random(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; (void)nargs;
    static bool seeded = false;
    if (!seeded) { srand((unsigned)time(NULL)); seeded = true; }
    push(thread, val_float((double)rand() / (double)RAND_MAX)); return true;
}
static bool native_math_log(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; double x = arg_as_double(thread, 0, nargs, 0); pop(thread);
    push(thread, val_float(x > 0 ? log(x) : 0)); return true;
}
static bool native_math_log2(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; double x = arg_as_double(thread, 0, nargs, 0); pop(thread);
    push(thread, val_float(x > 0 ? log2(x) : 0)); return true;
}
static bool native_math_log10(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; double x = arg_as_double(thread, 0, nargs, 0); pop(thread);
    push(thread, val_float(x > 0 ? log10(x) : 0)); return true;
}

/* ================================================================
 * ARRAY/MAP ADDITIONAL
 * ================================================================ */

static bool native_array_contains(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 2) { push(thread, val_bool(false)); return true; }
    Value va = peek(thread, 1), vx = peek(thread, 0);
    pop(thread); pop(thread);
    ObjArray* arr = as_array(va);
    if (!arr) { push(thread, val_bool(false)); return true; }
    for (uint32_t i = 0; i < arr->length; i++)
        if (val_equals(arr->elements[i], vx)) { push(thread, val_bool(true)); return true; }
    push(thread, val_bool(false)); return true;
}
static bool native_array_reverse(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 1) { push(thread, val_nil()); return true; }
    Value va = peek(thread, 0); pop(thread);
    ObjArray* arr = as_array(va);
    if (!arr) { push(thread, val_nil()); return true; }
    for (uint32_t i = 0; i < arr->length / 2; i++) {
        Value tmp = arr->elements[i];
        arr->elements[i] = arr->elements[arr->length - 1 - i];
        arr->elements[arr->length - 1 - i] = tmp;
    }
    push(thread, va); return true;
}
static bool native_map_contains(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 2) { push(thread, val_bool(false)); return true; }
    Value vm_val = peek(thread, 1), vk = peek(thread, 0);
    pop(thread); pop(thread);
    ObjMap* m = as_map(vm_val);
    if (!m) { push(thread, val_bool(false)); return true; }
    for (uint32_t i = 0; i < m->capacity; i++)
        if (val_equals(m->entries[i * 2], vk)) { push(thread, val_bool(true)); return true; }
    push(thread, val_bool(false)); return true;
}
static bool native_map_remove(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 2) { push(thread, val_bool(false)); return true; }
    Value vm_val = peek(thread, 1), vk = peek(thread, 0);
    pop(thread); pop(thread);
    ObjMap* m = as_map(vm_val);
    if (!m) { push(thread, val_bool(false)); return true; }
    for (uint32_t i = 0; i < m->capacity; i++) {
        Value* ek = &m->entries[i * 2];
        if (ek->type != VAL_NIL && val_equals(*ek, vk)) {
            *ek = val_nil(); m->entries[i * 2 + 1] = val_nil();
            m->tombstones++; if (m->count > 0) m->count--;
            push(thread, val_bool(true)); return true;
        }
    }
    push(thread, val_bool(false)); return true;
}
static bool native_map_clear(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 1) { push(thread, val_nil()); return true; }
    Value vm_val = peek(thread, 0); pop(thread);
    ObjMap* m = as_map(vm_val);
    if (!m) { push(thread, val_nil()); return true; }
    for (uint32_t i = 0; i < m->capacity * 2; i++) m->entries[i] = val_nil();
    m->count = 0; m->tombstones = 0;
    push(thread, vm_val); return true;
}

/* ================================================================
 * SYSTEM OPERATIONS
 * ================================================================ */

static bool native_system_env(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) { push(thread, val_nil()); return true; }
    Value v = peek(thread, 0); pop(thread);
    ObjString* s = as_string(v);
    if (!s) { push(thread, val_nil()); return true; }
    char tmp[256]; uint32_t len = s->len < 255 ? s->len : 255;
    memcpy(tmp, s->data, len); tmp[len] = '\0';
    const char* val = getenv(tmp);
    if (!val) { push(thread, val_nil()); return true; }
    ObjString* r = objstring_alloc_vm(vm, val, (uint32_t)strlen(val));
    push(thread, r ? val_obj(VAL_STRING, (char*)r + sizeof(GC_Header)) : val_nil());
    return true;
}
static bool native_system_exit(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; (void)thread;
    int code = 0;
    if (nargs >= 1) { Value v = peek(thread, 0); if (v.type == VAL_INT) code = (int)v.as_int; }
    exit(code);
    return true; /* not reached */
}
static bool native_time_us(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; (void)nargs;
    push(thread, val_int((int64_t)pal_time_us()));
    return true;
}

/* ================================================================
 * FILE I/O
 * ================================================================ */

static bool native_file_read(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) { push(thread, val_nil()); return true; }
    Value v = peek(thread, 0); pop(thread);
    ObjString* s = as_string(v);
    if (!s) { push(thread, val_nil()); return true; }
    char tmp[512]; uint32_t len = s->len < 511 ? s->len : 511;
    memcpy(tmp, s->data, len); tmp[len] = '\0';
    FILE* f = fopen(tmp, "rb");
    if (!f) { push(thread, val_nil()); return true; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char* buf = (char*)native_temp_alloc(vm,(size_t)(sz > 0 ? sz : 0) + 1);
    if (!buf) { fclose(f); push(thread, val_nil()); return true; }
    size_t n = fread(buf, 1, (size_t)sz, f); fclose(f);
    if (n > UINT32_MAX) n = UINT32_MAX;
    ObjString* r = objstring_alloc_vm(vm, buf, (uint32_t)n);
    native_temp_free(vm, buf);
    push(thread, r ? val_obj(VAL_STRING, (char*)r + sizeof(GC_Header)) : val_nil());
    return true;
}
static bool native_file_write(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 2) { push(thread, val_bool(false)); return true; }
    Value vp = peek(thread, 1), vc = peek(thread, 0);
    pop(thread); pop(thread);
    ObjString *p = as_string(vp), *c = as_string(vc);
    if (!p || !c) { push(thread, val_bool(false)); return true; }
    char tmp[512]; uint32_t len = p->len < 511 ? p->len : 511;
    memcpy(tmp, p->data, len); tmp[len] = '\0';
    FILE* f = fopen(tmp, "wb");
    if (!f) { push(thread, val_bool(false)); return true; }
    size_t n = fwrite(c->data, 1, c->len, f); fclose(f);
    push(thread, val_bool(n == c->len)); return true;
}
static bool native_file_exists(VM_Instance* vm, VM_Thread* thread, int nargs) {
    (void)vm; if (nargs < 1) { push(thread, val_bool(false)); return true; }
    Value v = peek(thread, 0); pop(thread);
    ObjString* s = as_string(v);
    if (!s) { push(thread, val_bool(false)); return true; }
    char tmp[512]; uint32_t len = s->len < 511 ? s->len : 511;
    memcpy(tmp, s->data, len); tmp[len] = '\0';
    FILE* f = fopen(tmp, "rb");
    if (f) { fclose(f); push(thread, val_bool(true)); }
    else push(thread, val_bool(false));
    return true;
}

/* ================================================================
 * DEBUG
 * ================================================================ */

static bool native_debug_typeof(VM_Instance* vm, VM_Thread* thread, int nargs) {
    if (nargs < 1) { push(thread, val_nil()); return true; }
    Value v = peek(thread, 0); pop(thread);
    const char* tn = val_type_name(v.type);
    ObjString* s = objstring_alloc_vm(vm, tn, (uint32_t)strlen(tn));
    push(thread, s ? val_obj(VAL_STRING, (char*)s + sizeof(GC_Header)) : val_nil());
    return true;
}

/* ================================================================
 * NATIVE REGISTRY TABLE
 * ================================================================ */

static NativeEntry native_table[] = {
    /* I/O */
    /*
     * print() and println() are kept as SEPARATE natives (not merged) because
     * they have different semantics that cannot be expressed by a simple flag:
     *   - print(...args)   → outputs values space-separated, NO trailing newline
     *   - println(...args) → outputs values space-separated, WITH trailing newline
     * Merging them into one function with a boolean parameter would lose the
     * clarity of intent at the call site and would complicate the compiler's
     * native-call lowering (currently all natives are void-parameterized at
     * the opcode level). Keeping both matches the precedent of nearly every
     * scripting language (Lua, Python, JS, etc.).
     */
    {"print",           native_print,           -1},
    {"println",         native_println,         -1},
    {"read_line",       native_read_line,       -1},

    /* Conversion */
    {"str",             native_str,             -1},
    {"int",             native_int,             -1},
    {"float",           native_float,           -1},
    {"typeof",          native_typeof,          -1},

    /* String */
    {"str_upper",       native_str_upper,       -1},
    {"str_lower",       native_str_lower,       -1},
    {"str_trim",        native_str_trim,        -1},
    {"str_split",       native_str_split,       -1},
    {"str_join",        native_str_join,        -1},
    {"str_contains",    native_str_contains,    -1},
    {"str_starts_with", native_str_starts_with, -1},
    {"str_ends_with",   native_str_ends_with,   -1},
    {"str_replace",     native_str_replace,     -1},

    /* Math */
    {"math_abs",        native_math_abs,        -1},
    {"math_min",        native_math_min,        -1},
    {"math_max",        native_math_max,        -1},
    {"math_sqrt",       native_math_sqrt,       -1},
    {"math_sin",        native_math_sin,        -1},
    {"math_cos",        native_math_cos,        -1},
    {"math_tan",        native_math_tan,        -1},
    {"math_floor",      native_math_floor,      -1},
    {"math_ceil",       native_math_ceil,       -1},
    {"math_round",      native_math_round,      -1},
    {"math_random",     native_math_random,     -1},
    {"math_log",        native_math_log,        -1},
    {"math_log2",       native_math_log2,       -1},
    {"math_log10",      native_math_log10,      -1},

    /* Array/Map */
    {"len",             native_len,             -1},
    {"push",            native_push,            -1},
    {"pop",             native_pop,             -1},
    {"map_keys",        native_map_keys,        -1},
    {"array_contains",  native_array_contains,  -1},
    {"array_reverse",   native_array_reverse,   -1},
    {"map_contains",    native_map_contains,    -1},
    {"map_remove",      native_map_remove,      -1},
    {"map_clear",       native_map_clear,       -1},

    /* Concurrency */
    {"thread_create",   native_thread_create,   -1},
    {"thread_join",     native_thread_join,     -1},
    {"mutex_create",    native_mutex_create,    -1},
    {"mutex_lock",      native_mutex_lock,      -1},
    {"mutex_unlock",    native_mutex_unlock,    -1},
    {"mutex_trylock",   native_mutex_trylock,   -1},

    /* System */
    {"time_ms",         native_time_ms,         -1},
    {"time_us",         native_time_us,         -1},
    {"gc_force",        native_gc_force,        -1},
    {"gc_stats",        native_gc_stats,        -1},
    {"sleep",           native_sleep,           -1},
    {"system_env",      native_system_env,      -1},
    {"system_exit",     native_system_exit,     -1},

    /* File I/O */
    {"file_read",       native_file_read,       -1},
    {"file_write",      native_file_write,      -1},
    {"file_exists",     native_file_exists,     -1},

    /* Debug */
    {"debug_typeof",    native_debug_typeof,    -1},

    /* Error */
    {"throw",           native_throw,           -1},
    {"panic",           native_panic,           -1},

    {NULL, NULL, -1}
};

/* ================================================================
 * Register all natives with the VM
 * ================================================================ */

void vm_register_natives(VM_Instance* vm) {
    if (!vm) return;

    /* Allocate name table from PHMAS pool */
    size_t count = 0;
    while (native_table[count].name) count++;

    phmas_t* heap = (phmas_t*)vm->allocator.ctx;
    vm->native_names = (const char**)phmas_malloc(heap, count * sizeof(char*));
    if (!vm->native_names) return;
    memset(vm->native_names, 0, count * sizeof(char*));

    for (size_t i = 0; i < count; i++) {
        int idx = vm_register_native(vm, native_table[i].name, native_table[i].func);
        if (idx >= 0 && idx < 256) {
            vm->native_names[idx] = native_table[i].name;
            native_table[i].index = idx;
        }
    }
}
