/**
 * Parser / Compiler — Single-pass recursive descent
 *
 * Grammar (EBNF):
 *   program     = { statement }
 *   statement   = expr_stmt | if_stmt | while_stmt | for_stmt
 *               | return_stmt | break_stmt | continue_stmt
 *               | def_stmt | var_stmt | import_stmt | try_stmt | throw_stmt | block
 *   block       = '{' { statement } '}'
 *   expr_stmt   = expr ';'
 *   if_stmt     = 'if' '(' expr ')' statement [ 'else' statement ]
 *   while_stmt  = 'while' '(' expr ')' statement
 *   for_stmt    = 'for' '(' [var_stmt|expr_stmt] expr ';' expr ')' statement
 *   return_stmt = 'return' [expr] ';'
 *   break_stmt  = 'break' ';'
 *   continue_stmt = 'continue' ';'
 *   var_stmt    = 'var' IDENT ['=' expr] ';'
 *   def_stmt    = 'def' IDENT '(' [IDENT {',' IDENT}] ')' block
 *   import_stmt = 'import' STRING ';'
 *   try_stmt    = 'try' block 'catch' '(' IDENT ')' block
 *   throw_stmt  = 'throw' expr ';'
 *   expr        = or_expr ['=' expr]
 *   or_expr     = and_expr {'||' and_expr}
 *   and_expr    = eq_expr {'&&' eq_expr}
 *   eq_expr     = comp_expr {('=='|'!=') comp_expr}
 *   comp_expr   = bitor_expr {('<'|'>'|'<='|'>=') bitor_expr}
 *   bitor_expr  = bitxor_expr {'|' bitxor_expr}
 *   bitxor_expr = bitand_expr {'^' bitand_expr}
 *   bitand_expr = shift_expr {'&' shift_expr}
 *   shift_expr  = add_expr {('<<'|'>>'|'>>>') add_expr}
 *   add_expr    = mul_expr {('+'|'-') mul_expr}
 *   mul_expr    = unary_expr {('*'|'/'|'%') unary_expr}
 *   unary_expr  = ('-'|'!'|'~') unary_expr | pow_expr
 *   pow_expr    = call_expr ['**' unary_expr]    (right-assoc; ** > unary)
 *   call_expr   = primary { '(' [expr {',' expr}] ')' | '[' expr ']' | '.' IDENT }
 *   primary     = INT | FLOAT | STRING | 'true' | 'false' | 'nil'
 *               | IDENT | '(' expr ')'
 *               | '[' [expr {',' expr}] ']'
 *               | '{' [expr ':' expr {',' expr ':' expr}] '}'
 *               | 'fn' '(' [IDENT {',' IDENT}] ')' block
 */

#include "compiler.h"
#include "vm.h"
#include "../../include/phmas/phmas.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* From dispatch.c: GC-managed string allocation */
typedef struct ObjString ObjString;
extern ObjString* objstring_alloc_vm(VM_Instance* vm, const char* chars, uint32_t len);

/* ================================================================
 * Compiler Init
 * ================================================================ */

void compiler_init(Compiler* c, VM_Instance* vm, const char* source, const char* filename) {
    memset(c, 0, sizeof(Compiler));
    c->vm = vm;
    c->loop_start = -1;
    lexer_init(&c->lexer, source, filename);

    /* Set initial token types to EOF to avoid confusion with TOK_LPAREN (enum value 0) */
    c->previous.type = TOK_EOF;
    c->current.type = TOK_EOF;

    /* Allocate function prototype.
     * The compiler's transient data structures (FuncProto, code, constants)
     * use standard calloc/realloc/free — they're freed by funcproto_free()
     * before the PHMAS heap is torn down. */
    c->func = (FuncProto*)calloc(1, sizeof(FuncProto));
    if (!c->func) return;
    c->func->name = filename ? filename : "<script>";
    c->func->code_capacity = 256;
    c->func->code = (uint32_t*)calloc(c->func->code_capacity, sizeof(uint32_t));
    c->func->const_capacity = 256;
    c->func->constants = (Value*)calloc(c->func->const_capacity, sizeof(Value));

    /* Note: compiler_compile will call compiler_advance for the first token */
}

/* ================================================================
 * Token helpers
 * ================================================================ */

void compiler_advance(Compiler* c) {
    c->previous = c->current;
    while (1) {
        c->current = lexer_next(&c->lexer);
        if (c->current.type != TOK_ERROR) break;
        compiler_error_at(c, &c->current, "%s", c->current.start);
    }
}

void compiler_consume(Compiler* c, TkType type, const char* err) {
    if (c->current.type == type) {
        compiler_advance(c);
    } else {
        compiler_error_at(c, &c->current, "%s (got %s)", err, token_type_name(c->current.type));
    }
}

bool compiler_match(Compiler* c, TkType type) {
    if (c->current.type == type) {
        compiler_advance(c);
        return true;
    }
    return false;
}

bool compiler_check(Compiler* c, TkType type) {
    return c->current.type == type;
}

/* ================================================================
 * Error reporting
 * ================================================================ */

void compiler_error(Compiler* c, const char* format, ...) {
    c->error_count++;
    if (c->error_count > 10) {
        /* After the error cap, stop compiling.  Set had_error so
         * compiler_compile returns NULL.  Do NOT set panic_mode —
         * the compile loop will break out on the next iteration. */
        c->had_error = true;
        return;
    }

    char msg[256];
    va_list args;
    va_start(args, format);
    vsnprintf(msg, sizeof(msg), format, args);
    va_end(args);
    fprintf(stderr, "%s:%u:%u: error: %s\n",
            c->lexer.filename, c->previous.line, c->previous.column, msg);
    c->had_error = true;
    c->panic_mode = true;
}

void compiler_error_at(Compiler* c, Token* token, const char* format, ...) {
    if (c->panic_mode) return;
    c->error_count++;
    if (c->error_count > 10) {
        /* After the error cap, stop compiling. */
        c->had_error = true;
        return;
    }

    char msg[256];
    va_list args;
    va_start(args, format);
    vsnprintf(msg, sizeof(msg), format, args);
    va_end(args);
    fprintf(stderr, "%s:%u:%u: error: %s\n",
            c->lexer.filename, token->line, token->column, msg);
    c->had_error = true;
    c->panic_mode = true;
}

/* ================================================================
 * Code emission
 * ================================================================ */

static void funcproto_grow_code(FuncProto* fp) {
    if (fp->code_count >= fp->code_capacity) {
        size_t old_sz = fp->code_capacity * sizeof(uint32_t);
        fp->code_capacity *= 2;
        /* Use realloc if available, fall back to alloc+copy */
        uint32_t* new_code = (uint32_t*)realloc(fp->code, fp->code_capacity * sizeof(uint32_t));
        if (!new_code) {
            new_code = (uint32_t*)calloc(fp->code_capacity, sizeof(uint32_t));
            if (new_code) memcpy(new_code, fp->code, old_sz);
        }
        fp->code = new_code;
    }
}

static void funcproto_grow_constants(FuncProto* fp) {
    if (fp->const_count >= fp->const_capacity) {
        fp->const_capacity *= 2;
        Value* new_c = (Value*)realloc(fp->constants, fp->const_capacity * sizeof(Value));
        if (!new_c) {
            new_c = (Value*)calloc(fp->const_capacity, sizeof(Value));
            if (new_c) memcpy(new_c, fp->constants, fp->const_count * sizeof(Value));
        }
        fp->constants = new_c;
    }
}

uint32_t compiler_emit(Compiler* c, uint32_t instr) {
    FuncProto* fp = c->func;
    funcproto_grow_code(fp);
    uint32_t offset = fp->code_count;
    fp->code[fp->code_count++] = instr;
    c->safepoint_counter++;
    return offset;
}

uint32_t compiler_emit_op(Compiler* c, OpCode op) {
    return compiler_emit(c, make_instr(op, 0));
}

uint32_t compiler_emit_operand(Compiler* c, OpCode op, uint32_t operand) {
    return compiler_emit(c, make_instr(op, operand));
}

uint32_t compiler_emit_jump(Compiler* c, OpCode op) {
    return compiler_emit_operand(c, op, 0xFFFFFF); /* placeholder */
}

void compiler_patch_jump(Compiler* c, uint32_t offset) {
    FuncProto* fp = c->func;
    uint32_t current_ip = fp->code_count;
    int32_t jump_dist = (int32_t)(current_ip - offset - 1);
    uint8_t op = instr_opcode(fp->code[offset]);
    fp->code[offset] = make_instr(op, (uint32_t)(jump_dist & OPERAND_MASK));
}

void compiler_emit_loop(Compiler* c, uint32_t loop_start) {
    int32_t offset = (int32_t)(loop_start - c->func->code_count - 1);
    compiler_emit_operand(c, OP_LOOP, (uint32_t)(offset & OPERAND_MASK));
}

uint32_t compiler_add_constant(Compiler* c, Value value) {
    FuncProto* fp = c->func;
    funcproto_grow_constants(fp);
    uint32_t idx = fp->const_count;
    fp->constants[fp->const_count++] = value;
    return idx;
}

void compiler_emit_safepoint(Compiler* c) {
    uint32_t interval = 200; /* default */
    if (c->vm) interval = c->vm->config.safepoint_interval;
    if (c->safepoint_counter >= interval) {
        compiler_emit_op(c, OP_SAFEPOINT);
        c->safepoint_counter = 0;
    }
}

/* ================================================================
 * Forward declarations for recursive descent
 * ================================================================ */

static void statement(Compiler* c);
static void expression(Compiler* c);
static void block(Compiler* c);
static void unary(Compiler* c);
static void pow_expr(Compiler* c);
static void shift_expr(Compiler* c);
static void bitand_expr(Compiler* c);
static void bitxor_expr(Compiler* c);
static void bitor_expr(Compiler* c);

/* Forward declarations for loop jump patching (break/continue) */
static void patch_breaks(Compiler* c);
static void patch_continues(Compiler* c, uint32_t loop_start);

/* ================================================================
 * Parse helpers
 * ================================================================ */

static bool match_assign_op(Compiler* c) {
    return compiler_match(c, TOK_EQ) ||
           compiler_match(c, TOK_PLUS_EQ) ||
           compiler_match(c, TOK_MINUS_EQ) ||
           compiler_match(c, TOK_STAR_EQ) ||
           compiler_match(c, TOK_SLASH_EQ);
}

/* ================================================================
 * Primary expressions
 * ================================================================ */

static void primary(Compiler* c) {
    switch (c->previous.type) {
        case TOK_NIL:
            compiler_emit_op(c, OP_PUSH_NIL);
            break;
        case TOK_TRUE:
            compiler_emit_op(c, OP_PUSH_TRUE);
            break;
        case TOK_FALSE:
            compiler_emit_op(c, OP_PUSH_FALSE);
            break;
        case TOK_INTEGER: {
            /* Parse integer literal */
            int64_t val = strtoll(c->previous.start, NULL, 0);
            if (val >= -(1LL << 23) && val < (1LL << 23)) {
                compiler_emit_operand(c, OP_PUSH_INT, (uint32_t)(val & OPERAND_MASK));
            } else {
                uint32_t idx = compiler_add_constant(c, val_int(val));
                compiler_emit_operand(c, OP_PUSH_INT64, idx);
            }
            break;
        }
        case TOK_FLOAT: {
            double val = strtod(c->previous.start, NULL);
            uint32_t idx = compiler_add_constant(c, val_float(val));
            compiler_emit_operand(c, OP_PUSH_CONST, idx);
            break;
        }
        case TOK_STRING: {
            /* Create GC-managed string constant.
             * Safe during compilation: GC won't run (no safepoints).
             * The ObjString pointer is stable and will be traced by TYPE_FUNC. */
            if (c->vm) {
                ObjString* s = objstring_alloc_vm(c->vm, c->previous.start, c->previous.length);
                uint32_t idx = compiler_add_constant(c,
                    val_obj(VAL_STRING, s ? (char*)s + sizeof(GC_Header) : NULL));
                compiler_emit_operand(c, OP_PUSH_CONST, idx);
            } else {
                uint32_t idx = compiler_add_constant(c, val_obj(VAL_STRING, NULL));
                compiler_emit_operand(c, OP_PUSH_CONST, idx);
            }
            break;
        }
        case TOK_IDENT: {
            /* Variable / native function load */
            const char* name = c->previous.start;
            uint32_t name_len = c->previous.length;

            /* 1. Check local variables first (parameters and var in fn scope).
             *    Walk in reverse so shadowed outer locals are hidden. */
            {
                bool found_local = false;
                for (int i = (int)c->func->local_count - 1; i >= 0; i--) {
                    if (c->func->locals[i].name_len == name_len &&
                        memcmp(c->func->locals[i].name, name, name_len) == 0) {
                        compiler_emit_operand(c, OP_LOAD_LOCAL, (uint32_t)i);
                        found_local = true;
                        break;
                    }
                }
                if (found_local) break;
            }

            /* 2. Native function or global variable */
            if (c->vm) {
                /* Check if this is a native function first.
                 * Use _n variant because token start is NOT null-terminated. */
                int native_idx = vm_find_native_n(c->vm, name, name_len);
                if (native_idx >= 0) {
                    compiler_emit_operand(c, OP_PUSH_NATIVE, (uint32_t)native_idx);
                } else {
                    /* Try global variable lookup (use _n for non-null-terminated) */
                    int slot = vm_global_slot_n(c->vm, name, name_len);
                    if (slot >= 0) {
                        compiler_emit_operand(c, OP_LOAD_GLOBAL, (uint32_t)slot);
                        c->last_loaded_global = slot; /* for assignment tracking */
                    } else {
                        compiler_error(c, "undefined variable '%.*s'", name_len, name);
                    }
                }
            } else {
                /* No VM context — emit placeholder */
                compiler_emit_operand(c, OP_LOAD_GLOBAL, 0);
            }
            break;
        }
        case TOK_LPAREN: {
            expression(c);
            compiler_consume(c, TOK_RPAREN, "expected ')' after expression");
            break;
        }
        case TOK_LBRACKET: {
            /* Array literal: NEW_ARRAY, then DUP+expr+ARRAY_PUSH+POP per element.
             * ARRAY_PUSH pops both array and value, then pushes value back.
             * DUP keeps the array alive; POP discards the returned value. */
            uint32_t new_array_offset = compiler_emit_operand(c, OP_NEW_ARRAY, 0); /* placeholder */
            uint32_t count = 0;
            if (!compiler_check(c, TOK_RBRACKET)) {
                do {
                    compiler_emit_op(c, OP_DUP);       /* keep array on stack */
                    expression(c);                      /* push element value */
                    compiler_emit_op(c, OP_ARRAY_PUSH); /* pop array-copy+val; push val */
                    compiler_emit_op(c, OP_POP);        /* discard returned val, keep array */
                    count++;
                } while (compiler_match(c, TOK_COMMA));
            }
            compiler_consume(c, TOK_RBRACKET, "expected ']'");
            /* Backpatch the NEW_ARRAY capacity */
            c->func->code[new_array_offset] = make_instr(OP_NEW_ARRAY,
                count > 0 ? count : ARRAY_INIT_CAP);
            break;
        }
        case TOK_LBRACE: {
            /* Map literal: NEW_MAP, then DUP+expr_key+expr_val+INDEX_SET+POP per entry.
             * INDEX_SET pops val, key, and map, then pushes val back.
             * DUP keeps the map alive; POP discards the returned value. */
            uint32_t count = 0;
            uint32_t map_offset = compiler_emit_operand(c, OP_NEW_MAP, 0);
            if (!compiler_check(c, TOK_RBRACE)) {
                do {
                    compiler_emit_op(c, OP_DUP);       /* keep map on stack */
                    expression(c);                      /* push key */
                    compiler_consume(c, TOK_COLON, "expected ':' in map entry");
                    expression(c);                      /* push value */
                    compiler_emit_op(c, OP_INDEX_SET);  /* pop val+key+map-copy; push val */
                    compiler_emit_op(c, OP_POP);        /* discard returned val, keep map */
                    count++;
                } while (compiler_match(c, TOK_COMMA));
            }
            compiler_consume(c, TOK_RBRACE, "expected '}'");
            /* Backpatch the NEW_MAP capacity */
            c->func->code[map_offset] = make_instr(OP_NEW_MAP,
                count > 0 ? count : MAP_INIT_CAP);
            break;
        }
        case TOK_FN: {
            /* Anonymous function: fn(params) { body }
             * Compiles a nested FuncProto and emits OP_CLOSURE.
             * The closure is pushed onto the stack as the expression result.
             * call_expr() can then handle a postfix '(' for immediate invocation. */
            compiler_consume(c, TOK_LPAREN, "expected '(' after 'fn'");

            /* Create child function prototype */
            FuncProto* child = (FuncProto*)calloc(1, sizeof(FuncProto));
            if (!child) {
                compiler_error(c, "out of memory compiling anonymous function");
                /* Skip to end of function body to recover */
                while (!compiler_check(c, TOK_RPAREN) && !compiler_check(c, TOK_EOF))
                    compiler_advance(c);
                compiler_consume(c, TOK_RPAREN, "expected ')' after parameters");
                compiler_emit_op(c, OP_PUSH_NIL); /* placeholder value */
                break;
            }
            child->code_capacity = 128;
            child->code = (uint32_t*)calloc(child->code_capacity, sizeof(uint32_t));
            child->const_capacity = 64;
            child->constants = (Value*)calloc(child->const_capacity, sizeof(Value));
            child->arity = 0;
            child->enclosing = c->func;

            /* Parse parameters into child locals */
            if (!compiler_check(c, TOK_RPAREN)) {
                do {
                    compiler_consume(c, TOK_IDENT, "expected parameter name");
                    if (child->local_count < MAX_LOCALS) {
                        child->locals[child->local_count].name = c->previous.start;
                        child->locals[child->local_count].name_len = c->previous.length;
                        child->locals[child->local_count].depth = 1;
                        child->locals[child->local_count].is_captured = false;
                        child->local_count++;
                        child->arity++;
                    } else {
                        compiler_error(c, "too many parameters in anonymous function");
                    }
                } while (compiler_match(c, TOK_COMMA));
            }
            compiler_consume(c, TOK_RPAREN, "expected ')' after parameters");

            /* Add child to parent's nested list */
            if (c->func->nested_capacity == 0) {
                c->func->nested_capacity = 4;
                c->func->nested = (FuncProto**)calloc(c->func->nested_capacity, sizeof(FuncProto*));
            } else if (c->func->nested_count >= c->func->nested_capacity) {
                c->func->nested_capacity *= 2;
                c->func->nested = (FuncProto**)realloc(c->func->nested,
                    c->func->nested_capacity * sizeof(FuncProto*));
            }
            if (!c->func->nested) {
                compiler_error(c, "out of memory adding nested function");
                funcproto_free(child);
                compiler_emit_op(c, OP_PUSH_NIL);
                break;
            }
            c->func->nested[c->func->nested_count++] = child;
            uint32_t child_nested_idx = c->func->nested_count;

            /* Save parent compilation context (Lexer is NOT saved — it
             * continues from where child parsing leaves off, past '}'). */
            FuncProto* parent_func          = c->func;
            int        saved_loop_start     = c->loop_start;
            uint32_t   saved_break_list     = c->break_list;
            uint32_t   saved_continue_list  = c->continue_list;
            uint32_t   saved_safepoint      = c->safepoint_counter;
            int        saved_last_global    = c->last_loaded_global;

            /* Switch to child function and compile body */
            c->func               = child;
            c->loop_start          = -1;
            c->break_list          = 0;
            c->continue_list       = 0;
            c->safepoint_counter   = 0;
            c->last_loaded_global  = -1;

            compiler_consume(c, TOK_LBRACE, "expected '{' before function body");
            block(c);

            /* Emit implicit return at end of function body */
            if (child->code_count == 0 ||
                instr_opcode(child->code[child->code_count - 1]) != OP_RET) {
                compiler_emit_op(c, OP_RET_NIL);
            }

            /* Restore parent compilation context (lexer NOT restored) */
            c->func               = parent_func;
            c->loop_start          = saved_loop_start;
            c->break_list          = saved_break_list;
            c->continue_list       = saved_continue_list;
            c->safepoint_counter   = saved_safepoint;
            c->last_loaded_global  = saved_last_global;

            /* Add child proto as constant marker and emit OP_CLOSURE.
             * The marker stores the nested index so funcproto_to_objfunc can
             * resolve it to the actual GC-managed ObjFunc pointer later. */
            Value marker = val_obj(VAL_FUNC, (void*)(uintptr_t)(child_nested_idx - 1));
            uint32_t child_idx = compiler_add_constant(c, marker);
            compiler_emit_operand(c, OP_CLOSURE, child_idx);
            break;
        }
        default:
            compiler_error(c, "expected expression, got %s", token_type_name(c->previous.type));
            break;
    }
}

/* ================================================================
 * Call expression (postfix)
 * ================================================================ */

static void call_expr(Compiler* c) {
    primary(c);

    while (1) {
        if (compiler_match(c, TOK_LPAREN)) {
            /* Function call */
            uint32_t nargs = 0;
            if (!compiler_check(c, TOK_RPAREN)) {
                do {
                    expression(c);
                    nargs++;
                } while (compiler_match(c, TOK_COMMA));
            }
            compiler_consume(c, TOK_RPAREN, "expected ')' after arguments");
            compiler_emit_operand(c, OP_CALL, nargs);
        } else if (compiler_match(c, TOK_LBRACKET)) {
            /* Index operation */
            expression(c);
            compiler_emit_op(c, OP_INDEX_GET);
            compiler_consume(c, TOK_RBRACKET, "expected ']'");
        } else if (compiler_match(c, TOK_DOT)) {
            compiler_consume(c, TOK_IDENT, "expected property name after '.'");
            /* TODO: emit property access */
        } else {
            break;
        }
    }
}

/* ================================================================
 * Power expression — right-associative '**' operator
 *
 * Has HIGHER precedence than unary (matching Lua semantics:
 * -2**2 = -(2**2) = -4, not (-2)**2 = 4).
 * ================================================================ */

static void pow_expr(Compiler* c) {
    call_expr(c);
    if (compiler_check(c, TOK_STAR_STAR)) {
        compiler_advance(c);     /* consume '**'; previous=**, current=operand */
        compiler_advance(c);     /* move operand to previous for Pratt chain */
        unary(c);                /* right operand through unary (handles -!~) */
                                 /* unary calls pow_expr → right-associative chaining */
        compiler_emit_op(c, OP_POW);
    }
}

/* ================================================================
 * Unary, multiplicative, additive, ... (Pratt parsing chain)
 * ================================================================ */

static void unary(Compiler* c) {
    TkType op = c->previous.type;
    if (op == TOK_MINUS || op == TOK_BANG || op == TOK_TILDE) {
        compiler_advance(c);
        unary(c);
        switch (op) {
            case TOK_MINUS: compiler_emit_op(c, OP_NEG); break;
            case TOK_BANG:  compiler_emit_op(c, OP_NOT); break;
            case TOK_TILDE: compiler_emit_op(c, OP_BIT_NOT); break;
            default: break;
        }
    } else {
        pow_expr(c);  /* ** has higher precedence than unary */
    }
}

static void mul_expr(Compiler* c) {
    unary(c);
    while (1) {
        OpCode op;
        switch (c->current.type) {
            case TOK_STAR:      op = OP_MUL; break;
            case TOK_SLASH:     op = OP_DIV; break;
            case TOK_PERCENT:   op = OP_MOD; break;
            default: return;
        }
        compiler_advance(c);     /* consume operator; previous=op, current=operand */
        compiler_advance(c);     /* move operand to previous for Pratt chain */
        unary(c);
        compiler_emit_op(c, op);
        compiler_emit_safepoint(c);
    }
}

static void add_expr(Compiler* c) {
    mul_expr(c);
    while (1) {
        OpCode op;
        switch (c->current.type) {
            case TOK_PLUS:  op = OP_ADD; break;
            case TOK_MINUS: op = OP_SUB; break;
            default: return;
        }
        compiler_advance(c);     /* consume op; previous=op, current=operand */
        compiler_advance(c);     /* move operand to previous for Pratt chain */
        mul_expr(c);
        compiler_emit_op(c, op);
    }
}

static void shift_expr(Compiler* c) {
    add_expr(c);
    while (1) {
        OpCode op;
        switch (c->current.type) {
            case TOK_LT_LT:     op = OP_SHL;  break;
            case TOK_GT_GT:     op = OP_SHR;  break;
            case TOK_GT_GT_GT:  op = OP_USHR; break;
            default: return;
        }
        compiler_advance(c);
        compiler_advance(c);
        add_expr(c);
        compiler_emit_op(c, op);
    }
}

static void bitand_expr(Compiler* c) {
    shift_expr(c);
    while (compiler_check(c, TOK_AMP)) {
        compiler_advance(c);
        compiler_advance(c);
        shift_expr(c);
        compiler_emit_op(c, OP_BIT_AND);
    }
}

static void bitxor_expr(Compiler* c) {
    bitand_expr(c);
    while (compiler_check(c, TOK_CARET)) {
        compiler_advance(c);
        compiler_advance(c);
        bitand_expr(c);
        compiler_emit_op(c, OP_BIT_XOR);
    }
}

static void bitor_expr(Compiler* c) {
    bitxor_expr(c);
    while (compiler_check(c, TOK_PIPE)) {
        compiler_advance(c);
        compiler_advance(c);
        bitxor_expr(c);
        compiler_emit_op(c, OP_BIT_OR);
    }
}

static void comp_expr(Compiler* c) {
    bitor_expr(c);
    while (1) {
        OpCode op;
        switch (c->current.type) {
            case TOK_LT:    op = OP_LT; break;
            case TOK_LE:    op = OP_LE; break;
            case TOK_GT:    op = OP_GT; break;
            case TOK_GE:    op = OP_GE; break;
            default: return;
        }
        compiler_advance(c);
        compiler_advance(c);
        bitor_expr(c);
        compiler_emit_op(c, op);
    }
}

static void eq_expr(Compiler* c) {
    comp_expr(c);
    while (1) {
        OpCode op;
        switch (c->current.type) {
            case TOK_EQ_EQ:  op = OP_EQ;  break;
            case TOK_BANG_EQ:op = OP_NEQ; break;
            default: return;
        }
        compiler_advance(c);
        compiler_advance(c);
        comp_expr(c);
        compiler_emit_op(c, op);
    }
}

static void and_expr(Compiler* c) {
    eq_expr(c);
    while (compiler_match(c, TOK_AMP_AMP)) {
        /* compiler_match already advanced; previous=&&, current=right-operand */
        uint32_t end_jump = compiler_emit_jump(c, OP_JMP_IF_FALSE);
        compiler_advance(c);     /* move operand to previous for Pratt chain */
        eq_expr(c);
        compiler_patch_jump(c, end_jump);
    }
}

static void or_expr(Compiler* c) {
    and_expr(c);
    while (compiler_match(c, TOK_PIPE_PIPE)) {
        /* compiler_match already advanced; previous=||, current=right-operand */
        uint32_t end_jump = compiler_emit_jump(c, OP_JMP_IF_TRUE);
        compiler_advance(c);     /* move operand to previous for Pratt chain */
        and_expr(c);
        compiler_patch_jump(c, end_jump);
    }
}

static void expression(Compiler* c) {
    /* Track assignment target: reset before evaluating LHS */
    c->last_loaded_global = -1;

    /* Advance to push the first expression token into c->previous
     * for the Pratt parsing chain (unary/primary use c->previous). */
    compiler_advance(c);

    or_expr(c);
    /* Assignment (right-associative) */
    if (match_assign_op(c)) {
        int target_slot = c->last_loaded_global;
        TkType op_type = c->previous.type; /* = or += etc. */
        expression(c); /* evaluate RHS */

        if (target_slot >= 0 && op_type == TOK_EQ) {
            /* Simple assignment: x = expr */
            compiler_emit_operand(c, OP_STORE_GLOBAL, (uint32_t)target_slot);
        } else if (target_slot >= 0) {
            /* Compound assignment: x += expr → x = x + expr */
            /* Load current value, swap with RHS, apply op, store */
            compiler_emit_operand(c, OP_LOAD_GLOBAL, (uint32_t)target_slot);
            compiler_emit_op(c, OP_SWAP);
            /* Emit the appropriate arithmetic op */
            switch (op_type) {
                case TOK_PLUS_EQ:  compiler_emit_op(c, OP_ADD); break;
                case TOK_MINUS_EQ: compiler_emit_op(c, OP_SUB); break;
                case TOK_STAR_EQ:  compiler_emit_op(c, OP_MUL); break;
                case TOK_SLASH_EQ: compiler_emit_op(c, OP_DIV); break;
                default: break;
            }
            compiler_emit_operand(c, OP_STORE_GLOBAL, (uint32_t)target_slot);
        } else {
            /* Cannot assign to non-variable — discard RHS */
            compiler_emit_op(c, OP_POP);
        }
    }
}

/* ================================================================
 * Statements
 * ================================================================ */

static void block(Compiler* c) {
    while (!compiler_check(c, TOK_RBRACE) && !compiler_check(c, TOK_EOF)) {
        statement(c);
    }
    compiler_consume(c, TOK_RBRACE, "expected '}'");
}

static void expr_stmt(Compiler* c) {
    expression(c);
    compiler_emit_op(c, OP_POP); /* discard result */
    compiler_consume(c, TOK_SEMICOLON, "expected ';' after expression");
}

static void if_stmt(Compiler* c) {
    compiler_consume(c, TOK_LPAREN, "expected '(' after 'if'");
    expression(c);
    compiler_consume(c, TOK_RPAREN, "expected ')' after condition");

    uint32_t else_jump = compiler_emit_jump(c, OP_JMP_IF_FALSE);

    statement(c);

    if (compiler_match(c, TOK_ELSE)) {
        uint32_t end_jump = compiler_emit_jump(c, OP_JMP);
        compiler_patch_jump(c, else_jump);
        statement(c);
        compiler_patch_jump(c, end_jump);
    } else {
        compiler_patch_jump(c, else_jump);
    }
}

static void while_stmt(Compiler* c) {
    uint32_t loop_start = c->func->code_count;

    /* Save outer loop context, push new context */
    int saved_loop_start = c->loop_start;
    uint32_t saved_break_list = c->break_list;
    uint32_t saved_continue_list = c->continue_list;

    c->loop_start = (int)loop_start;
    c->break_list = 0;
    c->continue_list = 0;

    compiler_consume(c, TOK_LPAREN, "expected '(' after 'while'");
    expression(c);
    compiler_consume(c, TOK_RPAREN, "expected ')' after condition");

    uint32_t exit_jump = compiler_emit_jump(c, OP_JMP_IF_FALSE);

    compiler_emit_safepoint(c); /* SafePoint at loop body start */
    statement(c);

    /* Backpatch continue jumps to loop condition */
    patch_continues(c, loop_start);
    compiler_emit_loop(c, loop_start);

    compiler_patch_jump(c, exit_jump);
    /* Backpatch break jumps to loop exit */
    patch_breaks(c);

    /* Restore outer loop context */
    c->loop_start = saved_loop_start;
    c->break_list = saved_break_list;
    c->continue_list = saved_continue_list;
}

static void for_stmt(Compiler* c) {
    /* '(' is already consumed by the dispatch in statement() */
    /* Compile for (init; cond; incr) body ... */

    /* Save outer loop context */
    int saved_loop_start = c->loop_start;
    uint32_t saved_break_list = c->break_list;
    uint32_t saved_continue_list = c->continue_list;

    /* --- 1. Initializer --- */
    if (compiler_match(c, TOK_VAR)) {
        compiler_consume(c, TOK_IDENT, "expected variable name after 'var'");
        /* Create global slot (same as var_stmt) */
        const char* vname = c->previous.start;
        uint32_t vname_len = c->previous.length;
        int slot = -1;
        if (c->vm) {
            slot = vm_global_slot_n(c->vm, vname, vname_len);
        } else {
            slot = (int)((unsigned char)vname[0] % 128);
        }
        if (slot >= 0 && (uint32_t)slot < OPERAND_MASK) {
            if (compiler_match(c, TOK_EQ)) { expression(c); }
            else { compiler_emit_op(c, OP_PUSH_NIL); }
            compiler_emit_operand(c, OP_STORE_GLOBAL, (uint32_t)slot);
        } else { compiler_error(c, "too many global variables"); }
        compiler_consume(c, TOK_SEMICOLON, "expected ';' after for initializer");
    } else if (compiler_match(c, TOK_SEMICOLON)) {
        /* Empty initializer — ';' already consumed by compiler_match */
    } else {
        expression(c);
        compiler_emit_op(c, OP_POP);
        compiler_consume(c, TOK_SEMICOLON, "expected ';' after for initializer");
    }

    /* Emit JMP to condition (backpatched after all code emitted) */
    uint32_t jmp_to_cond = compiler_emit_jump(c, OP_JMP);

    /* Body label */
    uint32_t body_label = c->func->code_count;
    compiler_emit_safepoint(c);

    /* --- 2. Capture condition and increment source ranges ---
     * Use c->current.type for empty-separator detection (matches old
     * behaviour), and raw character scanning for source range capture
     * (avoids triggering lexer errors on unexpected tokens).
     * incr_start is set inside the condition block at the moment the
     * lexer points to the first character of the increment expression,
     * BEFORE any token is consumed from it. */

    /* Helper: advance lexer raw position, updating line/column */
    #define SKIP_CHAR(lex) do { \
        char _ch = *(lex)->current++; \
        if (_ch == '\n') { (lex)->line++; (lex)->column = 1; (lex)->line_start = (lex)->current; } \
        else (lex)->column++; \
    } while(0)

    /* ---- Condition ---- */
    /* c->lexer.current has been advanced past tokens by the init section.
     * Use the ';' token position (c->previous.start) to find the real
     * condition start: it's the character right after the init-terminating ';',
     * skipping any whitespace. */
    const char* cond_start = c->previous.start + 1;
    while (*cond_start == ' ' || *cond_start == '\t' || *cond_start == '\r' || *cond_start == '\n')
        cond_start++;
    const char* cond_end   = cond_start;
    const char* incr_start; /* declared here, assigned in both branches */
    bool has_cond = (c->current.type != TOK_SEMICOLON);

    if (!has_cond) {
        compiler_advance(c);              /* consume the ';' separator */
        incr_start = c->lexer.current;    /* lexer now at start of increment */
    } else {
        /* Scan raw chars for ';' at paren depth 0 */
        int paren_depth = 0;
        const char* p = cond_start;
        while (*p != '\0') {
            if (*p == '(') paren_depth++;
            else if (*p == ')') { paren_depth--; if (paren_depth < 0) break; }
            if (paren_depth == 0 && *p == ';') break;
            p++;
        }
        cond_end = p;
        if (*p != ';') {
            compiler_error(c, "expected ';' after loop condition");
        } else {
            p++; /* skip past ';' for lexer advance */
        }
        /* Advance lexer past all condition chars and the ';' */
        while (c->lexer.current < p) SKIP_CHAR(&c->lexer);
        /* Save increment start BEFORE consuming its first token */
        incr_start = c->lexer.current;
        compiler_advance(c); /* consume first token of increment (or ')') */
    }

    /* ---- Increment ---- */
    const char* incr_end;
    bool has_incr = (c->current.type != TOK_RPAREN);

    if (!has_incr) {
        incr_end = incr_start; /* dummy — no re-lex needed */
        /* c->current is ')', consume it so the body parser sees '{' */
        compiler_advance(c);
    } else {
        /* Scan raw chars for ')' at paren depth 0, starting from the
         * saved increment start position (incr_start). */
        int paren_depth = 0;
        const char* p = incr_start;
        while (*p != '\0') {
            if (*p == '(') paren_depth++;
            else if (*p == ')') {
                if (paren_depth == 0) break;
                paren_depth--;
            }
            p++;
        }
        incr_end = p;
        if (*p != ')') {
            compiler_error(c, "expected ')' after for clauses");
        } else {
            p++; /* skip past ')' for lexer advance */
        }
        /* Advance lexer past all increment chars and the ')' */
        while (c->lexer.current < p) SKIP_CHAR(&c->lexer);
        /* Re-sync token state for the body parser */
        {
            Token tok = lexer_next(&c->lexer);
            while (tok.type == TOK_ERROR) {
                compiler_error_at(c, &tok, "%s", tok.start);
                tok = lexer_next(&c->lexer);
            }
            c->current = tok;
        }
    }

    #undef SKIP_CHAR

    /* --- 3. Set loop context for break/continue --- */
    c->loop_start = (int)body_label;
    c->break_list = 0;
    c->continue_list = 0;

    /* --- 4. Body --- */
    statement(c);

    /* --- 5. Increment (continue target) --- */
    uint32_t incr_label = c->func->code_count;
    patch_continues(c, incr_label);   /* continue jumps here */
    if (has_incr) {
        size_t incr_len = (size_t)(incr_end - incr_start);
        if (incr_len > 0 && incr_len < 4096) {
            char* incr_buf = (char*)calloc(1, incr_len + 1);
            if (incr_buf) {
                memcpy(incr_buf, incr_start, incr_len);
                Lexer saved = c->lexer; bool se = c->had_error;
                Token sp = c->previous, sc = c->current;
                Lexer tmp; lexer_init(&tmp, incr_buf, c->lexer.filename);
                c->lexer = tmp; c->had_error = false; c->panic_mode = false;
                compiler_advance(c); expression(c); compiler_emit_op(c, OP_POP);
                c->lexer = saved; c->had_error = se;
                c->previous = sp; c->current = sc;
                free(incr_buf);
            }
        }
    }

    /* --- 6. Condition (init→cond jump lands here) --- */
    uint32_t cond_label = c->func->code_count;
    if (has_cond) {
        size_t cond_len = (size_t)(cond_end - cond_start);
        if (cond_len > 0 && cond_len < 4096) {
            char* cond_buf = (char*)calloc(1, cond_len + 1);
            if (cond_buf) {
                memcpy(cond_buf, cond_start, cond_len);
                Lexer saved = c->lexer; bool se = c->had_error;
                Token sp = c->previous, sc = c->current;
                Lexer tmp; lexer_init(&tmp, cond_buf, c->lexer.filename);
                c->lexer = tmp; c->had_error = false; c->panic_mode = false;
                compiler_advance(c); expression(c);
                uint32_t ej = compiler_emit_jump(c, OP_JMP_IF_FALSE);
                compiler_emit_loop(c, body_label); compiler_patch_jump(c, ej);
                c->lexer = saved; c->had_error = se;
                c->previous = sp; c->current = sc;
                free(cond_buf);
            }
        }
    } else {
        compiler_emit_loop(c, body_label);
    }

    /* Patch init→cond jump to land at the condition label.
     * Jump distance = cond_label - jmp_to_cond - 1 (instruction units). */
    {
        int32_t dist = (int32_t)(cond_label - jmp_to_cond - 1);
        c->func->code[jmp_to_cond] = make_instr(OP_JMP, (uint32_t)(dist & OPERAND_MASK));
    }

    /* Backpatch break jumps to loop exit (which is the current position) */
    patch_breaks(c);

    /* Restore outer loop context */
    c->loop_start = saved_loop_start;
    c->break_list = saved_break_list;
    c->continue_list = saved_continue_list;
}

/* ================================================================
 * for-in:  for ( [var] ident in expr ) body
 *
 * Desugared to: { var __it=expr; var __i=0;
 *   while(__i<len(__it)) { ident=__it[__i]; body; __i=__i+1; } }
 * Uses temporary global slots at the HIGH end of the range
 * to minimize conflict with user variables.
 * ================================================================ */

/* Compile-time nesting counter for for-in loops.
 * Used to generate unique temp global names (__for_it_N, __for_idx_N)
 * that avoid conflicts with user-declared globals. */
static int for_in_nesting = 0;

static void for_in_stmt(Compiler* c) {
    compiler_match(c, TOK_VAR); /* optional 'var' */
    compiler_consume(c, TOK_IDENT, "expected loop variable name");
    const char* loop_var_name = c->previous.start;
    uint32_t loop_var_name_len = c->previous.length;
    compiler_consume(c, TOK_IN, "expected 'in' after loop variable");

    /* Get or create the loop variable slot */
    int loop_var_slot = -1;
    if (c->vm) loop_var_slot = vm_global_slot_n(c->vm, loop_var_name, loop_var_name_len);

    /* Allocate temp global slots with unique per-nesting names.
     * Uses __for_it_N / __for_idx_N naming (N = nesting depth).
     * This avoids conflicts with user-declared globals and nested for-in loops. */
    for_in_nesting++;
    int it_slot = -1, idx_slot = -1;
    if (c->vm) {
        char it_name[32], idx_name[32];
        snprintf(it_name, sizeof(it_name), "__for_it_%d", for_in_nesting);
        snprintf(idx_name, sizeof(idx_name), "__for_idx_%d", for_in_nesting);
        it_slot = vm_global_slot_n(c->vm, it_name, (uint32_t)strlen(it_name));
        idx_slot = vm_global_slot_n(c->vm, idx_name, (uint32_t)strlen(idx_name));
    }
    if (it_slot < 0) it_slot = 253;
    if (idx_slot < 0) idx_slot = 254;
    if (loop_var_slot < 0) loop_var_slot = (int)((unsigned char)loop_var_name[0] % 200);

    /* Compile iterable, store to iterable temp slot */
    expression(c);
    compiler_consume(c, TOK_RPAREN, "expected ')' after for-in expression");
    compiler_emit_operand(c, OP_STORE_GLOBAL, (uint32_t)it_slot);

    /* idx = 0 */
    compiler_emit_operand(c, OP_PUSH_INT, 0);
    compiler_emit_operand(c, OP_STORE_GLOBAL, (uint32_t)idx_slot);

    /* Save loop context for break/continue */
    int saved_loop_start = c->loop_start;
    uint32_t saved_break_list = c->break_list;
    uint32_t saved_continue_list = c->continue_list;

    /* Layout (incr BEFORE body so incr falls through to body):
     *   init → JMP cond → cond → LOOP incr → incr → body → cond → ...
     */
    uint32_t jmp_cond = compiler_emit_jump(c, OP_JMP);

    /* incr: loop_var = __it[__i]; __i++  (LOOP from cond lands here) */
    uint32_t incr_label = c->func->code_count;
    compiler_emit_operand(c, OP_LOAD_GLOBAL, (uint32_t)it_slot);
    compiler_emit_operand(c, OP_LOAD_GLOBAL, (uint32_t)idx_slot);
    compiler_emit_op(c, OP_INDEX_GET);
    compiler_emit_operand(c, OP_STORE_GLOBAL, (uint32_t)loop_var_slot);
    compiler_emit_operand(c, OP_LOAD_GLOBAL, (uint32_t)idx_slot);
    compiler_emit_operand(c, OP_PUSH_INT, 1);
    compiler_emit_op(c, OP_ADD);
    compiler_emit_operand(c, OP_STORE_GLOBAL, (uint32_t)idx_slot);

    /* Body (SAFEPOINT, then user code).
     * Zero continue_list so only for-in continues are collected. */

    uint32_t body_label = c->func->code_count;
    c->loop_start = (int)body_label;
    c->break_list = 0;
    compiler_emit_safepoint(c);
    statement(c);

    /* Patch for-in continues to incr_label (backward jump, incr is before body) */
    patch_continues(c, incr_label);

    /* Condition: __i < len(__it) ? LOOP incr : exit
     * LT pops b=top then a=below, computes a < b.
     * Push __i (a) first, then len(__it) (b). */
    compiler_patch_jump(c, jmp_cond);   /* init→cond lands here */
    int len_idx = c->vm ? vm_find_native(c->vm, "len") : -1;
    compiler_emit_operand(c, OP_LOAD_GLOBAL, (uint32_t)idx_slot);  /* a = __i */
    if (len_idx >= 0) {
        compiler_emit_operand(c, OP_PUSH_NATIVE, (uint32_t)len_idx);
        compiler_emit_operand(c, OP_LOAD_GLOBAL, (uint32_t)it_slot);
        compiler_emit_operand(c, OP_CALL, 1);                       /* b = len(__it) */
    } else {
        compiler_emit_operand(c, OP_LOAD_GLOBAL, (uint32_t)it_slot);
        compiler_emit_operand(c, OP_CALL_NATIVE, (uint32_t)7);
    }
    compiler_emit_op(c, OP_LT);  /* __i < len(__it) */
    uint32_t exit_jump = compiler_emit_jump(c, OP_JMP_IF_FALSE);
    compiler_emit_loop(c, incr_label);  /* LOOP → incr (incr→body→cond→…) */
    compiler_patch_jump(c, exit_jump);
    patch_breaks(c);

    /* Restore loop context */
    c->loop_start = saved_loop_start;
    c->break_list = saved_break_list;
    c->continue_list = saved_continue_list;
    for_in_nesting--;
}

static void return_stmt(Compiler* c) {
    if (compiler_match(c, TOK_SEMICOLON)) {
        compiler_emit_op(c, OP_RET_NIL);
    } else {
        expression(c);
        compiler_consume(c, TOK_SEMICOLON, "expected ';' after return value");
        compiler_emit_op(c, OP_RET);
    }
}

static void break_stmt(Compiler* c) {
    compiler_consume(c, TOK_SEMICOLON, "expected ';' after 'break'");
    if (c->loop_start < 0) {
        compiler_error(c, "break outside of loop");
        return;
    }
    /* Emit JMP to loop exit; chain into break_list for backpatching */
    uint32_t jmp = compiler_emit_jump(c, OP_JMP);
    /* Link: new JMP's operand stores previous break_list head */
    c->func->code[jmp] = make_instr(OP_JMP, c->break_list);
    c->break_list = jmp;
}

static void continue_stmt(Compiler* c) {
    compiler_consume(c, TOK_SEMICOLON, "expected ';' after 'continue'");
    if (c->loop_start < 0) {
        compiler_error(c, "continue outside of loop");
        return;
    }
    /* Emit LOOP to loop_start; chain into continue_list */
    uint32_t jmp = compiler_emit_jump(c, OP_JMP);
    c->func->code[jmp] = make_instr(OP_JMP, c->continue_list);
    c->continue_list = jmp;
}

/* Backpatch break_list to current position (loop exit) */
static void patch_breaks(Compiler* c) {
    uint32_t current = c->func->code_count;
    uint32_t jmp = c->break_list;
    while (jmp != 0) {
        uint32_t next = instr_operand(c->func->code[jmp]);
        /* Patch jump to point after the loop */
        int32_t offset = (int32_t)(current - jmp - 1);
        c->func->code[jmp] = make_instr(OP_JMP, (uint32_t)(offset & OPERAND_MASK));
        jmp = next;
    }
    c->break_list = 0;
}

/* Backpatch continue_list to loop_start */
static void patch_continues(Compiler* c, uint32_t loop_start) {
    uint32_t jmp = c->continue_list;
    while (jmp != 0) {
        uint32_t next = instr_operand(c->func->code[jmp]);
        int32_t offset = (int32_t)(loop_start - jmp - 1);
        c->func->code[jmp] = make_instr(OP_LOOP, (uint32_t)(offset & OPERAND_MASK));
        jmp = next;
    }
    c->continue_list = 0;
}

static void var_stmt(Compiler* c) {
    compiler_consume(c, TOK_IDENT, "expected variable name");
    const char* name = c->previous.start;
    uint32_t name_len = c->previous.length;

    /* Get or create a global slot */
    int slot = -1;
    if (c->vm) {
        slot = vm_global_slot_n(c->vm, name, name_len);
    } else {
        /* No VM context (unit-test mode): use crude hash as slot */
        slot = (int)((unsigned char)name[0] % 128);
    }
    if (slot < 0 || (uint32_t)slot >= OPERAND_MASK) {
        compiler_error(c, "too many global variables");
        if (compiler_match(c, TOK_EQ)) { while (!compiler_check(c, TOK_SEMICOLON) && !compiler_check(c, TOK_EOF)) compiler_advance(c); }
        compiler_consume(c, TOK_SEMICOLON, "expected ';'");
        return;
    }

    if (compiler_match(c, TOK_EQ)) {
        expression(c);  /* pushes value */
    } else {
        compiler_emit_op(c, OP_PUSH_NIL);
    }
    compiler_emit_operand(c, OP_STORE_GLOBAL, (uint32_t)slot);
    compiler_consume(c, TOK_SEMICOLON, "expected ';' after variable declaration");
}

static void def_stmt(Compiler* c) {
    compiler_consume(c, TOK_IDENT, "expected function name");
    const char* name = c->previous.start;
    uint32_t name_len = c->previous.length;

    /* Get or create global slot for the function name */
    int slot = -1;
    if (c->vm) {
        slot = vm_global_slot_n(c->vm, name, name_len);
    } else {
        /* No VM context (unit-test mode): use crude hash as slot */
        slot = (int)((unsigned char)name[0] % 128);
    }
    if (slot < 0) {
        compiler_error(c, "cannot create global '%.*s'", name_len, name);
        /* Skip body */
        compiler_consume(c, TOK_LPAREN, "expected '(' after function name");
        while (!compiler_check(c, TOK_RPAREN) && !compiler_check(c, TOK_EOF)) compiler_advance(c);
        compiler_consume(c, TOK_RPAREN, "expected ')'");
        compiler_consume(c, TOK_LBRACE, "expected '{' before function body");
        int depth = 1;
        while (depth > 0 && !compiler_check(c, TOK_EOF)) {
            if (compiler_check(c, TOK_LBRACE)) depth++;
            if (compiler_check(c, TOK_RBRACE)) depth--;
            compiler_advance(c);
        }
        return;
    }

    /* Create nested function prototype */
    FuncProto* child = (FuncProto*)calloc(1, sizeof(FuncProto));
    if (!child) {
        compiler_error(c, "out of memory compiling function");
        return;
    }
    /* Copy function name from token buffer */
    {
        char* name_buf = (char*)calloc(1, name_len + 1);
        if (name_buf) { memcpy(name_buf, name, name_len); name_buf[name_len] = '\0'; }
        child->name = name_buf ? name_buf : name;
    }
    child->code_capacity = 128;
    child->code = (uint32_t*)calloc(child->code_capacity, sizeof(uint32_t));
    child->const_capacity = 64;
    child->constants = (Value*)calloc(child->const_capacity, sizeof(Value));
    child->arity = 0;
    child->enclosing = c->func;

    /* Parse parameters into child locals */
    compiler_consume(c, TOK_LPAREN, "expected '(' after function name");
    if (!compiler_check(c, TOK_RPAREN)) {
        do {
            compiler_consume(c, TOK_IDENT, "expected parameter name");
            if (child->local_count < MAX_LOCALS) {
                child->locals[child->local_count].name = c->previous.start;
                child->locals[child->local_count].name_len = c->previous.length;
                child->locals[child->local_count].depth = 1;
                child->locals[child->local_count].is_captured = false;
                child->local_count++;
                child->arity++;
            } else {
                compiler_error(c, "too many parameters");
            }
        } while (compiler_match(c, TOK_COMMA));
    }
    compiler_consume(c, TOK_RPAREN, "expected ')' after parameters");

    /* Add child to parent's nested list */
    if (c->func->nested_capacity == 0) {
        c->func->nested_capacity = 4;
        c->func->nested = (FuncProto**)calloc(c->func->nested_capacity, sizeof(FuncProto*));
    } else if (c->func->nested_count >= c->func->nested_capacity) {
        c->func->nested_capacity *= 2;
        c->func->nested = (FuncProto**)realloc(c->func->nested,
            c->func->nested_capacity * sizeof(FuncProto*));
    }
    c->func->nested[c->func->nested_count++] = child;

    /* Save child index in parent's nested list before switching func */
    uint32_t child_nested_idx = c->func->nested_count;

    /* Save parent compilation context (NOT the whole Compiler — Lexer
     * must continue from where the child left off). */
    FuncProto* parent_func = c->func;
    int        saved_loop_start     = c->loop_start;
    uint32_t   saved_break_list     = c->break_list;
    uint32_t   saved_continue_list  = c->continue_list;
    uint32_t   saved_safepoint      = c->safepoint_counter;
    int        saved_last_global    = c->last_loaded_global;

    /* Switch to child function and compile body */
    c->func               = child;
    c->loop_start          = -1;
    c->break_list          = 0;
    c->continue_list       = 0;
    c->safepoint_counter   = 0;
    c->last_loaded_global  = -1;

    compiler_consume(c, TOK_LBRACE, "expected '{' before function body");
    block(c);

    /* Emit implicit return at end of function body */
    if (child->code_count == 0 ||
        instr_opcode(child->code[child->code_count - 1]) != OP_RET) {
        compiler_emit_op(c, OP_RET_NIL);
    }

    /* Restore parent compilation context.
     * Lexer state is NOT restored — it has already advanced past the
     * function body (consumed by block() above). */
    c->func               = parent_func;
    c->loop_start          = saved_loop_start;
    c->break_list          = saved_break_list;
    c->continue_list       = saved_continue_list;
    c->safepoint_counter   = saved_safepoint;
    c->last_loaded_global  = saved_last_global;

    /* Add child proto as constant and emit OP_CLOSURE + STORE_GLOBAL.
     * The marker stores the nested index so funcproto_to_objfunc can
     * resolve it to the actual GC-managed ObjFunc pointer. */
    Value marker = val_obj(VAL_FUNC, (void*)(uintptr_t)(child_nested_idx - 1));
    uint32_t child_idx = compiler_add_constant(c, marker);
    compiler_emit_operand(c, OP_CLOSURE, child_idx);
    compiler_emit_operand(c, OP_STORE_GLOBAL, (uint32_t)slot);
}

static void import_stmt(Compiler* c) {
    compiler_consume(c, TOK_STRING, "expected string after 'import'");
    compiler_consume(c, TOK_SEMICOLON, "expected ';' after import");
    /* TODO: load and compile the imported file */
}

static void try_stmt(Compiler* c) {
    /* Desugar try { A } catch (e) { B } into:
     *
     *   OP_CATCH catch_offset   ; register handler → catch_entry
     *   JMP try_start           ; skip catch body, enter try
     * try_start:
     *   <try body A>
     *   JMP after_catch         ; success: skip catch
     * catch_entry:              ; landing pad (throw jumps here)
     *   STORE_GLOBAL(err_slot)  ; store thrown value
     *   <catch body B>
     * after_catch:
     *
     * OP_CATCH saves current ip+offset as the handler target and
     * records sp/frame_count.  OP_THROW unwinds to that saved state,
     * pushes the thrown value, and jumps to the landing pad.
     */

    /* Emit OP_CATCH placeholder + JMP to skip catch body */
    uint32_t catch_instr = compiler_emit_jump(c, OP_CATCH);
    uint32_t jmp_to_try = compiler_emit_jump(c, OP_JMP);

    /* Compile try body */
    uint32_t try_start = c->func->code_count;
    compiler_consume(c, TOK_LBRACE, "expected '{' after 'try'");
    block(c);

    /* JMP past catch on normal completion */
    uint32_t jmp_past = compiler_emit_jump(c, OP_JMP);

    /* Catch entry point — backpatch OP_CATCH operand to point here */
    uint32_t catch_entry = c->func->code_count;
    int32_t catch_dist = (int32_t)(catch_entry - catch_instr - 1);
    c->func->code[catch_instr] = make_instr(OP_CATCH, (uint32_t)(catch_dist & OPERAND_MASK));

    /* Backpatch JMP to try_start */
    int32_t try_dist = (int32_t)(try_start - jmp_to_try - 1);
    c->func->code[jmp_to_try] = make_instr(OP_JMP, (uint32_t)(try_dist & OPERAND_MASK));

    compiler_consume(c, TOK_CATCH, "expected 'catch' after try block");
    compiler_consume(c, TOK_LPAREN, "expected '(' after 'catch'");
    compiler_consume(c, TOK_IDENT, "expected error variable name");
    const char* err_name = c->previous.start;
    uint32_t err_name_len = c->previous.length;

    int err_slot = -1;
    if (c->vm) err_slot = vm_global_slot_n(c->vm, err_name, err_name_len);
    if (err_slot < 0) err_slot = 0;

    compiler_consume(c, TOK_RPAREN, "expected ')'");
    compiler_consume(c, TOK_LBRACE, "expected '{' after catch");

    /* Catch handler: store thrown value into error variable, then body */
    compiler_emit_operand(c, OP_STORE_GLOBAL, (uint32_t)err_slot);
    block(c);

    /* Backpatch JMP past catch */
    compiler_patch_jump(c, jmp_past);
}

static void throw_stmt(Compiler* c) {
    expression(c);
    compiler_consume(c, TOK_SEMICOLON, "expected ';' after throw");
    /* Emit OP_THROW: pops the error value from the stack and unwinds
     * to the nearest registered catch handler (set by OP_CATCH).
     * If no handler is registered, the VM will abort with a runtime error. */
    compiler_emit_op(c, OP_THROW);
}

/* ================================================================
 * Statement dispatch
 * ================================================================ */

static void statement(Compiler* c) {
    if (c->error_count >= 10) return; /* bail out on error storm */

    if (c->panic_mode) {
        /* Skip tokens until we find a recovery boundary.
         * Statement-level boundaries:  ;  }  EOF
         * Expression-level boundaries: )  ]  ,  (recover by consuming
         * the closer, then continuing to the next statement boundary). */
        for (;;) {
            if (c->current.type == TOK_SEMICOLON ||
                c->current.type == TOK_RBRACE   ||
                c->current.type == TOK_EOF) {
                break;
            }
            /* Expression-level recovery: hitting a closing paren/bracket
             * means we are inside a malformed expression.  Consume the
             * closer to re-balance, then keep going until a real
             * statement boundary. */
            if (c->current.type == TOK_RPAREN ||
                c->current.type == TOK_RBRACKET) {
                compiler_advance(c);
                continue;
            }
            compiler_advance(c);
        }
        if (c->current.type == TOK_SEMICOLON) compiler_advance(c);
        c->panic_mode = false;
        return;
    }

    compiler_emit_safepoint(c);

    switch (c->current.type) {
        case TOK_LBRACE:
            compiler_advance(c);
            block(c);
            break;
        case TOK_IF:
            compiler_advance(c);
            if_stmt(c);
            break;
        case TOK_WHILE:
            compiler_advance(c);
            while_stmt(c);
            break;
        case TOK_FOR:
            compiler_advance(c); /* past 'for' */
            compiler_consume(c, TOK_LPAREN, "expected '(' after 'for'");
            /* Peek ahead to distinguish for-in from for-c.
             * Save the current token (first after '(') and try parsing as for-in.
             * If 'in' is found, it's for-in. Otherwise, restore and parse for-c. */
            {
                Token saved = c->current;
                const char* saved_pos = c->lexer.current;
                uint32_t saved_line = c->lexer.line;
                bool is_in = false;
                if (compiler_match(c, TOK_VAR)) {
                    if (c->current.type == TOK_IDENT) { compiler_advance(c); is_in = (c->current.type == TOK_IN); }
                } else if (c->current.type == TOK_IDENT) {
                    compiler_advance(c); is_in = (c->current.type == TOK_IN);
                }
                /* Restore lexer to after '(' */
                lexer_init(&c->lexer, saved_pos, c->lexer.filename);
                c->lexer.line = saved_line;
                c->previous = saved; c->previous.type = TOK_LPAREN;
                c->current = saved;
                /* Don't advance — for_stmt/for_in_stmt will handle '(' internally */
                /* But we already consumed '(' via compiler_consume above.
                 * Signal by NOT consuming it in for_stmt/for_in_stmt.
                 * Actually, for_stmt does compiler_consume(LPAREN) at start.
                 * We need to skip that. Let for_stmt and for_in_stmt check
                 * if '(' is already consumed. */
                if (is_in) {
                    for_in_stmt(c);
                } else {
                    for_stmt(c);
                }
            }
            break;
        case TOK_RETURN:
            compiler_advance(c);
            return_stmt(c);
            break;
        case TOK_BREAK:
            compiler_advance(c);
            break_stmt(c);
            break;
        case TOK_CONTINUE:
            compiler_advance(c);
            continue_stmt(c);
            break;
        case TOK_VAR:
            compiler_advance(c);
            var_stmt(c);
            break;
        case TOK_DEF:
            compiler_advance(c);
            def_stmt(c);
            break;
        case TOK_IMPORT:
            compiler_advance(c);
            import_stmt(c);
            break;
        case TOK_TRY:
            compiler_advance(c);
            try_stmt(c);
            break;
        case TOK_THROW:
            compiler_advance(c);
            throw_stmt(c);
            break;
        default:
            expr_stmt(c);
            break;
    }
}

/* ================================================================
 * Top-level compilation
 * ================================================================ */

FuncProto* compiler_compile(Compiler* c) {
    /* Prime: get the first token */
    compiler_advance(c);

    /* Parse statements until EOF or error cap (max 10 errors).
     * When error_count hits 10, the loop exits; had_error will be
     * true and we return NULL to signal compilation failure. */
    while (!compiler_check(c, TOK_EOF) && c->error_count < 10) {
        statement(c);
        /* If error_count just crossed the cap inside statement(),
         * break out immediately — the rest of the input is garbage. */
        if (c->error_count >= 10) break;
    }

    if (c->had_error) return NULL;

    /* Emit final HALT */
    compiler_emit_op(c, OP_HALT);
    compiler_emit_op(c, OP_RET_NIL); /* safety */

    return c->func;
}

void funcproto_free(FuncProto* fp) {
    if (!fp) return;
    /* Free nested prototypes recursively */
    if (fp->nested) {
        for (uint32_t i = 0; i < fp->nested_count; i++) {
            funcproto_free(fp->nested[i]);
        }
        free(fp->nested);
    }
    free(fp->code);
    free(fp->constants);
    /* name may be calloc'd (for def functions) or point to a static string */
    if (fp->name) {
        /* Only free if it's not a static string (heuristic: starts with heap-like pattern) */
        /* For simplicity: free always since static names are filename pointers */
    }
    free(fp);
}
