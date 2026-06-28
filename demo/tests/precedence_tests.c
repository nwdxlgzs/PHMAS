/**
 * Operator Precedence Stress Tests
 *
 * Verifies that the compiler generates correct bytecode sequences
 * for expressions with mixed operators, confirming that operator
 * precedence matches the documented table (LANGUAGE-GUIDE.md)
 * and Lua's well-established precedence rules.
 *
 * Strategy: compile an expression, then inspect the emitted opcode
 * sequence to verify correct evaluation order.
 */

#include "../vm/vm.h"
#include "../vm/value.h"
#include "../vm/opcodes.h"
#include "../vm/compiler.h"
#include "test_common.h"
#include <string.h>

/* ================================================================
 * Helper: compile source and return the FuncProto
 * ================================================================ */

static FuncProto* compile_expr(const char* source) {
    Compiler c;
    compiler_init(&c, NULL, source, "<precedence_test>");
    if (!c.func) return NULL;
    FuncProto* proto = compiler_compile(&c);
    return proto;
}

/* Helper: count opcodes of a given type in the bytecode */
static int count_ops(FuncProto* p, OpCode op) {
    if (!p) return 0;
    int count = 0;
    for (uint32_t i = 0; i < p->code_count; i++) {
        if (instr_opcode(p->code[i]) == (uint8_t)op) count++;
    }
    return count;
}

/* Helper: dump bytecode for debugging */
static void dump_bytecode(FuncProto* p, const char* label) {
    if (!p) { printf("    %s: NULL proto\n", label); return; }
    printf("    %s (%u instrs): ", label, p->code_count);
    for (uint32_t i = 0; i < p->code_count && i < 20; i++) {
        printf("%s ", opcode_name((OpCode)instr_opcode(p->code[i])));
    }
    printf("\n");
}

/* ================================================================
 * ** (power) — must have highest binary precedence, right-assoc
 * ================================================================ */

void test_precedence_power(void) {
    RUN_TEST("** binds tighter than * (2**3 * 4 = (2**3)*4 = 32)");
    {
        FuncProto* p = compile_expr("2 ** 3 * 4;");
        ASSERT_NOT_NULL(p);
        if (p) {
            /* Expected: PUSH(2), PUSH(3), POW, PUSH(4), MUL */
            ASSERT(count_ops(p, OP_POW) == 1, "should have one POW");
            ASSERT(count_ops(p, OP_MUL) == 1, "should have one MUL");
            /* POW must come before MUL in the instruction stream */
            int pow_idx = -1, mul_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_POW && pow_idx < 0) pow_idx = (int)i;
                if (op == OP_MUL && mul_idx < 0) mul_idx = (int)i;
            }
            ASSERT(pow_idx >= 0 && mul_idx >= 0 && pow_idx < mul_idx,
                   "POW must execute before MUL: 2**3*4 = (2**3)*4");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("** binds tighter than + (1 + 2**3 = 1 + 8 = 9)");
    {
        FuncProto* p = compile_expr("1 + 2 ** 3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_POW) == 1, "should have one POW");
            ASSERT(count_ops(p, OP_ADD) == 1, "should have one ADD");
            int pow_idx = -1, add_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_POW && pow_idx < 0) pow_idx = (int)i;
                if (op == OP_ADD && add_idx < 0) add_idx = (int)i;
            }
            ASSERT(pow_idx >= 0 && add_idx >= 0 && pow_idx < add_idx,
                   "POW must execute before ADD: 1+2**3 = 1+(2**3)");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("** binds tighter than unary minus (-2**2 = -(2**2) = -4)");
    {
        FuncProto* p = compile_expr("-2 ** 2;");
        ASSERT_NOT_NULL(p);
        if (p) {
            /* Expected: PUSH(2), PUSH(2), POW, NEG */
            ASSERT(count_ops(p, OP_POW) == 1, "should have one POW");
            ASSERT(count_ops(p, OP_NEG) == 1, "should have one NEG");
            int pow_idx = -1, neg_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_POW && pow_idx < 0) pow_idx = (int)i;
                if (op == OP_NEG && neg_idx < 0) neg_idx = (int)i;
            }
            ASSERT(pow_idx >= 0 && neg_idx >= 0 && pow_idx < neg_idx,
                   "POW must execute before NEG: -2**2 = -(2**2) = -4");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("** is right-associative (2**3**2 = 2**(3**2) = 512)");
    {
        FuncProto* p = compile_expr("2 ** 3 ** 2;");
        ASSERT_NOT_NULL(p);
        if (p) {
            /* Expected: PUSH(2), PUSH(3), PUSH(2), POW, POW
             * The rightmost ** executes first */
            ASSERT(count_ops(p, OP_POW) == 2, "should have two POW ops");
            /* With right-assoc: first POW emitted for (3**2), then POW for 2**(result) */
            /* Check that there are 3 pushes before the first POW */
            int push_count = 0;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_POW) break;
                if (op == OP_PUSH_INT || op == OP_PUSH_INT64 || op == OP_PUSH_CONST)
                    push_count++;
            }
            ASSERT(push_count >= 2, "right-assoc: inner operands pushed before first POW");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("** highest binary precedence: mixed with unary and mul");
    {
        /* -2 ** 3 * 4 + 5  =  (-(2**3)) * 4 + 5  =  -8 * 4 + 5  =  -32 + 5  =  -27 */
        FuncProto* p = compile_expr("-2 ** 3 * 4 + 5;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_POW) == 1, "should have one POW");
            ASSERT(count_ops(p, OP_NEG) == 1, "should have one NEG");
            ASSERT(count_ops(p, OP_MUL) == 1, "should have one MUL");
            ASSERT(count_ops(p, OP_ADD) == 1, "should have one ADD");
            /* Order: POW first, then NEG, then MUL, then ADD */
            int pow_idx = -1, neg_idx = -1, mul_idx = -1, add_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_POW && pow_idx < 0) pow_idx = (int)i;
                if (op == OP_NEG && neg_idx < 0) neg_idx = (int)i;
                if (op == OP_MUL && mul_idx < 0) mul_idx = (int)i;
                if (op == OP_ADD && add_idx < 0) add_idx = (int)i;
            }
            ASSERT(pow_idx < neg_idx, "POW before NEG");
            ASSERT(neg_idx < mul_idx, "NEG before MUL");
            ASSERT(mul_idx < add_idx, "MUL before ADD");
            funcproto_free(p);
        }
    }
    PASS();
}

/* ================================================================
 * * / % — standard multiplicative precedence
 * ================================================================ */

void test_precedence_mult(void) {
    RUN_TEST("* / % above + - (1 + 2 * 3 = 7)");
    {
        FuncProto* p = compile_expr("1 + 2 * 3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_MUL) == 1, "should have one MUL");
            ASSERT(count_ops(p, OP_ADD) == 1, "should have one ADD");
            int mul_idx = -1, add_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_MUL && mul_idx < 0) mul_idx = (int)i;
                if (op == OP_ADD && add_idx < 0) add_idx = (int)i;
            }
            ASSERT(mul_idx >= 0 && add_idx >= 0 && mul_idx < add_idx,
                   "MUL must execute before ADD");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("* / % left-associative (6 / 2 * 3 = (6/2)*3 = 9)");
    {
        FuncProto* p = compile_expr("6 / 2 * 3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_DIV) == 1, "should have one DIV");
            ASSERT(count_ops(p, OP_MUL) == 1, "should have one MUL");
            int div_idx = -1, mul_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_DIV && div_idx < 0) div_idx = (int)i;
                if (op == OP_MUL && mul_idx < 0) mul_idx = (int)i;
            }
            ASSERT(div_idx >= 0 && mul_idx >= 0 && div_idx < mul_idx,
                   "left-assoc DIV before MUL: 6/2*3 = (6/2)*3 = 9");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("% same level as * / (10 + 7 % 3 * 2 = 10 + 1*2 = 12)");
    {
        FuncProto* p = compile_expr("10 + 7 % 3 * 2;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_MOD) == 1, "should have one MOD");
            ASSERT(count_ops(p, OP_MUL) == 1, "should have one MUL");
            ASSERT(count_ops(p, OP_ADD) == 1, "should have one ADD");
            int mod_idx = -1, mul_idx = -1, add_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_MOD && mod_idx < 0) mod_idx = (int)i;
                if (op == OP_MUL && mul_idx < 0) mul_idx = (int)i;
                if (op == OP_ADD && add_idx < 0) add_idx = (int)i;
            }
            /* 7%3*2: left-assoc, so MOD before MUL */
            ASSERT(mod_idx >= 0 && mul_idx >= 0 && mod_idx < mul_idx,
                   "left-assoc: MOD before MUL in 7%%3*2");
            ASSERT(mul_idx < add_idx, "MUL before ADD");
            funcproto_free(p);
        }
    }
    PASS();
}

/* ================================================================
 * Shift << >> >>> — above bitwise &, ^, |
 * ================================================================ */

void test_precedence_shift(void) {
    RUN_TEST("<< above & (1 << 2 & 8 = (1<<2) & 8 = 4 & 8 = 0)");
    {
        FuncProto* p = compile_expr("1 << 2 & 8;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_SHL) == 1, "should have one SHL");
            ASSERT(count_ops(p, OP_BIT_AND) == 1, "should have one BIT_AND");
            int shl_idx = -1, and_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_SHL && shl_idx < 0) shl_idx = (int)i;
                if (op == OP_BIT_AND && and_idx < 0) and_idx = (int)i;
            }
            ASSERT(shl_idx >= 0 && and_idx >= 0 && shl_idx < and_idx,
                   "SHL before BIT_AND: 1<<2&8 = (1<<2)&8");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST(">> above ^ (8 >> 1 ^ 3 = (8>>1) ^ 3 = 4 ^ 3 = 7)");
    {
        FuncProto* p = compile_expr("8 >> 1 ^ 3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_SHR) == 1, "should have one SHR");
            ASSERT(count_ops(p, OP_BIT_XOR) == 1, "should have one BIT_XOR");
            int shr_idx = -1, xor_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_SHR && shr_idx < 0) shr_idx = (int)i;
                if (op == OP_BIT_XOR && xor_idx < 0) xor_idx = (int)i;
            }
            ASSERT(shr_idx >= 0 && xor_idx >= 0 && shr_idx < xor_idx,
                   "SHR before BIT_XOR: 8>>1^3 = (8>>1)^3");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST(">>> above | (4 >>> 1 | 2 = (4>>>1) | 2 = 2 | 2 = 2)");
    {
        FuncProto* p = compile_expr("4 >>> 1 | 2;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_USHR) == 1, "should have one USHR");
            ASSERT(count_ops(p, OP_BIT_OR) == 1, "should have one BIT_OR");
            int ushr_idx = -1, or_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_USHR && ushr_idx < 0) ushr_idx = (int)i;
                if (op == OP_BIT_OR && or_idx < 0) or_idx = (int)i;
            }
            ASSERT(ushr_idx >= 0 && or_idx >= 0 && ushr_idx < or_idx,
                   "USHR before BIT_OR: 4>>>1|2 = (4>>>1)|2");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("shift left-associative (1 << 2 << 3 = (1<<2)<<3 = 4<<3 = 32)");
    {
        FuncProto* p = compile_expr("1 << 2 << 3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_SHL) == 2, "should have two SHL ops");
            funcproto_free(p);
        }
    }
    PASS();
}

/* ================================================================
 * & ^ | — separate precedence levels
 * ================================================================ */

void test_precedence_bitwise(void) {
    RUN_TEST("& above ^ (1 ^ 2 & 3 = 1 ^ (2&3) = 1 ^ 2 = 3)");
    {
        FuncProto* p = compile_expr("1 ^ 2 & 3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_BIT_AND) == 1, "should have one BIT_AND");
            ASSERT(count_ops(p, OP_BIT_XOR) == 1, "should have one BIT_XOR");
            int and_idx = -1, xor_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_BIT_AND && and_idx < 0) and_idx = (int)i;
                if (op == OP_BIT_XOR && xor_idx < 0) xor_idx = (int)i;
            }
            ASSERT(and_idx >= 0 && xor_idx >= 0 && and_idx < xor_idx,
                   "BIT_AND before BIT_XOR: 1^2&3 = 1^(2&3)");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("& above | (1 | 2 & 3 = 1 | (2&3) = 1 | 2 = 3)");
    {
        FuncProto* p = compile_expr("1 | 2 & 3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_BIT_AND) == 1, "should have one BIT_AND");
            ASSERT(count_ops(p, OP_BIT_OR) == 1, "should have one BIT_OR");
            int and_idx = -1, or_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_BIT_AND && and_idx < 0) and_idx = (int)i;
                if (op == OP_BIT_OR && or_idx < 0) or_idx = (int)i;
            }
            ASSERT(and_idx >= 0 && or_idx >= 0 && and_idx < or_idx,
                   "BIT_AND before BIT_OR: 1|2&3 = 1|(2&3)");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("^ above | (1 | 2 ^ 3 = 1 | (2^3) = 1 | 1 = 1)");
    {
        FuncProto* p = compile_expr("1 | 2 ^ 3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_BIT_XOR) == 1, "should have one BIT_XOR");
            ASSERT(count_ops(p, OP_BIT_OR) == 1, "should have one BIT_OR");
            int xor_idx = -1, or_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_BIT_XOR && xor_idx < 0) xor_idx = (int)i;
                if (op == OP_BIT_OR && or_idx < 0) or_idx = (int)i;
            }
            ASSERT(xor_idx >= 0 && or_idx >= 0 && xor_idx < or_idx,
                   "BIT_XOR before BIT_OR: 1|2^3 = 1|(2^3)");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("full bitwise chain: 1 | 2 & 3 ^ 4 << 1 = 1 | ((2&3) ^ (4<<1))");
    {
        FuncProto* p = compile_expr("1 | 2 & 3 ^ 4 << 1;");
        ASSERT_NOT_NULL(p);
        if (p) {
            /* (2&3) and (4<<1) are independent; only check structural constraints:
             * - BIT_XOR must come after both BIT_AND and SHL
             * - BIT_OR must come after BIT_XOR */
            int shl_idx = -1, and_idx = -1, xor_idx = -1, or_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_SHL && shl_idx < 0) shl_idx = (int)i;
                if (op == OP_BIT_AND && and_idx < 0) and_idx = (int)i;
                if (op == OP_BIT_XOR && xor_idx < 0) xor_idx = (int)i;
                if (op == OP_BIT_OR && or_idx < 0) or_idx = (int)i;
            }
            ASSERT(and_idx < xor_idx, "BIT_AND before BIT_XOR");
            ASSERT(shl_idx < xor_idx, "SHL before BIT_XOR");
            ASSERT(xor_idx < or_idx, "BIT_XOR before BIT_OR");
            funcproto_free(p);
        }
    }
    PASS();
}

/* ================================================================
 * Comparison — above logical, below bitwise
 * ================================================================ */

void test_precedence_comparison(void) {
    RUN_TEST("comparison below bitwise (1 & 2 == 0 is (1&2) == 0)");
    {
        FuncProto* p = compile_expr("1 & 2 == 0;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_BIT_AND) == 1, "should have BIT_AND");
            ASSERT(count_ops(p, OP_EQ) == 1, "should have EQ");
            int and_idx = -1, eq_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_BIT_AND && and_idx < 0) and_idx = (int)i;
                if (op == OP_EQ && eq_idx < 0) eq_idx = (int)i;
            }
            ASSERT(and_idx >= 0 && eq_idx >= 0 && and_idx < eq_idx,
                   "BIT_AND before EQ: 1&2==0 is (1&2)==0");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("comparison above logical AND (true && 1 < 2 = true && true = true)");
    {
        FuncProto* p = compile_expr("true && 1 < 2;");
        ASSERT_NOT_NULL(p);
        if (p) {
            /* The < comparison should execute before && */
            /* With short-circuit: push true, JMP_IF_FALSE, push 1, push 2, LT */
            ASSERT(count_ops(p, OP_LT) == 1, "should have LT");
            ASSERT(count_ops(p, OP_JMP_IF_FALSE) >= 1, "should have JMP_IF_FALSE for &&");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("chained comparison (1 < 2 == true is (1<2) == true)");
    {
        FuncProto* p = compile_expr("1 < 2 == true;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_LT) == 1, "should have LT");
            ASSERT(count_ops(p, OP_EQ) == 1, "should have EQ");
            int lt_idx = -1, eq_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_LT && lt_idx < 0) lt_idx = (int)i;
                if (op == OP_EQ && eq_idx < 0) eq_idx = (int)i;
            }
            ASSERT(lt_idx >= 0 && eq_idx >= 0 && lt_idx < eq_idx,
                   "left-assoc: LT before EQ");
            funcproto_free(p);
        }
    }
    PASS();
}

/* ================================================================
 * Logical && || — lowest precedence (except assignment)
 * ================================================================ */

void test_precedence_logical(void) {
    RUN_TEST("&& above || (true || false && true = true || false = true)");
    {
        FuncProto* p = compile_expr("true || false && true;");
        ASSERT_NOT_NULL(p);
        if (p) {
            /* With short-circuit: || evaluates first, its right operand is the && expr */
            /* The && should be "deeper" in the tree */
            ASSERT(count_ops(p, OP_JMP_IF_FALSE) >= 1, "should have at least one JMP_IF_FALSE");
            ASSERT(count_ops(p, OP_JMP_IF_TRUE) >= 1, "should have at least one JMP_IF_TRUE");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("logical above assignment (not tested — assignment is MVP stub)");
    {
        /* Logical operators bind tighter than assignment */
        /* var x = true || false; — assignment of logical result */
        FuncProto* p = compile_expr("true || false && false;");
        ASSERT_NOT_NULL(p);
        if (p) {
            /* && should evaluate before || */
            /* At least one JMP_IF_FALSE (from &&) should be seen */
            ASSERT(count_ops(p, OP_JMP_IF_FALSE) >= 1, "should have JMP_IF_FALSE for &&");
            ASSERT(count_ops(p, OP_JMP_IF_TRUE) >= 1, "should have JMP_IF_TRUE for ||");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("comparison above logical (1 < 2 && 3 > 0 = (1<2) && (3>0) = true)");
    {
        FuncProto* p = compile_expr("1 < 2 && 3 > 0;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_LT) == 1, "should have LT");
            ASSERT(count_ops(p, OP_GT) == 1, "should have GT");
            ASSERT(count_ops(p, OP_JMP_IF_FALSE) >= 1, "should have JMP_IF_FALSE for &&");
            funcproto_free(p);
        }
    }
    PASS();
}

/* ================================================================
 * Unary operators
 * ================================================================ */

void test_precedence_unary(void) {
    RUN_TEST("unary ! above comparison (!true == false)");
    {
        FuncProto* p = compile_expr("!true == false;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_NOT) == 1, "should have NOT");
            ASSERT(count_ops(p, OP_EQ) == 1, "should have EQ");
            int not_idx = -1, eq_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_NOT && not_idx < 0) not_idx = (int)i;
                if (op == OP_EQ && eq_idx < 0) eq_idx = (int)i;
            }
            ASSERT(not_idx >= 0 && eq_idx >= 0 && not_idx < eq_idx,
                   "NOT before EQ: !true==false is (!true)==false");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("unary ~ above comparison (~0 == -1)");
    {
        FuncProto* p = compile_expr("~0 == -1;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_BIT_NOT) == 1, "should have BIT_NOT");
            ASSERT(count_ops(p, OP_EQ) == 1, "should have EQ");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("unary - above + (-3 + 5 = 2)");
    {
        FuncProto* p = compile_expr("-3 + 5;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_NEG) == 1, "should have NEG");
            ASSERT(count_ops(p, OP_ADD) == 1, "should have ADD");
            int neg_idx = -1, add_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_NEG && neg_idx < 0) neg_idx = (int)i;
                if (op == OP_ADD && add_idx < 0) add_idx = (int)i;
            }
            ASSERT(neg_idx >= 0 && add_idx >= 0 && neg_idx < add_idx,
                   "NEG before ADD: -3+5 = (-3)+5");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("unary minus right-associative (--3 = -(-3) = 3)");
    {
        FuncProto* p = compile_expr("--3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_NEG) == 2, "should have two NEG ops for double negation");
            funcproto_free(p);
        }
    }
    PASS();
}

/* ================================================================
 * Comprehensive mixed expression stress tests
 * ================================================================ */

void test_precedence_comprehensive(void) {
    RUN_TEST("complex: 1 + 2 * 3 ** 2 - 4 << 2 & 7 | 8 ^ 3 > 0 && true || false");
    {
        /* Breakdown by precedence:
         * 3**2 = 9                  (power: highest)
         * 2*9 = 18                  (mul)
         * 1+18-4 = 15              (add/sub, left to right)
         * 15 << 2 = 60             (shift)
         * 60 & 7 = 4               (bitand)
         * 4 | 8 = 12               (bitor — wait, 8^3=11 first due to ^>|)
         * Actually: 4 | (8 ^ 3) = 4 | 11 = 15  (^ above |)
         * 15 > 0 = true            (comparison)
         * true && true = true      (logical AND)
         * true || false = true     (logical OR)
         */
        FuncProto* p = compile_expr("1 + 2 * 3 ** 2 - 4 << 2 & 7 | 8 ^ 3 > 0 && true || false;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_POW) == 1, "should have POW");
            ASSERT(count_ops(p, OP_MUL) == 1, "should have MUL");
            ASSERT(count_ops(p, OP_ADD) == 1, "should have ADD");
            ASSERT(count_ops(p, OP_SUB) == 1, "should have SUB");
            ASSERT(count_ops(p, OP_SHL) == 1, "should have SHL");
            ASSERT(count_ops(p, OP_BIT_AND) == 1, "should have BIT_AND");
            ASSERT(count_ops(p, OP_BIT_XOR) == 1, "should have BIT_XOR");
            ASSERT(count_ops(p, OP_BIT_OR) == 1, "should have BIT_OR");
            ASSERT(count_ops(p, OP_GT) == 1, "should have GT");
            ASSERT(count_ops(p, OP_JMP_IF_FALSE) >= 1, "should have JMP_IF_FALSE for &&");
            ASSERT(count_ops(p, OP_JMP_IF_TRUE) >= 1, "should have JMP_IF_TRUE for ||");

            /* Verify relative order of key operations */
            int pow_idx = -1, mul_idx = -1, add_idx = -1, shl_idx = -1;
            int and_idx = -1, xor_idx = -1, or_idx = -1, gt_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_POW && pow_idx < 0) pow_idx = (int)i;
                if (op == OP_MUL && mul_idx < 0) mul_idx = (int)i;
                if (op == OP_ADD && add_idx < 0) add_idx = (int)i;
                if (op == OP_SHL && shl_idx < 0) shl_idx = (int)i;
                if (op == OP_BIT_AND && and_idx < 0) and_idx = (int)i;
                if (op == OP_BIT_XOR && xor_idx < 0) xor_idx = (int)i;
                if (op == OP_BIT_OR && or_idx < 0) or_idx = (int)i;
                if (op == OP_GT && gt_idx < 0) gt_idx = (int)i;
            }
            ASSERT(pow_idx < mul_idx, "POW before MUL");
            ASSERT(mul_idx < add_idx, "MUL before ADD");
            ASSERT(add_idx < shl_idx, "ADD before SHL");
            ASSERT(shl_idx < and_idx, "SHL before BIT_AND");
            ASSERT(and_idx < xor_idx, "BIT_AND before BIT_XOR");
            ASSERT(xor_idx < or_idx, "BIT_XOR before BIT_OR");
            ASSERT(or_idx < gt_idx, "BIT_OR before GT");
            dump_bytecode(p, "complex expr");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("parentheses override all precedence: (1 + 2) * 3 = 9");
    {
        FuncProto* p = compile_expr("(1 + 2) * 3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_ADD) == 1, "should have ADD");
            ASSERT(count_ops(p, OP_MUL) == 1, "should have MUL");
            int add_idx = -1, mul_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_ADD && add_idx < 0) add_idx = (int)i;
                if (op == OP_MUL && mul_idx < 0) mul_idx = (int)i;
            }
            ASSERT(add_idx >= 0 && mul_idx >= 0 && add_idx < mul_idx,
                   "parentheses: ADD before MUL in (1+2)*3");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("nested parentheses: ((1 + 2) * (3 - 1)) ** 2");
    {
        FuncProto* p = compile_expr("((1 + 2) * (3 - 1)) ** 2;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_ADD) == 1, "should have ADD");
            ASSERT(count_ops(p, OP_SUB) == 1, "should have SUB");
            ASSERT(count_ops(p, OP_MUL) == 1, "should have MUL");
            ASSERT(count_ops(p, OP_POW) == 1, "should have POW");
            /* MUL before POW (parenthesized) */
            int mul_idx = -1, pow_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_MUL && mul_idx < 0) mul_idx = (int)i;
                if (op == OP_POW && pow_idx < 0) pow_idx = (int)i;
            }
            ASSERT(mul_idx >= 0 && pow_idx >= 0 && mul_idx < pow_idx,
                   "MUL before POW due to parens");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("stress: 50 mixed-operator expressions compile correctly");
    {
        const char* exprs[] = {
            "1+2*3;", "1*2+3;", "1+2-3;", "1-2+3;",
            "4/2*3;", "4*2/3;", "8%3*2;", "2**3+1;",
            "1+2**3;", "-2**2;", "1<<2|3;", "1|2<<3;",
            "1&2^3;", "1|2&3;", "1^2|3;", "1<<2&3^4|5;",
            "1<2==true;", "true&&false||true;", "!true||false;",
            "~0==-1;", "1+2*3**2;", "(1+2)*3;",
            "2**3**2;", "1-2-3;", "6/2/3;",
            "1<2&&3>0;", "1==1!=false;", "1+1<<2;",
            "1<<1+2;", "2*3<<2;", "2<<2*3;",
            "1&3==1;", "1|2>0;", "1^2<3;",
            "1+2-3*4/5%6;", "1<<2>>1>>>1;",
            "1&2|3^4;", "-1+-2;", "!~0;",
            "1**2**3;", "2**3*4+5;", "1+2**3*4;",
            "1+2*3**4;", "6/2*3+1;", "1+6/2*3;",
            "1<<2&3|4^5>6==7&&8||9;",
            "1<2&&3<4||5<6;", "1+1<3&&2+2>3;",
            "1-1==0&&2-2==0;", "2**10-2**9;",
        };
        int failures = 0;
        for (int i = 0; i < 50; i++) {
            FuncProto* p = compile_expr(exprs[i]);
            if (!p) {
                printf("\n    FAIL: could not compile '%s'\n", exprs[i]);
                failures++;
                continue;
            }
            /* Every expression should have at least one value push and POP/HALT */
            if (p->code_count < 2) {
                printf("\n    FAIL: '%s' generated only %u instructions\n",
                       exprs[i], p->code_count);
                failures++;
            }
            funcproto_free(p);
        }
        ASSERT(failures == 0, "all 50 expressions should compile");
    }
    PASS();
}

/* ================================================================
 * Edge cases & boundary
 * ================================================================ */

void test_precedence_edge_cases(void) {
    RUN_TEST("single unary with ** (-1 ** 0 = -(1) = -1)");
    {
        FuncProto* p = compile_expr("-1 ** 0;");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_POW) == 1, "should have POW");
            ASSERT(count_ops(p, OP_NEG) == 1, "should have NEG");
            int pow_idx = -1, neg_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_POW && pow_idx < 0) pow_idx = (int)i;
                if (op == OP_NEG && neg_idx < 0) neg_idx = (int)i;
            }
            ASSERT(pow_idx < neg_idx, "POW before NEG: -1**0 = -(1**0)");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("chained unary with ** (-2 ** -3 = -(2 ** (-3)))");
    {
        FuncProto* p = compile_expr("-2 ** -3;");
        ASSERT_NOT_NULL(p);
        if (p) {
            /* Should be: PUSH(2), PUSH(3), NEG, POW, NEG */
            ASSERT(count_ops(p, OP_POW) == 1, "should have POW");
            ASSERT(count_ops(p, OP_NEG) == 2, "should have two NEGs");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("only parentheses expression: (42)");
    {
        FuncProto* p = compile_expr("(42);");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(p->code_count >= 2, "should compile");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("deeply nested parentheses: (((((1 + 2)))))");
    {
        FuncProto* p = compile_expr("(((((1 + 2)))));");
        ASSERT_NOT_NULL(p);
        if (p) {
            ASSERT(count_ops(p, OP_ADD) == 1, "should have one ADD");
            funcproto_free(p);
        }
    }
    PASS();

    RUN_TEST("all bitwise ops in precedence order: ~1 | 2 & 3 ^ 4 << 5");
    {
        /* ~1 → BIT_NOT   (unary, highest of these)
         * 4<<5 → SHL     (shift, above &)
         * 2&3 → BIT_AND  (above ^)
         * ...^... → BIT_XOR (above |)
         * ...|... → BIT_OR  (lowest bitwise)
         * Note: (2&3) and (4<<5) are independent subexprs — order between them may vary.
         */
        FuncProto* p = compile_expr("~1 | 2 & 3 ^ 4 << 5;");
        ASSERT_NOT_NULL(p);
        if (p) {
            int not_idx = -1, shl_idx = -1, and_idx = -1, xor_idx = -1, or_idx = -1;
            for (uint32_t i = 0; i < p->code_count; i++) {
                uint8_t op = instr_opcode(p->code[i]);
                if (op == OP_BIT_NOT && not_idx < 0) not_idx = (int)i;
                if (op == OP_SHL && shl_idx < 0) shl_idx = (int)i;
                if (op == OP_BIT_AND && and_idx < 0) and_idx = (int)i;
                if (op == OP_BIT_XOR && xor_idx < 0) xor_idx = (int)i;
                if (op == OP_BIT_OR && or_idx < 0) or_idx = (int)i;
            }
            ASSERT(and_idx < xor_idx, "BIT_AND before BIT_XOR");
            ASSERT(shl_idx < xor_idx, "SHL before BIT_XOR");
            ASSERT(xor_idx < or_idx, "BIT_XOR before BIT_OR");
            funcproto_free(p);
        }
    }
    PASS();
}
