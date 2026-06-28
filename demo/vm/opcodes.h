/**
 * Bytecode Opcode Definitions
 *
 * Stack-based VM, 32-bit instruction encoding:
 *   [ opcode:8 | operand:24 ]  — for instructions with immediates
 *   [ opcode:32 ]              — for zero-operand instructions
 *
 * Operand interpretation depends on opcode:
 *   - Constants, locals, globals: unsigned index
 *   - Jumps: signed 24-bit offset from next instruction
 *   - Calls: unsigned function/native index
 */

#ifndef VM_OPCODES_H
#define VM_OPCODES_H

#include <stdint.h>

/* ================================================================
 * Instruction encoding macros
 * ================================================================ */

#define OPCODE_MASK      0xFF
#define OPERAND_MASK     0xFFFFFF
#define OPERAND_SIGN_BIT 0x800000

/* Pack/unpack an instruction */
static inline uint32_t make_instr(uint8_t op, uint32_t operand) {
    return ((uint32_t)op) | ((operand & OPERAND_MASK) << 8);
}

static inline uint8_t instr_opcode(uint32_t instr) {
    return (uint8_t)(instr & OPCODE_MASK);
}

static inline uint32_t instr_operand(uint32_t instr) {
    return (instr >> 8) & OPERAND_MASK;
}

/* Sign-extend a 24-bit jump offset */
static inline int32_t instr_jump_offset(uint32_t operand24) {
    if (operand24 & OPERAND_SIGN_BIT) {
        return (int32_t)(operand24 | 0xFF000000);
    }
    return (int32_t)operand24;
}

/* ================================================================
 * Opcodes
 * ================================================================ */

typedef enum {
    /* --- Constants (0x00–0x0F) --- */
    OP_PUSH_CONST   = 0x01,  /* operand: const_pool index */
    OP_PUSH_NIL     = 0x02,
    OP_PUSH_TRUE    = 0x03,
    OP_PUSH_FALSE   = 0x04,
    OP_PUSH_INT     = 0x05,  /* operand: small int (signed 24-bit) */
    OP_PUSH_INT64   = 0x06,  /* operand: const_pool index (for 64-bit ints) */

    /* --- Stack operations (0x10–0x1F) --- */
    OP_POP          = 0x10,
    OP_POPN         = 0x11,  /* operand: count */
    OP_DUP          = 0x12,
    OP_SWAP         = 0x13,

    /* --- Local variables (0x20–0x2F) --- */
    OP_LOAD_LOCAL   = 0x20,  /* operand: local index */
    OP_STORE_LOCAL  = 0x21,  /* operand: local index */

    /* --- Global variables (0x22–0x2F) --- */
    OP_LOAD_GLOBAL  = 0x22,  /* operand: global index */
    OP_STORE_GLOBAL = 0x23,  /* operand: global index */
    OP_DEF_GLOBAL   = 0x24,  /* operand: global index (declare without value) */

    /* --- Arithmetic (0x30–0x3F) --- */
    OP_ADD          = 0x30,
    OP_SUB          = 0x31,
    OP_MUL          = 0x32,
    OP_DIV          = 0x33,
    OP_MOD          = 0x34,
    OP_POW          = 0x35,
    OP_NEG          = 0x36,

    /* --- Bitwise (0x40–0x4F) --- */
    OP_BIT_AND      = 0x40,
    OP_BIT_OR       = 0x41,
    OP_BIT_XOR      = 0x42,
    OP_BIT_NOT      = 0x43,
    OP_SHL          = 0x44,
    OP_SHR          = 0x45,  /* arithmetic right shift */
    OP_USHR         = 0x46,  /* logical right shift */

    /* --- Comparison (0x50–0x5F) --- */
    OP_EQ           = 0x50,
    OP_NEQ          = 0x51,
    OP_LT           = 0x52,
    OP_LE           = 0x53,
    OP_GT           = 0x54,
    OP_GE           = 0x55,

    /* --- Logical (0x56–0x5F) --- */
    OP_NOT          = 0x56,

    /* --- Control flow (0x60–0x6F) --- */
    OP_JMP          = 0x60,  /* operand: signed offset */
    OP_JMP_IF_FALSE = 0x61,  /* operand: signed offset, pop condition */
    OP_JMP_IF_TRUE  = 0x62,  /* operand: signed offset, pop condition */
    OP_LOOP         = 0x63,  /* operand: signed offset backward (for break/continue) */

    /* --- Calls (0x70–0x7F) --- */
    OP_CALL         = 0x70,  /* operand: nargs */
    OP_RET          = 0x71,
    OP_RET_NIL      = 0x72,  /* implicit return nil */

    /* --- Objects (0x80–0x8F) --- */
    OP_NEW_ARRAY    = 0x80,  /* operand: initial capacity */
    OP_NEW_MAP      = 0x81,  /* operand: initial capacity */
    OP_INDEX_GET    = 0x82,
    OP_INDEX_SET    = 0x83,
    OP_ARRAY_PUSH   = 0x84,
    OP_ARRAY_POP    = 0x85,

    /* --- Closures (0x90–0x9F) --- */
    OP_CLOSURE      = 0x90,  /* operand: func prototype index */
    OP_LOAD_UPVALUE = 0x91,  /* operand: upvalue index */
    OP_STORE_UPVALUE= 0x92,  /* operand: upvalue index */
    OP_CLOSE_UPVALUE= 0x93,  /* close upvalue (move from stack to heap) */

    /* --- Exception handling (0x94–0x9F) --- */
    OP_CATCH        = 0x94,  /* operand: offset to catch handler landing pad */
    OP_THROW        = 0x95,  /* throw exception (pops error value) */

    /* --- Built-in natives (0xA0–0xAF) --- */
    OP_CALL_NATIVE  = 0xA0,  /* operand: native function index */
    OP_PUSH_NATIVE  = 0xA1,  /* operand: native function index — push VAL_NATIVE */

    /* --- GC (0xF0–0xFF) --- */
    OP_SAFEPOINT    = 0xF0,  /* check GC safepoint */
    OP_LINE         = 0xFE,  /* operand: source line number (debug only) */
    OP_HALT         = 0xFF,
} OpCode;

/* ================================================================
 * Opcode metadata
 * ================================================================ */

/** Number of stack operands consumed (before execution). */
int opcode_arity(OpCode op);

/** Number of stack values produced (after execution). */
int opcode_result_count(OpCode op);

/** Human-readable name for debugging. */
const char* opcode_name(OpCode op);

/** Does this opcode have an operand? */
bool opcode_has_operand(OpCode op);

/** Is this a jump/branch instruction? */
bool opcode_is_jump(OpCode op);

#endif /* VM_OPCODES_H */
