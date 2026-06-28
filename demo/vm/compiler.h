/**
 * Compiler Internal Structures
 *
 * Single-pass recursive descent compiler that emits bytecode directly.
 * No separate AST — the parser IS the compiler.
 */

#ifndef VM_COMPILER_H
#define VM_COMPILER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "value.h"
#include "opcodes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declarations */
typedef struct VM_Instance VM_Instance;
typedef struct VM_Thread VM_Thread;

/* ================================================================
 * Token Types
 * ================================================================ */

typedef enum {
    /* Single-character tokens */
    TOK_LPAREN, TOK_RPAREN, TOK_LBRACE, TOK_RBRACE,
    TOK_LBRACKET, TOK_RBRACKET,
    TOK_COMMA, TOK_DOT, TOK_SEMICOLON, TOK_COLON,

    /* Operators */
    TOK_PLUS, TOK_MINUS, TOK_STAR, TOK_SLASH, TOK_PERCENT,
    TOK_PLUS_EQ, TOK_MINUS_EQ, TOK_STAR_EQ, TOK_SLASH_EQ,
    TOK_EQ, TOK_EQ_EQ, TOK_BANG, TOK_BANG_EQ,
    TOK_LT, TOK_LE, TOK_GT, TOK_GE,
    TOK_AMP, TOK_AMP_AMP, TOK_PIPE, TOK_PIPE_PIPE,
    TOK_TILDE, TOK_CARET,
    TOK_LT_LT, TOK_GT_GT, TOK_GT_GT_GT,
    TOK_STAR_STAR,

    /* Literals */
    TOK_INTEGER, TOK_FLOAT, TOK_STRING, TOK_IDENT,

    /* Keywords */
    TOK_VAR, TOK_DEF, TOK_IF, TOK_ELSE, TOK_WHILE, TOK_FOR,
    TOK_RETURN, TOK_BREAK, TOK_CONTINUE,
    TOK_TRUE, TOK_FALSE, TOK_NIL,
    TOK_FN, TOK_IMPORT, TOK_TRY, TOK_CATCH, TOK_THROW,
    TOK_IN,

    /* Special */
    TOK_ERROR, TOK_EOF
} TkType;

/* ================================================================
 * Token
 * ================================================================ */

typedef struct {
    TkType type;
    const char* start;
    uint32_t length;
    uint32_t line;
    uint32_t column;
} Token;

/* ================================================================
 * Lexer
 * ================================================================ */

typedef struct {
    const char* source;
    const char* filename;
    const char* current;
    const char* line_start;
    uint32_t line;
    uint32_t column;
    bool had_error;
    char error_msg[256];
} Lexer;

void lexer_init(Lexer* lexer, const char* source, const char* filename);
Token lexer_next(Lexer* lexer);
const char* token_type_name(TkType type);

/* ================================================================
 * Default capacities for containers
 * ================================================================ */

#define ARRAY_INIT_CAP 8
#define MAP_INIT_CAP    8

/* ================================================================
 * Function Prototype (compiled but not yet closed)
 * ================================================================ */

#define MAX_LOCALS   256
#define MAX_UPVALUES 256

typedef struct {
    bool is_captured;  /* captured by an inner closure */
    uint32_t depth;    /* scope depth (0 = global) */
    const char* name;
    uint32_t name_len;
} Local;

typedef struct {
    uint32_t index;    /* local index (if still on stack) */
    bool is_local;
    uint32_t name_len;
} Upvalue;

typedef struct FuncProto {
    /* Bytecode */
    uint32_t* code;
    uint32_t  code_capacity;
    uint32_t  code_count;

    /* Constant pool */
    Value*  constants;
    uint32_t const_capacity;
    uint32_t const_count;

    /* Locals */
    Local   locals[MAX_LOCALS];
    uint32_t local_count;
    uint32_t scope_depth;

    /* Upvalues */
    Upvalue upvalues[MAX_UPVALUES];
    uint32_t upvalue_count;

    /* Metadata */
    const char* name;
    uint32_t    arity;
    uint32_t    line;          /* definition line */

    /* Link to enclosing function (for upvalue resolution) */
    struct FuncProto* enclosing;

    /* Nested function prototypes (for closures / def) */
    struct FuncProto** nested;
    uint32_t            nested_count;
    uint32_t            nested_capacity;
} FuncProto;

/* ================================================================
 * Compiler / Parser
 * ================================================================ */

typedef struct {
    VM_Instance* vm;
    Lexer  lexer;
    Token  current;
    Token  previous;
    bool   had_error;
    bool   panic_mode;
    int    error_count;  /* count of errors emitted (capped at 10 for bailout) */

    /* Current function being compiled */
    FuncProto* func;

    /* Compilation state */
    uint32_t safepoint_counter;  /* instructions since last safepoint */
    int      last_loaded_global; /* slot of last OP_LOAD_GLOBAL (for assignment) */

    /* Loop tracking (for break/continue) */
    int      loop_start;         /* ip of loop condition/body start, -1 if not in loop */
    uint32_t break_list;         /* linked list of break JMP placeholders (operand=next) */
    uint32_t continue_list;      /* linked list of continue JMP placeholders */
} Compiler;

void compiler_init(Compiler* c, VM_Instance* vm, const char* source, const char* filename);
FuncProto* compiler_compile(Compiler* c);
void funcproto_free(FuncProto* fp);

/* ================================================================
 * Parser helpers
 * ================================================================ */

void compiler_advance(Compiler* c);
void compiler_consume(Compiler* c, TkType type, const char* err);
bool compiler_match(Compiler* c, TkType type);
bool compiler_check(Compiler* c, TkType type);
void compiler_error(Compiler* c, const char* format, ...);
void compiler_error_at(Compiler* c, Token* token, const char* format, ...);

/* ================================================================
 * Code emission
 * ================================================================ */

/** Emit a single instruction. Returns its offset in the code array. */
uint32_t compiler_emit(Compiler* c, uint32_t instr);

/** Emit a simple opcode (no operand). */
uint32_t compiler_emit_op(Compiler* c, OpCode op);

/** Emit an opcode with an operand. */
uint32_t compiler_emit_operand(Compiler* c, OpCode op, uint32_t operand);

/** Emit a jump placeholder, returns offset for backpatching. */
uint32_t compiler_emit_jump(Compiler* c, OpCode op);

/** Backpatch a jump to the current position. */
void compiler_patch_jump(Compiler* c, uint32_t offset);

/** Emit a loop jump (backward). */
void compiler_emit_loop(Compiler* c, uint32_t loop_start);

/** Add a constant and return its index. */
uint32_t compiler_add_constant(Compiler* c, Value value);

/** Emit a SAFEPOINT instruction if enough instructions have passed. */
void compiler_emit_safepoint(Compiler* c);

#ifdef __cplusplus
}
#endif

#endif /* VM_COMPILER_H */
