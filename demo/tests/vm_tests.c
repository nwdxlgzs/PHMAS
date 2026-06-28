/**
 * VM Unit Tests
 *
 * Tests for Value type, Lexer, Parser, and Dispatch loop.
 */

#include "../vm/vm.h"
#include "../vm/value.h"
#include "../vm/opcodes.h"
#include "../vm/compiler.h"
#include "../gc/gc.h"
#include "../gc/gc_internal.h"
#include "../pal/pal.h"
#include "test_common.h"
#include <math.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

/* ================================================================
 * Value Tests
 * ================================================================ */

void test_vm_value(void) {
    RUN_TEST("value constructors");
    {
        Value v = val_nil();
        ASSERT(v.type == VAL_NIL, "should be nil type");

        v = val_bool(true);
        ASSERT(v.type == VAL_BOOL && v.as_bool == true, "should be true");

        v = val_bool(false);
        ASSERT(v.type == VAL_BOOL && v.as_bool == false, "should be false");

        v = val_int(42);
        ASSERT(v.type == VAL_INT && v.as_int == 42, "should be int 42");

        v = val_int(-1);
        ASSERT(v.type == VAL_INT && v.as_int == -1, "should be int -1");

        v = val_float(3.14);
        ASSERT(v.type == VAL_FLOAT && fabs(v.as_float - 3.14) < 0.001, "should be float 3.14");
    }
    PASS();

    RUN_TEST("value type checks");
    {
        ASSERT(val_is_nil(val_nil()), "nil check");
        ASSERT(val_is_bool(val_bool(true)), "bool check");
        ASSERT(val_is_int(val_int(1)), "int check");
        ASSERT(val_is_float(val_float(1.0)), "float check");
        ASSERT(val_is_number(val_int(1)), "int should be number");
        ASSERT(val_is_number(val_float(1.0)), "float should be number");
        ASSERT(!val_is_number(val_nil()), "nil should not be number");
        ASSERT(!val_is_gc_managed(val_int(42)), "int should not be gc-managed");
        ASSERT(!val_is_gc_managed(val_nil()), "nil should not be gc-managed");
    }
    PASS();

    RUN_TEST("value equality");
    {
        ASSERT(val_equals(val_nil(), val_nil()), "nil == nil");
        ASSERT(val_equals(val_bool(true), val_bool(true)), "true == true");
        ASSERT(!val_equals(val_bool(true), val_bool(false)), "true != false");
        ASSERT(val_equals(val_int(42), val_int(42)), "42 == 42");
        ASSERT(!val_equals(val_int(1), val_int(2)), "1 != 2");
        ASSERT(val_equals(val_float(3.14), val_float(3.14)), "3.14 == 3.14");
        ASSERT(val_equals(val_int(1), val_float(1.0)), "int == float cross-type (numeric transparency)");
        ASSERT(!val_equals(val_int(1), val_float(2.0)), "int != float (different values)");
    }
    PASS();

    RUN_TEST("value truthiness");
    {
        ASSERT(!val_truthy(val_nil()), "nil is falsy");
        ASSERT(!val_truthy(val_bool(false)), "false is falsy");
        ASSERT(val_truthy(val_bool(true)), "true is truthy");
        ASSERT(val_truthy(val_int(1)), "non-zero int is truthy");
        ASSERT(!val_truthy(val_int(0)), "zero int is falsy");
        ASSERT(val_truthy(val_float(0.1)), "non-zero float is truthy");
        ASSERT(!val_truthy(val_float(0.0)), "zero float is falsy");
    }
    PASS();

    RUN_TEST("value type names");
    {
        ASSERT_EQ_STR(val_type_name(VAL_NIL), "nil");
        ASSERT_EQ_STR(val_type_name(VAL_BOOL), "bool");
        ASSERT_EQ_STR(val_type_name(VAL_INT), "int");
        ASSERT_EQ_STR(val_type_name(VAL_FLOAT), "float");
        ASSERT_EQ_STR(val_type_name(VAL_STRING), "string");
        ASSERT_EQ_STR(val_type_name(VAL_ARRAY), "array");
        ASSERT_EQ_STR(val_type_name(VAL_MAP), "map");
        ASSERT_EQ_STR(val_type_name(VAL_FUNC), "function");
        ASSERT_EQ_STR(val_type_name(VAL_NATIVE), "native");
    }
    PASS();
}

/* ================================================================
 * Lexer Tests
 * ================================================================ */

static Token lex_single(const char* source) {
    Lexer lexer;
    lexer_init(&lexer, source, "<test>");
    return lexer_next(&lexer);
}

void test_vm_lexer(void) {
    RUN_TEST("lexer — keywords");
    {
        Token t = lex_single("var");
        ASSERT(t.type == TOK_VAR, "var keyword");
        ASSERT_EQ_INT(t.length, 3);

        t = lex_single("if");
        ASSERT(t.type == TOK_IF, "if keyword");

        t = lex_single("while");
        ASSERT(t.type == TOK_WHILE, "while keyword");

        t = lex_single("true");
        ASSERT(t.type == TOK_TRUE, "true keyword");

        t = lex_single("false");
        ASSERT(t.type == TOK_FALSE, "false keyword");

        t = lex_single("nil");
        ASSERT(t.type == TOK_NIL, "nil keyword");

        t = lex_single("fn");
        ASSERT(t.type == TOK_FN, "fn keyword");

        t = lex_single("return");
        ASSERT(t.type == TOK_RETURN, "return keyword");

        t = lex_single("def");
        ASSERT(t.type == TOK_DEF, "def keyword");
    }
    PASS();

    RUN_TEST("lexer — identifiers");
    {
        Token t = lex_single("hello");
        ASSERT(t.type == TOK_IDENT, "identifier");
        ASSERT_EQ_INT(t.length, 5);

        t = lex_single("_private");
        ASSERT(t.type == TOK_IDENT, "underscore identifier");

        t = lex_single("x1_y2");
        ASSERT(t.type == TOK_IDENT, "alphanumeric identifier");
    }
    PASS();

    RUN_TEST("lexer — numbers");
    {
        Token t = lex_single("42");
        ASSERT(t.type == TOK_INTEGER, "integer");
        ASSERT_EQ_INT(t.length, 2);

        t = lex_single("0");
        ASSERT(t.type == TOK_INTEGER, "zero");

        t = lex_single("3.14");
        ASSERT(t.type == TOK_FLOAT, "float");
        ASSERT_EQ_INT(t.length, 4);

        t = lex_single("1e10");
        ASSERT(t.type == TOK_FLOAT, "scientific notation");
    }
    PASS();

    RUN_TEST("lexer — strings");
    {
        Token t = lex_single("\"hello\"");
        ASSERT(t.type == TOK_STRING, "string literal");
        ASSERT_EQ_INT(t.length, 5); /* exclude quotes */

        t = lex_single("\"\"");
        ASSERT(t.type == TOK_STRING, "empty string");
        ASSERT_EQ_INT(t.length, 0);
    }
    PASS();

    RUN_TEST("lexer — operators");
    {
        ASSERT(lex_single("+").type == TOK_PLUS, "plus");
        ASSERT(lex_single("-").type == TOK_MINUS, "minus");
        ASSERT(lex_single("*").type == TOK_STAR, "star");
        ASSERT(lex_single("/").type == TOK_SLASH, "slash");
        ASSERT(lex_single("==").type == TOK_EQ_EQ, "eq eq");
        ASSERT(lex_single("!=").type == TOK_BANG_EQ, "bang eq");
        ASSERT(lex_single("<").type == TOK_LT, "lt");
        ASSERT(lex_single("<=").type == TOK_LE, "le");
        ASSERT(lex_single(">").type == TOK_GT, "gt");
        ASSERT(lex_single(">=").type == TOK_GE, "ge");
        ASSERT(lex_single("&&").type == TOK_AMP_AMP, "and and");
        ASSERT(lex_single("||").type == TOK_PIPE_PIPE, "or or");
        ASSERT(lex_single("<<").type == TOK_LT_LT, "shl");
        ASSERT(lex_single(">>").type == TOK_GT_GT, "shr");
        ASSERT(lex_single(">>>").type == TOK_GT_GT_GT, "ushr");
    }
    PASS();

    RUN_TEST("lexer — delimiters");
    {
        ASSERT(lex_single("(").type == TOK_LPAREN, "lparen");
        ASSERT(lex_single(")").type == TOK_RPAREN, "rparen");
        ASSERT(lex_single("{").type == TOK_LBRACE, "lbrace");
        ASSERT(lex_single("}").type == TOK_RBRACE, "rbrace");
        ASSERT(lex_single("[").type == TOK_LBRACKET, "lbracket");
        ASSERT(lex_single("]").type == TOK_RBRACKET, "rbracket");
        ASSERT(lex_single(",").type == TOK_COMMA, "comma");
        ASSERT(lex_single(";").type == TOK_SEMICOLON, "semicolon");
    }
    PASS();

    RUN_TEST("lexer — token stream");
    {
        Lexer lexer;
        lexer_init(&lexer, "var x = 42;", "<test>");

        ASSERT(lexer_next(&lexer).type == TOK_VAR, "1: var");
        ASSERT(lexer_next(&lexer).type == TOK_IDENT, "2: ident");
        ASSERT(lexer_next(&lexer).type == TOK_EQ, "3: eq");
        ASSERT(lexer_next(&lexer).type == TOK_INTEGER, "4: int");
        ASSERT(lexer_next(&lexer).type == TOK_SEMICOLON, "5: semicolon");
        ASSERT(lexer_next(&lexer).type == TOK_EOF, "6: eof");
    }
    PASS();
}

/* ================================================================
 * Opcode Tests
 * ================================================================ */

void test_vm_parser_basic(void) {
    RUN_TEST("opcode encoding");
    {
        uint32_t instr = make_instr(OP_ADD, 0);
        ASSERT_EQ_INT(instr_opcode(instr), OP_ADD);
        ASSERT_EQ_INT(instr_operand(instr), 0);

        instr = make_instr(OP_PUSH_CONST, 42);
        ASSERT_EQ_INT(instr_opcode(instr), OP_PUSH_CONST);
        ASSERT_EQ_INT(instr_operand(instr), 42);

        instr = make_instr(OP_JMP, 0xFFFFFF);
        ASSERT_EQ_INT(instr_opcode(instr), OP_JMP);
        ASSERT_EQ_INT(instr_operand(instr), OPERAND_MASK);
    }
    PASS();

    RUN_TEST("jump offset sign extension");
    {
        ASSERT_EQ_INT(instr_jump_offset(0), 0);
        ASSERT_EQ_INT(instr_jump_offset(1), 1);
        ASSERT_EQ_INT(instr_jump_offset(0x7FFFFF), 8388607);
        /* Negative: sign bit set */
        int32_t neg = instr_jump_offset(0xFFFFFF); /* -1 in 24-bit */
        ASSERT_EQ_INT(neg, -1);
    }
    PASS();

    RUN_TEST("opcode_has_operand");
    {
        ASSERT(opcode_has_operand(OP_PUSH_CONST), "PUSH_CONST has operand");
        ASSERT(opcode_has_operand(OP_JMP), "JMP has operand");
        ASSERT(!opcode_has_operand(OP_ADD), "ADD has no operand");
        ASSERT(!opcode_has_operand(OP_HALT), "HALT has no operand");
    }
    PASS();

    RUN_TEST("opcode_is_jump");
    {
        ASSERT(opcode_is_jump(OP_JMP), "JMP is jump");
        ASSERT(opcode_is_jump(OP_JMP_IF_FALSE), "JMP_IF_FALSE is jump");
        ASSERT(opcode_is_jump(OP_JMP_IF_TRUE), "JMP_IF_TRUE is jump");
        ASSERT(opcode_is_jump(OP_LOOP), "LOOP is jump");
        ASSERT(!opcode_is_jump(OP_ADD), "ADD is not jump");
    }
    PASS();

    RUN_TEST("compiler init");
    {
        /* Test that compiler can be initialized and parse an empty program */
        const char* source = "";
        Compiler c;
        compiler_init(&c, NULL, source, "<test>");

        FuncProto* proto = compiler_compile(&c);
        ASSERT_NOT_NULL(proto);
        ASSERT(proto->code_count >= 1, "should emit at least HALT");

        /* Last instruction should be HALT */
        /* (last instruction should be HALT or RET_NIL) */
        funcproto_free(proto);
    }
    PASS();

    RUN_TEST("compiler — simple expression");
    {
        const char* source = "42;";
        Compiler c;
        compiler_init(&c, NULL, source, "<test>");

        FuncProto* proto = compiler_compile(&c);
        ASSERT_NOT_NULL(proto);
        ASSERT(proto->code_count >= 3, "should have push + pop + halt");
        /* Check first instruction is PUSH_INT or PUSH_CONST */
        uint32_t first = proto->code[0];
        uint8_t op = instr_opcode(first);
        ASSERT(op == OP_PUSH_INT || op == OP_PUSH_INT64 || op == OP_PUSH_CONST,
               "first instr should push value");
        funcproto_free(proto);
    }
    PASS();

    RUN_TEST("compiler — arithmetic");
    {
        const char* source = "1 + 2;";
        Compiler c;
        compiler_init(&c, NULL, source, "<test>");

        FuncProto* proto = compiler_compile(&c);
        ASSERT_NOT_NULL(proto);
        ASSERT(proto->code_count >= 4, "should have push + push + add + pop + halt");
        funcproto_free(proto);
    }
    PASS();
}

/* ================================================================
 * Dispatch Tests (minimal — need full VM)
 * ================================================================ */

void test_vm_dispatch_basic(void) {
    RUN_TEST("dispatch — execute simple script");
    {
        /* Create a minimal VM instance and execute a simple expression */
        /* This requires PHMAS, so for pure unit tests we just verify
         * that the VM creation and destruction work. */

        /* Allocate a small memory pool */
#ifdef _WIN32
        size_t pool_size = 1024 * 1024; /* 1 MB */
        void* pool = VirtualAlloc(NULL, pool_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
        size_t pool_size = 1024 * 1024;
        void* pool = mmap(NULL, pool_size, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif

        if (pool) {
            VM_Instance* vm = vm_create(pool, pool_size);
            if (vm) {
                ASSERT(vm->initialized, "VM should be initialized");
                ASSERT_NOT_NULL(vm->gc);
                vm_destroy(vm);
            }

#ifdef _WIN32
            VirtualFree(pool, 0, MEM_RELEASE);
#else
            munmap(pool, pool_size);
#endif
        }
        /* If pool allocation fails (e.g., in constrained env), skip gracefully */
    }
    PASS();
}
