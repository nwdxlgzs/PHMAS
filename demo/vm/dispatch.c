/**
 * VM Dispatch Loop — Bytecode Interpreter
 *
 * Stack-based, token-threaded (switch-based) dispatch.
 * Every opcode is a 32-bit instruction: [opcode:8 | operand:24].
 *
 * Execution model:
 *   - ip: instruction pointer into current function's code array
 *   - sp: stack top pointer (grows upward)
 *   - fp: current call frame
 *   - stack: per-thread operand stack (array of Value)
 *
 * SafePoint checks occur at OP_SAFEPOINT instructions and when
 * the safepoint interval counter expires.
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
#include <stdarg.h>

/* ================================================================
 * Forward declarations
 * ================================================================ */

typedef struct ObjFunc    ObjFunc;
typedef struct ObjClosure ObjClosure;
typedef struct ObjUpvalue ObjUpvalue;
typedef struct ObjString  ObjString;
typedef struct ObjArray   ObjArray;
typedef struct ObjMap     ObjMap;
typedef struct ObjMutex   ObjMutex;
typedef struct ObjThread  ObjThread;
typedef struct CallFrame  CallFrame;

/* Object type forward structs (defined in objects.c) */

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

#define MAP_TOMBSTONE ((uint64_t)0xDEADBEEFDEADBEEF)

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
    struct ObjString* name;
    uint32_t    upvalue_count;
};

/* GC_Header is at (char*)this - sizeof(GC_Header).
 * The _gc_type_tag field below is a TYPE TAG ONLY — it is NOT the real GC header. */
struct ObjClosure {
    GC_Header   _gc_type_tag;
    ObjFunc*    func;
    uint32_t    upvalue_count;
    ObjUpvalue* upvalues[];
};

/* GC_Header is at (char*)this - sizeof(GC_Header).
 * The _gc_type_tag field below is a TYPE TAG ONLY — it is NOT the real GC header. */
struct ObjUpvalue {
    GC_Header   _gc_type_tag;
    Value*      location;
    Value       closed_value;
    struct ObjUpvalue* next;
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
 * Type ID constants (must match objects.c)
 * ================================================================ */

#define TYPE_STRING   4
#define TYPE_ARRAY    5
#define TYPE_MAP      6
#define TYPE_FUNC     7
#define TYPE_MUTEX    9
#define TYPE_THREAD   10
#define TYPE_UPVALUE  11
#define TYPE_CLOSURE  12

/* ================================================================
 * VM_Thread lifecycle (basic — full impl in thread.c)
 * ================================================================ */

VM_Thread* vm_thread_create(VM_Instance* vm, uint32_t id);
void vm_thread_destroy(VM_Thread* thread);
void vm_thread_init_stack(VM_Thread* thread, uint32_t stack_size);
int  vm_thread_execute(VM_Thread* thread, ObjFunc* func);

/* ================================================================
 * String interning / allocation helpers (from objects.c)
 * ================================================================ */

extern ObjString* objstring_alloc_vm(VM_Instance* vm, const char* chars, uint32_t len);
extern ObjArray*  objarray_alloc_vm(VM_Instance* vm, uint32_t init_cap);
extern ObjMap*    objmap_alloc_vm(VM_Instance* vm, uint32_t init_cap);

/* ================================================================
 * Runtime error helpers
 * ================================================================ */

static void runtime_error(VM_Instance* vm, VM_Thread* thread, const char* format, ...) {
    char msg[512];
    va_list args;
    va_start(args, format);
    vsnprintf(msg, sizeof(msg), format, args);
    va_end(args);
    vm_panic(vm, thread, "%s", msg);
}

/* ================================================================
 * Stack helpers
 * ================================================================ */

void push(VM_Thread* thread, Value v) {
    if ((size_t)(thread->sp - thread->stack) >= thread->stack_size) {
        runtime_error(thread->vm, thread, "stack overflow");
        return;
    }
    *thread->sp++ = v;
}

Value pop(VM_Thread* thread) {
    if (thread->sp <= thread->stack) {
        runtime_error(thread->vm, thread, "stack underflow");
        return val_nil();
    }
    return *--thread->sp;
}

Value peek(VM_Thread* thread, int distance) {
    return *(thread->sp - 1 - distance);
}

/* ================================================================
 * Native call dispatch
 * ================================================================ */

static bool call_native(VM_Thread* thread, uint32_t native_idx, uint32_t nargs) {
    VM_Instance* vm = thread->vm;
    if (native_idx >= vm->native_count || !vm->natives[native_idx]) {
        runtime_error(vm, thread, "undefined native function #%u", native_idx);
        return false;
    }
    return vm->natives[native_idx](vm, thread, (int)nargs);
}

/* ================================================================
 * Number conversion
 * ================================================================ */

static bool val_to_double(Value v, double* out) {
    if (v.type == VAL_INT)    { *out = (double)v.as_int; return true; }
    if (v.type == VAL_FLOAT)  { *out = v.as_float; return true; }
    return false;
}

static Value num_to_val(double d) {
    /* If the double fits exactly in int64, store as int */
    if (d >= (double)INT64_MIN && d <= (double)INT64_MAX) {
        int64_t i = (int64_t)d;
        if ((double)i == d) return val_int(i);
    }
    return val_float(d);
}

/* ================================================================
 * Main Dispatch Loop
 * ================================================================ */

int vm_thread_execute(VM_Thread* thread, ObjFunc* func) {
    VM_Instance* vm = thread->vm;
    GC_Instance* gc = vm->gc;

    /* Set up initial call frame */
    CallFrame* frame = &thread->frames[0];
    thread->frame_count = 1;
    thread->fp = frame;
    frame->closure = NULL; /* top-level has no closure */
    frame->ip = (uint8_t*)func->code;
    frame->sp_base = thread->stack;
    frame->locals = thread->stack;
    frame->local_count = func->arity;
    frame->prev = NULL;

    thread->sp = thread->stack;
    thread->ip = frame->ip;

    /* Register this thread with the GC */
    gc_thread_register(gc);

    /* Dispatch loop */
    for (;;) {
        /* Sync frame with thread->fp — CALL/RET update thread->fp,
         * and the switch cases below rely on `frame` being current. */
        frame = thread->fp;

        /* Fetch */
        uint32_t instr = *(uint32_t*)thread->ip;
        thread->ip += 4;
        uint8_t  op = instr_opcode(instr);
        uint32_t operand = instr_operand(instr);

#ifdef VM_TRACE
        fprintf(stderr, "[trace] %04zx: %-16s %u\n",
                (size_t)(thread->ip - (uint8_t*)func->code - 4),
                opcode_name((OpCode)op), operand);
#endif

        switch (op) {

        /* ============================================================
         * Constants
         * ============================================================ */
        case OP_PUSH_CONST:
            if (operand < func->const_count) {
                push(thread, func->constants[operand]);
            }
            break;

        case OP_PUSH_NIL:
            push(thread, val_nil());
            break;

        case OP_PUSH_TRUE:
            push(thread, val_bool(true));
            break;

        case OP_PUSH_FALSE:
            push(thread, val_bool(false));
            break;

        case OP_PUSH_INT: {
            int32_t val = instr_jump_offset(operand); /* sign extend */
            push(thread, val_int(val));
            break;
        }

        case OP_PUSH_INT64:
            if (operand < func->const_count) {
                push(thread, func->constants[operand]);
            }
            break;

        /* ============================================================
         * Stack operations
         * ============================================================ */
        case OP_POP:
            pop(thread);
            break;

        case OP_POPN:
            for (uint32_t i = 0; i < operand && thread->sp > thread->stack; i++) {
                pop(thread);
            }
            break;

        case OP_DUP:
            push(thread, peek(thread, 0));
            break;

        case OP_SWAP: {
            Value a = pop(thread);
            Value b = pop(thread);
            push(thread, a);
            push(thread, b);
            break;
        }

        /* ============================================================
         * Local variables
         * ============================================================ */
        case OP_LOAD_LOCAL:
            if (operand < frame->local_count) {
                push(thread, frame->locals[operand]);
            } else {
                runtime_error(vm, thread, "invalid local index %u", operand);
            }
            break;

        case OP_STORE_LOCAL:
            if (operand < frame->local_count) {
                frame->locals[operand] = peek(thread, 0);
            } else {
                runtime_error(vm, thread, "invalid local index %u", operand);
            }
            break;

        /* ============================================================
         * Global variables
         * ============================================================ */
        case OP_LOAD_GLOBAL:
            if (operand < vm->global_count) {
                push(thread, vm->global_values[operand]);
            } else {
                runtime_error(vm, thread, "invalid global slot %u", operand);
            }
            break;

        case OP_STORE_GLOBAL:
            if (operand < vm->global_count) {
                vm->global_values[operand] = peek(thread, 0);
            } else {
                runtime_error(vm, thread, "invalid global slot %u", operand);
            }
            break;

        case OP_DEF_GLOBAL:
            /* Declare a global without initializing — no-op for fixed-size table */
            break;

        /* ============================================================
         * Arithmetic
         * ============================================================ */
        case OP_ADD: {
            Value b = pop(thread);
            Value a = pop(thread);

            if (a.type == VAL_STRING || b.type == VAL_STRING) {
                /* String concatenation: convert both to string, then concat */
                char bufa[512], bufb[512];
                const char *sa, *sb;
                uint32_t lena, lenb;

                /* Convert a to C string */
                if (a.type == VAL_STRING) {
                    ObjString* os = (ObjString*)((char*)a.as_obj - sizeof(GC_Header));
                    sa = os->data; lena = os->len;
                } else {
                    switch (a.type) {
                        case VAL_NIL:    sa = "nil";  lena = 3; break;
                        case VAL_BOOL:   sa = a.as_bool ? "true" : "false";
                                         lena = a.as_bool ? 4 : 5; break;
                        case VAL_INT:    lena = (uint32_t)snprintf(bufa, sizeof(bufa), "%lld", (long long)a.as_int);
                                         sa = bufa; break;
                        case VAL_FLOAT:  lena = (uint32_t)snprintf(bufa, sizeof(bufa), "%g", a.as_float);
                                         sa = bufa; break;
                        default:         lena = (uint32_t)snprintf(bufa, sizeof(bufa), "<%s>", val_type_name(a.type));
                                         sa = bufa; break;
                    }
                }
                /* Convert b to C string */
                if (b.type == VAL_STRING) {
                    ObjString* os = (ObjString*)((char*)b.as_obj - sizeof(GC_Header));
                    sb = os->data; lenb = os->len;
                } else {
                    switch (b.type) {
                        case VAL_NIL:    sb = "nil";  lenb = 3; break;
                        case VAL_BOOL:   sb = b.as_bool ? "true" : "false";
                                         lenb = b.as_bool ? 4 : 5; break;
                        case VAL_INT:    lenb = (uint32_t)snprintf(bufb, sizeof(bufb), "%lld", (long long)b.as_int);
                                         sb = bufb; break;
                        case VAL_FLOAT:  lenb = (uint32_t)snprintf(bufb, sizeof(bufb), "%g", b.as_float);
                                         sb = bufb; break;
                        default:         lenb = (uint32_t)snprintf(bufb, sizeof(bufb), "<%s>", val_type_name(b.type));
                                         sb = bufb; break;
                    }
                }

                /* Build combined string in temp buffer, then allocate. */
                uint32_t total = lena + lenb;
                char tmp_stack[1024];
                char* tmp = tmp_stack;
                if (total >= sizeof(tmp_stack)) {
                    phmas_t* heap = (phmas_t*)vm->allocator.ctx;
                    tmp = (char*)phmas_malloc(heap, total);
                }
                if (!tmp) { push(thread, val_nil()); break; }
                memcpy(tmp, sa, lena);
                memcpy(tmp + lena, sb, lenb);
                ObjString* result = objstring_alloc_vm(vm, tmp, total);
                if (total >= sizeof(tmp_stack) && tmp) {
                    phmas_t* heap = (phmas_t*)vm->allocator.ctx;
                    phmas_free(heap, tmp);
                }
                push(thread, result
                    ? val_obj(VAL_STRING, (char*)result + sizeof(GC_Header))
                    : val_nil());
            } else {
                double da, db;
                if (val_to_double(a, &da) && val_to_double(b, &db)) {
                    push(thread, num_to_val(da + db));
                } else {
                    runtime_error(vm, thread, "cannot add %s and %s",
                                  val_type_name(a.type), val_type_name(b.type));
                }
            }
            break;
        }

        case OP_SUB: {
            Value b = pop(thread);
            Value a = pop(thread);
            double da, db;
            if (val_to_double(a, &da) && val_to_double(b, &db)) {
                push(thread, num_to_val(da - db));
            } else {
                runtime_error(vm, thread, "cannot subtract %s and %s",
                              val_type_name(a.type), val_type_name(b.type));
            }
            break;
        }

        case OP_MUL: {
            Value b = pop(thread);
            Value a = pop(thread);
            double da, db;
            if (val_to_double(a, &da) && val_to_double(b, &db)) {
                push(thread, num_to_val(da * db));
            } else {
                runtime_error(vm, thread, "cannot multiply %s and %s",
                              val_type_name(a.type), val_type_name(b.type));
            }
            break;
        }

        case OP_DIV: {
            Value b = pop(thread);
            Value a = pop(thread);
            double da, db;
            if (val_to_double(a, &da) && val_to_double(b, &db)) {
                if (db == 0.0) {
                    runtime_error(vm, thread, "division by zero");
                } else {
                    /* int/int → float */
                    push(thread, val_float(da / db));
                }
            } else {
                runtime_error(vm, thread, "cannot divide %s and %s",
                              val_type_name(a.type), val_type_name(b.type));
            }
            break;
        }

        case OP_MOD: {
            Value b = pop(thread);
            Value a = pop(thread);
            double da, db;
            if (val_to_double(a, &da) && val_to_double(b, &db)) {
                if (db == 0.0) {
                    runtime_error(vm, thread, "modulo by zero");
                } else {
                    push(thread, num_to_val(fmod(da, db)));
                }
            } else {
                runtime_error(vm, thread, "cannot modulo %s and %s",
                              val_type_name(a.type), val_type_name(b.type));
            }
            break;
        }

        case OP_POW: {
            Value b = pop(thread);
            Value a = pop(thread);
            double da, db;
            if (val_to_double(a, &da) && val_to_double(b, &db)) {
                push(thread, num_to_val(pow(da, db)));
            } else {
                runtime_error(vm, thread, "cannot exponentiate %s and %s",
                              val_type_name(a.type), val_type_name(b.type));
            }
            break;
        }

        case OP_NEG: {
            Value a = pop(thread);
            if (a.type == VAL_INT && a.as_int == INT64_MIN) {
                /* -INT64_MIN overflows int64 (two's complement asymmetry);
                 * produce the correct result as a float. */
                push(thread, val_float(-(double)INT64_MIN));
            } else if (a.type == VAL_INT) {
                push(thread, val_int(-a.as_int));
            } else if (a.type == VAL_FLOAT) {
                push(thread, val_float(-a.as_float));
            } else {
                runtime_error(vm, thread, "cannot negate %s", val_type_name(a.type));
            }
            break;
        }

        /* ============================================================
         * Bitwise
         * ============================================================ */
        case OP_BIT_AND: {
            Value b = pop(thread);
            Value a = pop(thread);
            if (a.type == VAL_INT && b.type == VAL_INT) {
                push(thread, val_int(a.as_int & b.as_int));
            } else {
                runtime_error(vm, thread, "bitwise AND requires int operands");
            }
            break;
        }

        case OP_BIT_OR: {
            Value b = pop(thread);
            Value a = pop(thread);
            if (a.type == VAL_INT && b.type == VAL_INT) {
                push(thread, val_int(a.as_int | b.as_int));
            } else {
                runtime_error(vm, thread, "bitwise OR requires int operands");
            }
            break;
        }

        case OP_BIT_XOR: {
            Value b = pop(thread);
            Value a = pop(thread);
            if (a.type == VAL_INT && b.type == VAL_INT) {
                push(thread, val_int(a.as_int ^ b.as_int));
            } else {
                runtime_error(vm, thread, "bitwise XOR requires int operands");
            }
            break;
        }

        case OP_BIT_NOT: {
            Value a = pop(thread);
            if (a.type == VAL_INT) {
                push(thread, val_int(~a.as_int));
            } else {
                runtime_error(vm, thread, "bitwise NOT requires int operand");
            }
            break;
        }

        case OP_SHL: {
            Value b = pop(thread);
            Value a = pop(thread);
            if (a.type == VAL_INT && b.type == VAL_INT) {
                int shift = (int)(b.as_int & 63);
                push(thread, val_int(a.as_int << shift));
            } else {
                runtime_error(vm, thread, "shift requires int operands");
            }
            break;
        }

        case OP_SHR: {
            Value b = pop(thread);
            Value a = pop(thread);
            if (a.type == VAL_INT && b.type == VAL_INT) {
                int shift = (int)(b.as_int & 63);
                push(thread, val_int(a.as_int >> shift)); /* arithmetic */
            } else {
                runtime_error(vm, thread, "shift requires int operands");
            }
            break;
        }

        case OP_USHR: {
            Value b = pop(thread);
            Value a = pop(thread);
            if (a.type == VAL_INT && b.type == VAL_INT) {
                int shift = (int)(b.as_int & 63);
                push(thread, val_int((int64_t)((uint64_t)a.as_int >> shift)));
            } else {
                runtime_error(vm, thread, "logical shift requires int operands");
            }
            break;
        }

        /* ============================================================
         * Comparison
         * ============================================================ */
        case OP_EQ:
        case OP_NEQ:
        case OP_LT:
        case OP_LE:
        case OP_GT:
        case OP_GE: {
            Value b = pop(thread);
            Value a = pop(thread);
            bool result = false;

            if (a.type == VAL_NIL && b.type == VAL_NIL) {
                result = (op == OP_EQ);
            } else if (a.type == VAL_BOOL && b.type == VAL_BOOL) {
                switch (op) {
                    case OP_EQ: result = (a.as_bool == b.as_bool); break;
                    case OP_NEQ: result = (a.as_bool != b.as_bool); break;
                    default: runtime_error(vm, thread, "cannot compare booleans with ordering operators"); break;
                }
            } else if ((a.type == VAL_INT || a.type == VAL_FLOAT) &&
                       (b.type == VAL_INT || b.type == VAL_FLOAT)) {
                double da, db;
                val_to_double(a, &da);
                val_to_double(b, &db);
                switch (op) {
                    case OP_EQ: result = (da == db); break;
                    case OP_NEQ: result = (da != db); break;
                    case OP_LT: result = (da < db); break;
                    case OP_LE: result = (da <= db); break;
                    case OP_GT: result = (da > db); break;
                    case OP_GE: result = (da >= db); break;
                }
            } else if (a.type == VAL_STRING && b.type == VAL_STRING) {
                ObjString* sa = (ObjString*)((char*)a.as_obj - sizeof(GC_Header));
                ObjString* sb = (ObjString*)((char*)b.as_obj - sizeof(GC_Header));
                int cmp = 0;
                uint32_t min_len = sa->len < sb->len ? sa->len : sb->len;
                cmp = memcmp(sa->data, sb->data, min_len);
                if (cmp == 0) cmp = (sa->len < sb->len) ? -1 : (sa->len > sb->len) ? 1 : 0;
                switch (op) {
                    case OP_EQ: result = (cmp == 0); break;
                    case OP_NEQ: result = (cmp != 0); break;
                    case OP_LT: result = (cmp < 0); break;
                    case OP_LE: result = (cmp <= 0); break;
                    case OP_GT: result = (cmp > 0); break;
                    case OP_GE: result = (cmp >= 0); break;
                }
            } else {
                /* Reference comparison for objects */
                switch (op) {
                    case OP_EQ: result = (a.as_obj == b.as_obj); break;
                    case OP_NEQ: result = (a.as_obj != b.as_obj); break;
                    default: runtime_error(vm, thread, "cannot compare %s and %s with ordering operators",
                                           val_type_name(a.type), val_type_name(b.type)); break;
                }
            }
            push(thread, val_bool(result));
            break;
        }

        /* ============================================================
         * Logical NOT
         * ============================================================ */
        case OP_NOT: {
            Value a = pop(thread);
            push(thread, val_bool(!val_truthy(a)));
            break;
        }

        /* ============================================================
         * Control flow
         * ============================================================ */
        case OP_JMP: {
            int32_t offset = instr_jump_offset(operand);
            thread->ip += offset * (int32_t)sizeof(uint32_t);
            break;
        }

        case OP_JMP_IF_FALSE: {
            Value cond = pop(thread);
            if (!val_truthy(cond)) {
                int32_t offset = instr_jump_offset(operand);
                thread->ip += offset * (int32_t)sizeof(uint32_t);
            }
            break;
        }

        case OP_JMP_IF_TRUE: {
            Value cond = pop(thread);
            if (val_truthy(cond)) {
                int32_t offset = instr_jump_offset(operand);
                thread->ip += offset * (int32_t)sizeof(uint32_t);
            }
            break;
        }

        case OP_LOOP: {
            int32_t offset = instr_jump_offset(operand);
            thread->ip += offset * (int32_t)sizeof(uint32_t);
            break;
        }

        /* ============================================================
         * Calls
         * ============================================================ */
        case OP_CALL: {
            uint32_t nargs = operand;
            Value callee = peek(thread, (int)nargs);

            if (callee.type == VAL_NATIVE) {
                /* Native function call.
                 * call_native pops nargs args and pushes 1 result.
                 * We must also remove the callee from the stack. */
                uint32_t native_idx = (uint32_t)(uintptr_t)callee.as_obj;
                if (!call_native(thread, native_idx, nargs)) {
                    /* Native call failed — error already reported */
                }
                /* Stack is now: ..., callee, result.
                 * Pop result, discard callee, push result back. */
                Value result = pop(thread);
                pop(thread); /* discard callee */
                push(thread, result);
            } else if (callee.type == VAL_FUNC) {
                /* Closure call */
                ObjClosure* closure = (ObjClosure*)((char*)callee.as_obj - sizeof(GC_Header));
                ObjFunc* callee_func = closure->func;

                if (nargs != callee_func->arity) {
                    runtime_error(vm, thread, "expected %u arguments, got %u",
                                  callee_func->arity, nargs);
                    break;
                }

                /* Check frame limit */
                if (thread->frame_count >= MAX_CALL_FRAMES) {
                    runtime_error(vm, thread, "call stack overflow");
                    break;
                }

                /* Set up new call frame */
                CallFrame* new_frame = &thread->frames[thread->frame_count++];
                new_frame->closure = closure;
                new_frame->ip = thread->ip;
                new_frame->sp_base = thread->sp - nargs - 1; /* base of this call */
                new_frame->locals = thread->sp - nargs;       /* args become locals */
                new_frame->local_count = callee_func->arity;
                new_frame->prev = thread->fp;

                thread->fp = new_frame;

                /* Jump to callee */
                thread->ip = (uint8_t*)callee_func->code;
            } else {
                runtime_error(vm, thread, "cannot call %s", val_type_name(callee.type));
            }
            break;
        }

        case OP_RET: {
            Value result = pop(thread);
            CallFrame* old_frame = thread->fp;

            if (old_frame->prev == NULL) {
                /* Returning from top-level — halt */
                gc_thread_unregister(gc);
                return 0;
            }

            /* Pop frame */
            thread->frame_count--;
            thread->fp = old_frame->prev;
            thread->sp = old_frame->sp_base;
            thread->ip = old_frame->ip;

            /* Push return value */
            push(thread, result);
            break;
        }

        case OP_RET_NIL: {
            CallFrame* old_frame = thread->fp;

            if (old_frame->prev == NULL) {
                gc_thread_unregister(gc);
                return 0;
            }

            thread->frame_count--;
            thread->fp = old_frame->prev;
            thread->sp = old_frame->sp_base;
            thread->ip = old_frame->ip;
            push(thread, val_nil());
            break;
        }

        /* ============================================================
         * Objects
         * ============================================================ */
        case OP_NEW_ARRAY: {
            uint32_t cap = operand;
            ObjArray* arr = objarray_alloc_vm(vm, cap > 0 ? cap : 8);
            if (!arr) {
                runtime_error(vm, thread, "out of memory creating array");
                break;
            }
            push(thread, val_obj(VAL_ARRAY, (char*)arr + sizeof(GC_Header)));
            break;
        }

        case OP_NEW_MAP: {
            uint32_t cap = operand;
            ObjMap* map = objmap_alloc_vm(vm, cap > 0 ? cap : 8);
            if (!map) {
                runtime_error(vm, thread, "out of memory creating map");
                break;
            }
            push(thread, val_obj(VAL_MAP, (char*)map + sizeof(GC_Header)));
            break;
        }

        case OP_INDEX_GET: {
            Value key = pop(thread);
            Value obj = pop(thread);

            if (obj.type == VAL_ARRAY) {
                ObjArray* arr = (ObjArray*)((char*)obj.as_obj - sizeof(GC_Header));
                if (key.type != VAL_INT) {
                    runtime_error(vm, thread, "array index must be int, got %s",
                                  val_type_name(key.type));
                    break;
                }
                int64_t idx = key.as_int;
                if (idx < 0 || (uint64_t)idx >= arr->length) {
                    runtime_error(vm, thread, "array index out of bounds: %lld (len=%u)",
                                  (long long)idx, arr->length);
                    break;
                }
                push(thread, arr->elements[idx]);
            } else if (obj.type == VAL_MAP) {
                ObjMap* map = (ObjMap*)((char*)obj.as_obj - sizeof(GC_Header));
                uint32_t cap = map->capacity;
                uint32_t mask = cap - 1;
                /* Hash: string keys use FNV hash, int/other use value bits */
                uint32_t h;
                if (key.type == VAL_STRING) {
                    ObjString* ks = (ObjString*)((char*)key.as_obj - sizeof(GC_Header));
                    h = ks ? ks->hash : 0;
                } else {
                    h = (uint32_t)(uintptr_t)key.as_obj;
                }
                uint32_t idx = h & mask;
                for (uint32_t i = 0; i < cap; i++) {
                    uint32_t slot = (idx + i) & mask;
                    Value entry_key = map->entries[slot * 2];
                    if (entry_key.type == VAL_NIL) {
                        break; /* not found */
                    }
                    if (val_equals(entry_key, key)) {
                        push(thread, map->entries[slot * 2 + 1]);
                        goto index_get_done;
                    }
                }
                push(thread, val_nil()); /* key not found */
                index_get_done:;
            } else if (obj.type == VAL_STRING) {
                ObjString* str = (ObjString*)((char*)obj.as_obj - sizeof(GC_Header));
                if (key.type != VAL_INT) {
                    runtime_error(vm, thread, "string index must be int");
                    break;
                }
                int64_t idx = key.as_int;
                if (idx < 0 || (uint64_t)idx >= str->len) {
                    runtime_error(vm, thread, "string index out of bounds");
                    break;
                }
                char buf[2] = { str->data[idx], '\0' };
                ObjString* sch = objstring_alloc_vm(vm, buf, 1);
                push(thread, val_obj(VAL_STRING, (char*)sch + sizeof(GC_Header)));
            } else {
                runtime_error(vm, thread, "cannot index into %s",
                              val_type_name(obj.type));
            }
            break;
        }

        case OP_INDEX_SET: {
            Value val = pop(thread);
            Value key = pop(thread);
            Value obj = pop(thread);

            if (obj.type == VAL_ARRAY) {
                ObjArray* arr = (ObjArray*)((char*)obj.as_obj - sizeof(GC_Header));
                if (key.type != VAL_INT) {
                    runtime_error(vm, thread, "array index must be int");
                    break;
                }
                int64_t idx = key.as_int;
                if (idx < 0 || (uint64_t)idx >= arr->length) {
                    runtime_error(vm, thread, "array index out of bounds");
                    break;
                }
                arr->elements[idx] = val;
            } else if (obj.type == VAL_MAP) {
                ObjMap* map = (ObjMap*)((char*)obj.as_obj - sizeof(GC_Header));
                uint32_t cap = map->capacity;
                uint32_t mask = cap - 1;
                /* Hash: string keys use FNV hash, others use value bits */
                uint32_t h;
                if (key.type == VAL_STRING) {
                    ObjString* ks = (ObjString*)((char*)key.as_obj - sizeof(GC_Header));
                    h = ks ? ks->hash : 0;
                } else {
                    h = (uint32_t)(uintptr_t)key.as_obj;
                }
                uint32_t idx = h & mask;
                for (uint32_t i = 0; i < cap; i++) {
                    uint32_t slot = (idx + i) & mask;
                    Value* entry_key = &map->entries[slot * 2];
                    Value* entry_val = &map->entries[slot * 2 + 1];
                    if (entry_key->type == VAL_NIL ||
                        val_equals(*entry_key, key)) {
                        if (entry_key->type == VAL_NIL) map->count++;
                        *entry_key = key;
                        *entry_val = val;
                        goto index_set_done;
                    }
                }
                index_set_done:;
            } else {
                runtime_error(vm, thread, "cannot index-set on %s",
                              val_type_name(obj.type));
            }
            push(thread, val); /* return assigned value */
            break;
        }

        case OP_ARRAY_PUSH: {
            Value val = pop(thread);
            Value arr_val = pop(thread);
            if (arr_val.type != VAL_ARRAY) {
                runtime_error(vm, thread, "push() requires array");
                break;
            }
            ObjArray* arr = (ObjArray*)((char*)arr_val.as_obj - sizeof(GC_Header));
            if (arr->length >= arr->capacity) {
                /* Grow array */
                uint32_t new_cap = arr->capacity * 2;
                if (new_cap < 8) new_cap = 8;
                size_t new_size = new_cap * sizeof(Value);
                Value* new_elements = (Value*)vm_alloc_object(vm, new_size, TYPE_ARRAY);
                if (!new_elements) {
                    runtime_error(vm, thread, "out of memory growing array");
                    break;
                }
                memcpy(new_elements, arr->elements, arr->length * sizeof(Value));
                arr->elements = new_elements;
                arr->capacity = new_cap;
            }
            arr->elements[arr->length++] = val;
            push(thread, val);
            break;
        }

        case OP_ARRAY_POP: {
            Value arr_val = pop(thread);
            if (arr_val.type != VAL_ARRAY) {
                runtime_error(vm, thread, "pop() requires array");
                break;
            }
            ObjArray* arr = (ObjArray*)((char*)arr_val.as_obj - sizeof(GC_Header));
            if (arr->length == 0) {
                runtime_error(vm, thread, "pop from empty array");
                break;
            }
            Value v = arr->elements[--arr->length];
            push(thread, v);
            break;
        }

        /* ============================================================
         * Exception handling
         * ============================================================ */
        case OP_CATCH: {
            /* Register exception handler.
             * operand = signed offset from this instruction to the catch
             * landing pad (the STORE_GLOBAL after catch_entry).
             * Save current sp, frame_count, and compute handler ip. */
            int32_t offset = instr_jump_offset(operand);
            thread->catch_handler_ip   = thread->ip + offset;
            thread->catch_handler_sp   = thread->sp;
            thread->catch_handler_frames = thread->frame_count;
            thread->has_catch_handler  = true;
            break;
        }

        case OP_THROW: {
            /* Pop error value, unwind to nearest catch handler. */
            Value err = pop(thread);
            if (!thread->has_catch_handler) {
                /* Build error message from the thrown value */
                char err_msg[256];
                if (err.type == VAL_STRING) {
                    ObjString* es = (ObjString*)((char*)err.as_obj - sizeof(GC_Header));
                    snprintf(err_msg, sizeof(err_msg), "uncaught exception: %.*s",
                             (int)es->len, es->data);
                } else {
                    snprintf(err_msg, sizeof(err_msg), "uncaught exception: %s",
                             val_type_name(err.type));
                }
                runtime_error(vm, thread, "%s", err_msg);
                break;
            }
            /* Restore stack and frame state to catch point */
            thread->sp          = thread->catch_handler_sp;
            thread->frame_count = thread->catch_handler_frames;
            if (thread->frame_count > 0) {
                thread->fp = &thread->frames[thread->frame_count - 1];
            } else {
                thread->fp = NULL;
            }
            /* Push error value so catch variable STORE_GLOBAL can consume it */
            push(thread, err);
            /* Jump to handler landing pad */
            thread->ip = thread->catch_handler_ip;
            /* Clear handler (no re-entry for same handler) */
            thread->has_catch_handler = false;
            break;
        }

        /* ============================================================
         * Closures
         * ============================================================ */
        case OP_CLOSURE: {
            /* operand = index into current function's constant pool,
             * which holds a VAL_FUNC pointing to the ObjFunc.
             * Wrap it in an ObjClosure with no upvalues (MVP). */
            if (operand >= func->const_count) {
                runtime_error(vm, thread, "invalid closure constant index");
                break;
            }
            Value fn_val = func->constants[operand];
            if (fn_val.type != VAL_FUNC || !fn_val.as_obj) {
                runtime_error(vm, thread, "closure target is not a function");
                break;
            }
            ObjFunc* target = (ObjFunc*)((char*)fn_val.as_obj - sizeof(GC_Header));

            /* Allocate closure: header + ObjClosure struct + upvalues[] */
            size_t cl_size = sizeof(ObjClosure) + target->upvalue_count * sizeof(ObjUpvalue*);
            ObjClosure* cl = (ObjClosure*)vm_alloc_object(vm, cl_size, TYPE_CLOSURE);
            if (!cl) {
                runtime_error(vm, thread, "out of memory creating closure");
                break;
            }
            cl->func = target;
            cl->upvalue_count = 0; /* MVP: no upvalue capture yet */

            push(thread, val_obj(VAL_FUNC, (char*)cl + sizeof(GC_Header)));
            break;
        }

        case OP_LOAD_UPVALUE: {
            /* Load from current frame's closure upvalues[idx] */
            CallFrame* frame = thread->fp;
            if (!frame || !frame->closure) {
                runtime_error(vm, thread, "upvalue access outside closure");
                break;
            }
            if (operand >= frame->closure->upvalue_count) {
                runtime_error(vm, thread, "invalid upvalue index");
                break;
            }
            ObjUpvalue* uv = frame->closure->upvalues[operand];
            if (uv) {
                push(thread, uv->location ? *uv->location : uv->closed_value);
            } else {
                push(thread, val_nil());
            }
            break;
        }

        case OP_STORE_UPVALUE: {
            CallFrame* frame = thread->fp;
            if (!frame || !frame->closure || operand >= frame->closure->upvalue_count) {
                runtime_error(vm, thread, "invalid upvalue store");
                break;
            }
            ObjUpvalue* uv = frame->closure->upvalues[operand];
            Value val = peek(thread, 0);
            if (uv) {
                if (uv->location) *uv->location = val;
                else uv->closed_value = val;
            }
            break;
        }

        case OP_CLOSE_UPVALUE: {
            /* Close upvalue: copy stack value to heap, redirect location */
            CallFrame* frame = thread->fp;
            if (!frame || !frame->closure || operand >= frame->closure->upvalue_count) {
                runtime_error(vm, thread, "invalid close upvalue");
                break;
            }
            ObjUpvalue* uv = frame->closure->upvalues[operand];
            if (uv && uv->location) {
                uv->closed_value = *uv->location;
                uv->location = &uv->closed_value; /* now closed */
            }
            break;
        }

        /* ============================================================
         * Natives
         * ============================================================ */
        case OP_CALL_NATIVE: {
            if (!call_native(thread, operand, 0)) {
                /* error already reported */
            }
            break;
        }

        case OP_PUSH_NATIVE: {
            /* Push a VAL_NATIVE reference with native index in operand */
            push(thread, val_obj(VAL_NATIVE, (void*)(uintptr_t)operand));
            break;
        }

        /* ============================================================
         * GC
         * ============================================================ */
        case OP_SAFEPOINT: {
            uint32_t req = gc_safepoint_request(gc);
            if (req != 0 && pal_atomic_load(&thread->safepoint_generation) != req) {
                gc_safepoint_enter(gc, &thread->safepoint_generation.value);
            }
            /* Proactive trigger: set OOM flag so the next allocation or
             * periodic check triggers a proper STW via gc_trigger_stw.
             * We cannot call gc_force() here — it would deadlock because
             * gc_trigger_stw waits for all threads (including this one)
             * to reach a safepoint, but we ARE the safepoint. */
            if (gc_should_trigger(gc)) {
                pal_atomic_store(&gc->oom_flagged, 1);
            }
            break;
        }

        /* ============================================================
         * Debug
         * ============================================================ */
        case OP_LINE:
            /* Source line annotation — no-op in release builds */
            break;

        /* ============================================================
         * Halt
         * ============================================================ */
        case OP_HALT:
            gc_thread_unregister(gc);
            return 0;

        default:
            runtime_error(vm, thread, "unknown opcode 0x%02X", op);
            gc_thread_unregister(gc);
            return 1;
        }

        /* Update stats */
        vm->stats.instructions_executed++;
    }
}

/* ================================================================
 * VM_Thread lifecycle
 * ================================================================ */

VM_Thread* vm_thread_create(VM_Instance* vm, uint32_t id) {
    phmas_t* heap = (phmas_t*)vm->allocator.ctx;

    /* VM_Thread is ~12 KB (dominated by CallFrame frames[256]).
     * Allocating it through phmas_mmap keeps it outside the slab /
     * medium-chunk pool, which avoids a PHMAS overlap bug where a
     * medium free + small alloc + medium realloc returns colliding
     * regions.  mmap also gives us zeroed memory for free. */
    size_t thread_bytes = sizeof(VM_Thread);
    thread_bytes = (thread_bytes + 4095) & ~4095; /* page-round */
    VM_Thread* thread = (VM_Thread*)phmas_mmap(heap, NULL, thread_bytes,
                                                PHMAS_PROT_RW, 0, 0, 0);
    if (!thread) return NULL;
    /* mmap returns zeroed pages — no memset needed */

    thread->id = id;
    thread->vm = vm;
    thread->safepoint_generation.value = 0;
    thread->state = THREAD_RUNNING;

    /* Allocate operand stack via phmas_mmap (page-aligned, zero metadata!) */
    size_t stack_bytes = vm->config.thread_stack_size;
    void* stack_mem = phmas_mmap(heap, NULL, stack_bytes, PHMAS_PROT_RW, 0, 0, 0);
    if (!stack_mem) {
        phmas_munmap(heap, thread, thread_bytes);
        return NULL;
    }
    thread->stack = (Value*)stack_mem;
    thread->stack_size = (uint32_t)(stack_bytes / sizeof(Value));
    thread->sp = thread->stack;

    return thread;
}

void vm_thread_destroy(VM_Thread* thread) {
    if (!thread) return;
    phmas_t* heap = (phmas_t*)thread->vm->allocator.ctx;

    /* Free operand stack (mmap'd) */
    size_t stack_bytes = thread->stack_size * sizeof(Value);
    stack_bytes = (stack_bytes + 4095) & ~4095;
    phmas_munmap(heap, thread->stack, stack_bytes);

    /* Free thread struct (also mmap'd — see vm_thread_create) */
    size_t thread_bytes = sizeof(VM_Thread);
    thread_bytes = (thread_bytes + 4095) & ~4095;
    phmas_munmap(heap, thread, thread_bytes);
}

void vm_thread_init_stack(VM_Thread* thread, uint32_t stack_size) {
    if (stack_size > 0) {
        phmas_t* heap = (phmas_t*)thread->vm->allocator.ctx;
        thread->stack_size = stack_size;
        /* Free old stack (if any) */
        if (thread->stack) {
            size_t old_bytes = thread->stack_size * sizeof(Value);
            old_bytes = (old_bytes + 4095) & ~4095;
            phmas_munmap(heap, thread->stack, old_bytes);
        }
        thread->stack = (Value*)phmas_mmap(heap, NULL,
            (size_t)stack_size * sizeof(Value), PHMAS_PROT_RW, 0, 0, 0);
        if (thread->stack) memset(thread->stack, 0, stack_size * sizeof(Value));
        thread->sp = thread->stack;
    }
}

/* ================================================================
 * Value helpers (declared in value.h)
 * ================================================================ */

bool val_equals(Value a, Value b) {
    if (a.type != b.type) {
        /*
         * Cross-type numeric equality: INT vs FLOAT.
         * Both are converted to double for comparison so that e.g.
         *   val_int(5) == val_float(5.0)  is true
         *   val_int(3) == val_float(3.14) is false
         * NaNs are never equal (IEEE 754 requires NaN != NaN, and
         * C double == double respects that).
         */
        if ((a.type == VAL_INT || a.type == VAL_FLOAT) &&
            (b.type == VAL_INT || b.type == VAL_FLOAT)) {
            double da, db;
            val_to_double(a, &da);
            val_to_double(b, &db);
            return da == db;
        }
        /* Different non-numeric types */
        return false;
    }

    switch (a.type) {
        case VAL_NIL:    return true;
        case VAL_BOOL:   return a.as_bool == b.as_bool;
        case VAL_INT:    return a.as_int == b.as_int;
        case VAL_FLOAT:  return a.as_float == b.as_float;
        case VAL_STRING:
        case VAL_ARRAY:
        case VAL_MAP:
        case VAL_FUNC:
        case VAL_MUTEX:
        case VAL_THREAD:
        case VAL_UPVALUE:
        case VAL_WEAKREF:
            return a.as_obj == b.as_obj; /* reference equality */
        case VAL_NATIVE:
            return a.as_obj == b.as_obj;
        default:
            return false;
    }
}

bool val_truthy(Value v) {
    switch (v.type) {
        case VAL_NIL:    return false;
        case VAL_BOOL:   return v.as_bool;
        case VAL_INT:    return v.as_int != 0;
        case VAL_FLOAT:  return v.as_float != 0.0;
        default:         return true; /* all objects are truthy */
    }
}

/* ================================================================
 * Opcode metadata
 * ================================================================ */

int opcode_arity(OpCode op) {
    switch (op) {
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD: case OP_POW:
        case OP_BIT_AND: case OP_BIT_OR: case OP_BIT_XOR:
        case OP_SHL: case OP_SHR: case OP_USHR:
        case OP_EQ: case OP_NEQ: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
        case OP_INDEX_SET:
            return 2;
        case OP_NEG: case OP_BIT_NOT: case OP_NOT:
        case OP_POP: case OP_RET: case OP_ARRAY_POP:
        case OP_THROW:
            return 1;
        case OP_INDEX_GET: case OP_ARRAY_PUSH:
            return 2;
        case OP_CALL: case OP_CALL_NATIVE: case OP_PUSH_NATIVE:
            return 1; /* callee / native index */
        default:
            return 0;
    }
}

int opcode_result_count(OpCode op) {
    switch (op) {
        case OP_POP: case OP_STORE_LOCAL: case OP_STORE_GLOBAL:
        case OP_INDEX_SET: case OP_JMP: case OP_JMP_IF_FALSE:
        case OP_JMP_IF_TRUE: case OP_LOOP: case OP_SAFEPOINT:
        case OP_LINE: case OP_HALT: case OP_RET_NIL:
        case OP_THROW: case OP_CATCH:
            return 0;
        case OP_RET:
            return 0; /* result consumed by caller frame */
        default:
            return 1;
    }
}

const char* opcode_name(OpCode op) {
    switch (op) {
        case OP_PUSH_CONST:    return "PUSH_CONST";
        case OP_PUSH_NIL:      return "PUSH_NIL";
        case OP_PUSH_TRUE:     return "PUSH_TRUE";
        case OP_PUSH_FALSE:    return "PUSH_FALSE";
        case OP_PUSH_INT:      return "PUSH_INT";
        case OP_PUSH_INT64:    return "PUSH_INT64";
        case OP_POP:           return "POP";
        case OP_POPN:          return "POPN";
        case OP_DUP:           return "DUP";
        case OP_SWAP:          return "SWAP";
        case OP_LOAD_LOCAL:    return "LOAD_LOCAL";
        case OP_STORE_LOCAL:   return "STORE_LOCAL";
        case OP_LOAD_GLOBAL:   return "LOAD_GLOBAL";
        case OP_STORE_GLOBAL:  return "STORE_GLOBAL";
        case OP_DEF_GLOBAL:    return "DEF_GLOBAL";
        case OP_ADD:           return "ADD";
        case OP_SUB:           return "SUB";
        case OP_MUL:           return "MUL";
        case OP_DIV:           return "DIV";
        case OP_MOD:           return "MOD";
        case OP_POW:           return "POW";
        case OP_NEG:           return "NEG";
        case OP_BIT_AND:       return "BIT_AND";
        case OP_BIT_OR:        return "BIT_OR";
        case OP_BIT_XOR:       return "BIT_XOR";
        case OP_BIT_NOT:       return "BIT_NOT";
        case OP_SHL:           return "SHL";
        case OP_SHR:           return "SHR";
        case OP_USHR:          return "USHR";
        case OP_EQ:            return "EQ";
        case OP_NEQ:           return "NEQ";
        case OP_LT:            return "LT";
        case OP_LE:            return "LE";
        case OP_GT:            return "GT";
        case OP_GE:            return "GE";
        case OP_NOT:           return "NOT";
        case OP_JMP:           return "JMP";
        case OP_JMP_IF_FALSE:  return "JMP_IF_FALSE";
        case OP_JMP_IF_TRUE:   return "JMP_IF_TRUE";
        case OP_LOOP:          return "LOOP";
        case OP_CALL:          return "CALL";
        case OP_RET:           return "RET";
        case OP_RET_NIL:       return "RET_NIL";
        case OP_NEW_ARRAY:     return "NEW_ARRAY";
        case OP_NEW_MAP:       return "NEW_MAP";
        case OP_INDEX_GET:     return "INDEX_GET";
        case OP_INDEX_SET:     return "INDEX_SET";
        case OP_ARRAY_PUSH:    return "ARRAY_PUSH";
        case OP_ARRAY_POP:     return "ARRAY_POP";
        case OP_CLOSURE:       return "CLOSURE";
        case OP_LOAD_UPVALUE:  return "LOAD_UPVALUE";
        case OP_STORE_UPVALUE: return "STORE_UPVALUE";
        case OP_CLOSE_UPVALUE: return "CLOSE_UPVALUE";
        case OP_CATCH:         return "CATCH";
        case OP_THROW:         return "THROW";
        case OP_CALL_NATIVE:   return "CALL_NATIVE";
        case OP_PUSH_NATIVE:   return "PUSH_NATIVE";
        case OP_SAFEPOINT:     return "SAFEPOINT";
        case OP_LINE:          return "LINE";
        case OP_HALT:          return "HALT";
        default:               return "UNKNOWN";
    }
}

bool opcode_has_operand(OpCode op) {
    switch (op) {
        case OP_PUSH_NIL: case OP_PUSH_TRUE: case OP_PUSH_FALSE:
        case OP_POP: case OP_DUP: case OP_SWAP:
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_MOD: case OP_POW: case OP_NEG:
        case OP_BIT_AND: case OP_BIT_OR: case OP_BIT_XOR: case OP_BIT_NOT:
        case OP_SHL: case OP_SHR: case OP_USHR:
        case OP_EQ: case OP_NEQ: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
        case OP_NOT:
        case OP_RET: case OP_RET_NIL:
        case OP_INDEX_GET: case OP_INDEX_SET:
        case OP_ARRAY_PUSH: case OP_ARRAY_POP:
        case OP_THROW:
        case OP_SAFEPOINT: case OP_HALT:
            return false;
        default:
            return true;
    }
}

bool opcode_is_jump(OpCode op) {
    return op == OP_JMP || op == OP_JMP_IF_FALSE ||
           op == OP_JMP_IF_TRUE || op == OP_LOOP ||
           op == OP_THROW;
}

/* ================================================================
 * Object allocation stubs (defer to objects.c for real implementations)
 * ================================================================ */

/* These are thin wrappers around vm_alloc_object that match what objects.c provides.
 * For the MVP, we allocate directly here. */

static ObjString* objstring_alloc_impl(VM_Instance* vm, const char* chars, uint32_t len) {
    /* Type ID = TYPE_STRING */
    size_t obj_size = sizeof(ObjString) + len + 1;
    ObjString* s = (ObjString*)vm_alloc_object(vm, obj_size, TYPE_STRING);
    if (!s) return NULL;
    s->len = len;
    memcpy(s->data, chars, len);
    s->data[len] = '\0';

    /* FNV-1a hash */
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < len; i++) {
        hash ^= (uint8_t)chars[i];
        hash *= 16777619u;
    }
    s->hash = hash;
    return s;
}

static ObjArray* objarray_alloc_impl(VM_Instance* vm, uint32_t init_cap) {
    if (init_cap < 8) init_cap = 8;
    ObjArray* a = (ObjArray*)vm_alloc_object(vm, sizeof(ObjArray), TYPE_ARRAY);
    if (!a) return NULL;

    size_t buf_size = init_cap * sizeof(Value);
    a->elements = (Value*)vm_alloc_object(vm, buf_size, TYPE_ARRAY);
    if (!a->elements) return NULL;

    a->length = 0;
    a->capacity = init_cap;
    return a;
}

static ObjMap* objmap_alloc_impl(VM_Instance* vm, uint32_t init_cap) {
    if (init_cap < 8) init_cap = 8;
    /* Round to power of 2 */
    uint32_t cap = 1;
    while (cap < init_cap) cap <<= 1;

    size_t entry_bytes = cap * 2 * sizeof(Value);
    ObjMap* m = (ObjMap*)vm_alloc_object(vm, sizeof(ObjMap) + entry_bytes, TYPE_MAP);
    if (!m) return NULL;

    m->count = 0;
    m->capacity = cap;
    m->tombstones = 0;
    for (uint32_t i = 0; i < cap * 2; i++) {
        m->entries[i] = val_nil();
    }
    return m;
}

/* Public symbols expected by objects.c */
ObjString* objstring_alloc_vm(VM_Instance* vm, const char* chars, uint32_t len) {
    return objstring_alloc_impl(vm, chars, len);
}

ObjArray* objarray_alloc_vm(VM_Instance* vm, uint32_t init_cap) {
    return objarray_alloc_impl(vm, init_cap);
}

ObjMap* objmap_alloc_vm(VM_Instance* vm, uint32_t init_cap) {
    return objmap_alloc_impl(vm, init_cap);
}
