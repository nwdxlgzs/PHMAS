/**
 * VM Object Types
 *
 * Memory layouts for GC-managed objects: String, Array, Map, Func, Upvalue, Mutex.
 * Each object type starts with a GC_Header (16 bytes) followed by type-specific data.
 *
 * Type descriptors are registered with the GC at VM initialization so the
 * GC can trace pointer fields generically.
 */

#include "vm.h"
#include "../gc/gc_internal.h"
#include "../../include/phmas/phmas.h"
#include <string.h>
#include <stdlib.h>

/* ================================================================
 * Type IDs (must match registration order in vm_register_types)
 * ================================================================ */

#define TYPE_STRING   4
#define TYPE_ARRAY    5
#define TYPE_MAP      6
#define TYPE_FUNC     7
#define TYPE_NATIVE   8   /* not GC-managed */
#define TYPE_MUTEX    9
#define TYPE_THREAD   10
#define TYPE_UPVALUE  11
#define TYPE_CLOSURE  12

/* ================================================================
 * ObjString
 *
 * GC_Header + uint32_t len + uint32_t hash + char data[] (flexible, NOT null-terminated).
 * Immutable. No interior pointers → pointer_offset_count = 0.
 * ================================================================ */

typedef struct ObjString {
    GC_Header header;
    uint32_t  len;      /* byte count */
    uint32_t  hash;     /* FNV-1a hash */
    char      data[];   /* flexible array member */
} ObjString;

__attribute__((unused))
static ObjString* objstring_alloc(VM_Instance* vm, const char* chars, uint32_t len) {
    ObjString* s = (ObjString*)vm_alloc_object(vm, sizeof(ObjString) + len + 1, TYPE_STRING);
    if (!s) return NULL;
    s->len = len;
    memcpy(s->data, chars, len);
    s->data[len] = '\0';  /* null-terminate for C interop convenience */

    /* FNV-1a hash */
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < len; i++) {
        hash ^= (uint8_t)chars[i];
        hash *= 16777619u;
    }
    s->hash = hash;
    return s;
}

/* ================================================================
 * ObjArray
 *
 * GC_Header + uint32_t len + uint32_t cap + Value* elements.
 * The elements buffer is a separate GC-managed allocation.
 * ================================================================ */

typedef struct ObjArray {
    GC_Header header;
    uint32_t  length;
    uint32_t  capacity;
    Value*    elements;   /* GC-managed buffer (TYPE_ARRAY_DATA) */
} ObjArray;

#define ARRAY_INIT_CAP 8

__attribute__((unused))
static ObjArray* objarray_alloc(VM_Instance* vm, uint32_t init_cap) {
    if (init_cap < ARRAY_INIT_CAP) init_cap = ARRAY_INIT_CAP;

    ObjArray* a = (ObjArray*)vm_alloc_object(vm, sizeof(ObjArray), TYPE_ARRAY);
    if (!a) return NULL;

    /* Allocate element buffer */
    size_t buf_size = init_cap * sizeof(Value);
    a->elements = (Value*)vm_alloc_object(vm, buf_size, TYPE_ARRAY);
    if (!a->elements) return NULL;

    a->length = 0;
    a->capacity = init_cap;
    return a;
}

/* ================================================================
 * ObjMap
 *
 * Open-addressing hash table with tombstone marker.
 * GC_Header + count + capacity + keys[] + values[] + tombstones[].
 * Keys and values buffers are part of the same allocation (no separate pointers).
 * ================================================================ */

#define MAP_INIT_CAP    8
#define MAP_TOMBSTONE   ((uint64_t)0xDEADBEEFDEADBEEF)
#define MAP_LOAD_FACTOR 0.75

typedef struct ObjMap {
    GC_Header header;
    uint32_t  count;
    uint32_t  capacity;
    uint32_t  tombstones;
    Value     entries[];  /* interleaved: [key0, val0, key1, val1, ...] */
} ObjMap;

__attribute__((unused))
static ObjMap* objmap_alloc(VM_Instance* vm, uint32_t init_cap) {
    if (init_cap < MAP_INIT_CAP) init_cap = MAP_INIT_CAP;
    /* Round to power of 2 */
    init_cap = 1;
    while (init_cap < MAP_INIT_CAP) init_cap <<= 1;

    size_t entry_bytes = init_cap * 2 * sizeof(Value);
    ObjMap* m = (ObjMap*)vm_alloc_object(vm, sizeof(ObjMap) + entry_bytes, TYPE_MAP);
    if (!m) return NULL;

    m->count = 0;
    m->capacity = init_cap;
    m->tombstones = 0;
    for (uint32_t i = 0; i < init_cap * 2; i++) {
        m->entries[i] = val_nil();
    }
    return m;
}

/* ================================================================
 * ObjFunc
 *
 * Compiled function prototype (not yet a closure).
 * GC_Header + arity + code array info + constant pool + name.
 * ================================================================ */

typedef struct FuncProto FuncProto; /* from compiler.h */

typedef struct ObjFunc {
    GC_Header   header;
    uint32_t    arity;
    uint32_t    code_count;
    uint32_t*   code;          /* instruction array */
    uint32_t    const_count;
    Value*      constants;     /* constant pool */
    ObjString*  name;          /* function name (GC-managed) */
    uint32_t    upvalue_count;
    /* upvalue descriptions follow... */
} ObjFunc;

/* ================================================================
 * ObjClosure
 *
 * A function paired with its captured upvalues.
 * GC_Header + ObjFunc* + upvalues[].
 * ================================================================ */

typedef struct ObjUpvalue ObjUpvalue;

typedef struct ObjClosure {
    GC_Header   header;
    ObjFunc*    func;          /* GC-managed function prototype */
    uint32_t    upvalue_count;
    ObjUpvalue* upvalues[];    /* flexible array of upvalue pointers */
} ObjClosure;

/* ================================================================
 * ObjUpvalue
 *
 * Captured variable from an outer scope.
 * When "open" (variable still on stack), location points to the stack slot.
 * When "closed" (variable's frame popped), the value is copied to closed_value.
 * ================================================================ */

struct ObjUpvalue {
    GC_Header   header;
    Value*      location;      /* stack slot (open) or &closed_value (closed) */
    Value       closed_value;
    struct ObjUpvalue* next;   /* linked list for GC scanning */
};

/* ================================================================
 * ObjMutex
 * ================================================================ */

typedef struct ObjMutex {
    GC_Header   header;
    pal_mutex_t* mutex;
} ObjMutex;

/* ================================================================
 * ObjThread (VM thread handle)
 * ================================================================ */

typedef struct ObjThread {
    GC_Header   header;
    VM_Thread*  vm_thread;
} ObjThread;

/* ================================================================
 * Type Descriptor Registration
 *
 * Called by vm_init to register all types with the GC.
 * Each descriptor tells the GC which byte offsets hold GC pointers.
 * ================================================================ */

/* ================================================================
 * Custom Tracers for Dynamic Containers
 *
 * These are registered as GC_ObjTracer callbacks in type descriptors.
 * They iterate over dynamically-sized children that can't be expressed
 * as fixed-offset pointer fields.
 * ================================================================ */

/* Helper: mark a Value's gc-managed pointer (for custom tracers) */
static void trace_mark_value(GC_Instance* gc, Value v) {
    if (val_is_gc_managed(v)) {
        gc_mark_value(gc, v.as_obj);
    }
}

/* Array: iterate elements[] buffer */
static void trace_array(GC_Instance* gc, void* obj) {
    ObjArray* arr = (ObjArray*)((char*)obj - sizeof(GC_Header));
    for (uint32_t i = 0; i < arr->length; i++) {
        trace_mark_value(gc, arr->elements[i]);
    }
}

/* Map: iterate entries[] key-value pairs */
static void trace_map(GC_Instance* gc, void* obj) {
    ObjMap* m = (ObjMap*)((char*)obj - sizeof(GC_Header));
    uint32_t cap = m->capacity;
    for (uint32_t i = 0; i < cap * 2; i++) {
        trace_mark_value(gc, m->entries[i]);
    }
}

/* Closure: iterate upvalues[] flex array */
static void trace_closure(GC_Instance* gc, void* obj) {
    ObjClosure* closure = (ObjClosure*)((char*)obj - sizeof(GC_Header));
    for (uint32_t i = 0; i < closure->upvalue_count; i++) {
        if (closure->upvalues[i]) {
            gc_mark_object(gc, (char*)closure->upvalues[i] + sizeof(GC_Header));
        }
    }
}

/* Func: trace constants pool (Values may contain GC pointers) and name.
 * code array is raw uint32_t — no GC pointers inside. */
static void trace_func(GC_Instance* gc, void* obj) {
    ObjFunc* func = (ObjFunc*)((char*)obj - sizeof(GC_Header));
    for (uint32_t i = 0; i < func->const_count; i++) {
        trace_mark_value(gc, func->constants[i]);
    }
    if (func->name) {
        gc_mark_object(gc, (char*)func->name + sizeof(GC_Header));
    }
}

/* Upvalue: mark the next chain */
static void trace_upvalue(GC_Instance* gc, void* obj) {
    ObjUpvalue* uv = (ObjUpvalue*)((char*)obj - sizeof(GC_Header));
    if (uv->next) {
        gc_mark_object(gc, (char*)uv->next + sizeof(GC_Header));
    }
}

/* Helper: allocate a type descriptor from PHMAS pool */
static GC_TypeDescriptor* alloc_type_desc(VM_Instance* vm, size_t extra_bytes) {
    size_t total = sizeof(GC_TypeDescriptor) + extra_bytes;
    phmas_t* heap = (phmas_t*)vm->allocator.ctx;
    GC_TypeDescriptor* desc = (GC_TypeDescriptor*)phmas_malloc(heap, total);
    if (desc) memset(desc, 0, total);
    return desc;
}

void vm_register_types(VM_Instance* vm) {
    if (!vm || !vm->gc) return;

    GC_Instance* gc = vm->gc;

    /* TYPE_STRING: no interior pointers */
    {
        GC_TypeDescriptor* desc = alloc_type_desc(vm, 0);
        if (!desc) return;
        desc->type_id = TYPE_STRING;
        desc->type_name = "string";
        desc->pointer_offset_count = 0;
        gc_register_type(gc, desc);
    }

    /* TYPE_ARRAY: elements pointer + custom tracer for element iteration */
    {
        GC_TypeDescriptor* desc = alloc_type_desc(vm, 1 * sizeof(uint16_t));
        if (!desc) return;
        desc->type_id = TYPE_ARRAY;
        desc->type_name = "array";
        desc->pointer_offset_count = 1;
        desc->pointer_offsets[0] = (uint16_t)(sizeof(GC_Header) + offsetof(ObjArray, elements));
        desc->flags = GC_TYPE_HAS_CUSTOM_TRACER;
        desc->custom_tracer = trace_array;
        gc_register_type(gc, desc);
    }

    /* TYPE_MAP: custom tracer iterates all key-value entries */
    {
        GC_TypeDescriptor* desc = alloc_type_desc(vm, 0);
        if (!desc) return;
        desc->type_id = TYPE_MAP;
        desc->type_name = "map";
        desc->pointer_offset_count = 0;
        desc->flags = GC_TYPE_HAS_CUSTOM_TRACER;
        desc->custom_tracer = trace_map;
        gc_register_type(gc, desc);
    }

    /* TYPE_FUNC: code/constants/name traced by custom tracer (code is raw data) */
    {
        GC_TypeDescriptor* desc = alloc_type_desc(vm, 0);
        if (!desc) return;
        desc->type_id = TYPE_FUNC;
        desc->type_name = "function";
        desc->pointer_offset_count = 0; /* handled by custom tracer */
        desc->flags = GC_TYPE_HAS_CUSTOM_TRACER;
        desc->custom_tracer = trace_func;
        gc_register_type(gc, desc);
    }

    /* TYPE_MUTEX: no interior GC pointers */
    {
        GC_TypeDescriptor* desc = alloc_type_desc(vm, 0);
        if (!desc) return;
        desc->type_id = TYPE_MUTEX;
        desc->type_name = "mutex";
        desc->pointer_offset_count = 0;
        gc_register_type(gc, desc);
    }

    /* TYPE_THREAD: pointer to VM_Thread */
    {
        GC_TypeDescriptor* desc = alloc_type_desc(vm, 1 * sizeof(uint16_t));
        if (!desc) return;
        desc->type_id = TYPE_THREAD;
        desc->type_name = "thread";
        desc->pointer_offset_count = 1;
        desc->pointer_offsets[0] = (uint16_t)(sizeof(GC_Header) + offsetof(ObjThread, vm_thread));
        gc_register_type(gc, desc);
    }

    /* TYPE_UPVALUE: next chain + custom tracer */
    {
        GC_TypeDescriptor* desc = alloc_type_desc(vm, 1 * sizeof(uint16_t));
        if (!desc) return;
        desc->type_id = TYPE_UPVALUE;
        desc->type_name = "upvalue";
        desc->pointer_offset_count = 1;
        desc->pointer_offsets[0] = (uint16_t)(sizeof(GC_Header) + offsetof(ObjUpvalue, next));
        desc->flags = GC_TYPE_HAS_CUSTOM_TRACER;
        desc->custom_tracer = trace_upvalue;
        gc_register_type(gc, desc);
    }

    /* TYPE_CLOSURE: func pointer + custom tracer for upvalues[] */
    {
        GC_TypeDescriptor* desc = alloc_type_desc(vm, 1 * sizeof(uint16_t));
        if (!desc) return;
        desc->type_id = TYPE_CLOSURE;
        desc->type_name = "closure";
        desc->pointer_offset_count = 1;
        desc->pointer_offsets[0] = (uint16_t)(sizeof(GC_Header) + offsetof(ObjClosure, func));
        desc->flags = GC_TYPE_HAS_CUSTOM_TRACER;
        desc->custom_tracer = trace_closure;
        gc_register_type(gc, desc);
    }
}
