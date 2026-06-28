/**
 * VM Value Representation
 *
 * Tagged union — simple, portable, and the GC root scanner can
 * trivially distinguish GC pointers from immediate values.
 */

#ifndef VM_VALUE_H
#define VM_VALUE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ================================================================
 * Value Types
 * ================================================================ */

typedef enum {
    VAL_NIL,
    VAL_BOOL,
    VAL_INT,
    VAL_FLOAT,
    VAL_STRING,      /* GC-managed */
    VAL_ARRAY,       /* GC-managed */
    VAL_MAP,         /* GC-managed */
    VAL_FUNC,        /* GC-managed */
    VAL_NATIVE,      /* non-GC C function pointer */
    VAL_MUTEX,       /* GC-managed */
    VAL_THREAD,      /* GC-managed */
    VAL_UPVALUE,     /* GC-managed (internal) */
    VAL_WEAKREF      /* GC-managed (Phase 6+) */
} ValueType;

/* ================================================================
 * Value
 *
 * Layout: 16 bytes on 64-bit systems (8B type tag + 8B union).
 * The GC root scanner checks (type >= VAL_STRING && type <= VAL_WEAKREF)
 * to distinguish GC-managed pointers from immediate values.
 * ================================================================ */

typedef struct {
    ValueType type;
    union {
        int64_t   as_int;
        double    as_float;
        bool      as_bool;
        void*     as_obj;      /* GC-managed object pointer */
    };
} Value;

/* ================================================================
 * Convenience constructors
 * ================================================================ */

static inline Value val_nil(void) {
    Value v = { VAL_NIL, { .as_int = 0 } };
    return v;
}

static inline Value val_bool(bool b) {
    Value v = { VAL_BOOL, { .as_bool = b } };
    return v;
}

static inline Value val_int(int64_t i) {
    Value v = { VAL_INT, { .as_int = i } };
    return v;
}

static inline Value val_float(double f) {
    Value v = { VAL_FLOAT, { .as_float = f } };
    return v;
}

static inline Value val_obj(ValueType type, void* obj) {
    Value v = { type, { .as_obj = obj } };
    return v;
}

/* ================================================================
 * Type checking helpers
 * ================================================================ */

static inline bool val_is_gc_managed(Value v) {
    return v.type >= VAL_STRING && v.type <= VAL_WEAKREF && v.as_obj != NULL;
}

static inline bool val_is_nil(Value v)      { return v.type == VAL_NIL; }
static inline bool val_is_bool(Value v)     { return v.type == VAL_BOOL; }
static inline bool val_is_int(Value v)      { return v.type == VAL_INT; }
static inline bool val_is_float(Value v)    { return v.type == VAL_FLOAT; }
static inline bool val_is_number(Value v)   { return v.type == VAL_INT || v.type == VAL_FLOAT; }
static inline bool val_is_string(Value v)   { return v.type == VAL_STRING; }
static inline bool val_is_array(Value v)    { return v.type == VAL_ARRAY; }
static inline bool val_is_map(Value v)      { return v.type == VAL_MAP; }
static inline bool val_is_func(Value v)     { return v.type == VAL_FUNC; }
static inline bool val_is_native(Value v)   { return v.type == VAL_NATIVE; }

/* ================================================================
 * Type name for error messages / typeof()
 * ================================================================ */

static inline const char* val_type_name(ValueType type) {
    switch (type) {
        case VAL_NIL:     return "nil";
        case VAL_BOOL:    return "bool";
        case VAL_INT:     return "int";
        case VAL_FLOAT:   return "float";
        case VAL_STRING:  return "string";
        case VAL_ARRAY:   return "array";
        case VAL_MAP:     return "map";
        case VAL_FUNC:    return "function";
        case VAL_NATIVE:  return "native";
        case VAL_MUTEX:   return "mutex";
        case VAL_THREAD:  return "thread";
        case VAL_UPVALUE: return "upvalue";
        case VAL_WEAKREF: return "weakref";
        default:          return "unknown";
    }
}

/* ================================================================
 * Value comparison
 * ================================================================ */

bool val_equals(Value a, Value b);
bool val_truthy(Value v);

#ifdef __cplusplus
}
#endif

#endif /* VM_VALUE_H */
