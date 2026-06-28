/**
 * VM Bytecode Serialization
 *
 * Dumps compiled FuncProto to binary .pdc (PHMAS Demo Code) files
 * and loads them back for execution.
 *
 * File format (little-endian):
 *   Magic:   uint32_t 0x444D4850 ("PHMD")
 *   Version: uint32_t 2
 *   Name:    uint32_t len + char name[len]
 *   Arity:   uint32_t
 *   Upvalues: uint32_t count
 *   Code:    uint32_t count + uint32_t code[count]
 *   Consts:  uint32_t count + Value consts[count]
 *            Each Value: uint8_t type + payload
 *              INT:    int64_t
 *              FLOAT:  double
 *              STRING: uint32_t len + char data[len]
 *              BOOL:   uint8_t (0/1)
 *              NIL:    (no payload)
 *   Globals: uint32_t count + for each: uint32_t name_len + char name[name_len]
 */

#include "vm.h"
#include "opcodes.h"
#include "compiler.h"
#include "../gc/gc_internal.h"
#include "../../include/phmas/phmas.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PDC_MAGIC   0x444D4850  /* "PHMD" little-endian */
#define PDC_VERSION 2

/* Forward declaration for string allocation (defined in dispatch.c) */
typedef struct ObjString {
    GC_Header _gc_type_tag;
    uint32_t  len;
    uint32_t  hash;
    char      data[];
} ObjString;
extern ObjString* objstring_alloc_vm(VM_Instance* vm, const char* chars, uint32_t len);

/* ================================================================
 * Helpers
 * ================================================================ */

static inline uint32_t read_u32(FILE* f) {
    uint32_t v = 0; fread(&v, 1, 4, f); return v;
}
static inline void write_u32(FILE* f, uint32_t v) {
    fwrite(&v, 1, 4, f);
}
static inline int64_t read_i64(FILE* f) {
    int64_t v = 0; fread(&v, 1, 8, f); return v;
}
static inline void write_i64(FILE* f, int64_t v) {
    fwrite(&v, 1, 8, f);
}
static inline double read_f64(FILE* f) {
    double v = 0; fread(&v, 1, 8, f); return v;
}
static inline void write_f64(FILE* f, double v) {
    fwrite(&v, 1, 8, f);
}

/* ================================================================
 * Dump bytecode to file
 * ================================================================ */

int vm_dump_bytecode(VM_Instance* vm, FuncProto* proto, const char* path) {
    if (!proto || !path) return -1;

    FILE* f = fopen(path, "wb");
    if (!f) return -1;

    /* Magic + Version */
    write_u32(f, PDC_MAGIC);
    write_u32(f, PDC_VERSION);

    /* Name */
    const char* name = proto->name ? proto->name : "<script>";
    uint32_t name_len = (uint32_t)strlen(name);
    write_u32(f, name_len);
    fwrite(name, 1, name_len, f);

    /* Metadata */
    write_u32(f, proto->arity);
    write_u32(f, proto->upvalue_count);

    /* Code */
    write_u32(f, proto->code_count);
    fwrite(proto->code, sizeof(uint32_t), proto->code_count, f);

    /* Constants */
    write_u32(f, proto->const_count);
    for (uint32_t i = 0; i < proto->const_count; i++) {
        Value* v = &proto->constants[i];
        uint8_t type = (uint8_t)v->type;
        fwrite(&type, 1, 1, f);
        switch (v->type) {
            case VAL_INT:    write_i64(f, v->as_int); break;
            case VAL_FLOAT:  write_f64(f, v->as_float); break;
            case VAL_BOOL:   { uint8_t b = v->as_bool ? 1 : 0; fwrite(&b, 1, 1, f); } break;
            case VAL_STRING: {
                /* as_obj follows the standard convention:
                 *   as_obj = (char*)real_ObjString + sizeof(GC_Header)
                 * Recover the ObjString* to read len + data. */
                if (v->as_obj) {
                    ObjString* s = (ObjString*)((char*)v->as_obj - sizeof(GC_Header));
                    write_u32(f, s->len);
                    fwrite(s->data, 1, s->len, f);
                } else {
                    uint32_t slen = 0;
                    write_u32(f, slen);
                }
                break;
            }
            case VAL_NIL: break;
            default: break;
        }
    }

    /* Globals — serialize VM global variable names so they can be
     * re-created when the bytecode is loaded.  Without this, slot
     * indices embedded in OP_STORE_GLOBAL / OP_LOAD_GLOBAL point
     * at nothing and the VM panics with "invalid global slot". */
    if (vm) {
        write_u32(f, vm->global_count);
        for (uint32_t i = 0; i < vm->global_count; i++) {
            if (vm->global_names[i]) {
                uint32_t nlen = (uint32_t)strlen(vm->global_names[i]);
                write_u32(f, nlen);
                fwrite(vm->global_names[i], 1, nlen, f);
            } else {
                write_u32(f, 0);
            }
        }
    } else {
        write_u32(f, 0); /* no globals */
    }

    fclose(f);
    return 0;
}

/* ================================================================
 * Load bytecode from file
 * ================================================================ */

FuncProto* vm_load_bytecode(VM_Instance* vm, const char* path) {
    if (!vm || !path) return NULL;

    FILE* f = fopen(path, "rb");
    if (!f) return NULL;

    /* Magic + Version */
    uint32_t magic = read_u32(f);
    if (magic != PDC_MAGIC) { fclose(f); return NULL; }
    uint32_t version = read_u32(f);
    if (version != PDC_VERSION) { fclose(f); return NULL; }

    /* All allocations use PHMAS — the VM owns every byte.
     * vm_execute_proto() converts this proto into a GC-managed ObjFunc,
     * then frees the proto with phmas_free (NOT funcproto_free). */
    phmas_t* heap = (phmas_t*)vm->allocator.ctx;
    FuncProto* proto = (FuncProto*)phmas_malloc(heap, sizeof(FuncProto));
    if (!proto) { fclose(f); return NULL; }
    memset(proto, 0, sizeof(FuncProto));

    /* Name */
    uint32_t name_len = read_u32(f);
    if (name_len > 0 && name_len < 65536) {
        char* name_buf = (char*)phmas_malloc(heap, name_len + 1);
        if (name_buf) { fread(name_buf, 1, name_len, f); name_buf[name_len] = 0; }
        proto->name = name_buf;
    } else {
        proto->name = "<script>";
    }

    /* Metadata */
    proto->arity = read_u32(f);
    proto->upvalue_count = read_u32(f);

    /* Code */
    proto->code_count = read_u32(f);
    proto->code_capacity = proto->code_count > 0 ? proto->code_count : 256;
    proto->code = (uint32_t*)phmas_calloc(heap, proto->code_capacity, sizeof(uint32_t));
    if (!proto->code) { fclose(f); return NULL; }
    fread(proto->code, sizeof(uint32_t), proto->code_count, f);

    /* Constants */
    proto->const_count = read_u32(f);
    proto->const_capacity = proto->const_count > 0 ? proto->const_count : 256;
    proto->constants = (Value*)phmas_calloc(heap, proto->const_capacity, sizeof(Value));
    if (!proto->constants) { fclose(f); return NULL; }

    for (uint32_t i = 0; i < proto->const_count; i++) {
        uint8_t type; fread(&type, 1, 1, f);
        Value* v = &proto->constants[i];
        switch ((ValueType)type) {
            case VAL_INT:    v->type = VAL_INT; v->as_int = read_i64(f); break;
            case VAL_FLOAT:  v->type = VAL_FLOAT; v->as_float = read_f64(f); break;
            case VAL_BOOL:   { uint8_t b; fread(&b, 1, 1, f); v->type = VAL_BOOL; v->as_bool = (b != 0); } break;
            case VAL_STRING: {
                uint32_t slen = read_u32(f);
                if (slen > 0 && slen < 65536) {
                    /* Read string bytes into a temporary PHMAS buffer,
                     * then allocate a proper GC-managed ObjString. */
                    char* buf = (char*)phmas_malloc(heap, slen + 1);
                    if (buf) {
                        fread(buf, 1, slen, f);
                        buf[slen] = '\0';
                        ObjString* s = objstring_alloc_vm(vm, buf, slen);
                        phmas_free(heap, buf);
                        if (s) {
                            v->type = VAL_STRING;
                            v->as_obj = (char*)s + sizeof(GC_Header);
                        } else {
                            v->type = VAL_NIL;
                            v->as_obj = NULL;
                        }
                    } else {
                        fseek(f, slen, SEEK_CUR);
                        v->type = VAL_NIL;
                        v->as_obj = NULL;
                    }
                } else {
                    v->type = VAL_NIL;
                    v->as_obj = NULL;
                }
                break;
            }
            case VAL_NIL:    v->type = VAL_NIL; break;
            default: v->type = VAL_NIL; break;
        }
    }

    /* Globals — re-create global variable slots so that the bytecode's
     * OP_STORE_GLOBAL / OP_LOAD_GLOBAL instructions find valid targets. */
    {
        uint32_t global_count = read_u32(f);
        for (uint32_t i = 0; i < global_count && i < 65536; i++) {
            uint32_t nlen = read_u32(f);
            if (nlen > 0 && nlen < 65536) {
                char* name_buf = (char*)phmas_malloc(heap, nlen + 1);
                if (name_buf) {
                    fread(name_buf, 1, nlen, f);
                    name_buf[nlen] = '\0';
                    /* Create the global slot (or get existing one).
                     * The slot index must match what was compiled into
                     * the bytecode instructions.  Since the VM starts
                     * with zero globals and the dump writes them in
                     * creation order, the re-created slots will have
                     * the same indices. */
                    vm_global_slot_n(vm, name_buf, nlen);
                    phmas_free(heap, name_buf);
                } else {
                    fseek(f, nlen, SEEK_CUR);
                }
            }
        }
    }

    fclose(f);
    return proto;
}
