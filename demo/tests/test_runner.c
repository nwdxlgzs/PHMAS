/**
 * Test Runner — Lightweight test framework for PAL, GC, and VM tests
 */

#include "test_common.h"
#include <stdarg.h>

/* ================================================================
 * Global test state
 * ================================================================ */

int tests_run = 0;
int tests_passed = 0;
int tests_failed = 0;
const char* current_suite = NULL;

/* ================================================================
 * Test framework functions
 * ================================================================ */

void test_suite(const char* name) {
    current_suite = name;
    printf("\n=== %s ===\n", name);
}

void run_test(const char* name) {
    tests_run++;
    printf("  %-50s ", name);
    fflush(stdout);
}

void pass(void) {
    tests_passed++;
    printf("PASS\n");
}

void fail(const char* fmt, ...) {
    tests_failed++;
    printf("FAIL — ");
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
    printf("\n");
}

void assert_true(int cond, const char* fmt, ...) {
    if (!cond) {
        tests_failed++;
        printf("FAIL — ");
        if (fmt) {
            va_list args;
            va_start(args, fmt);
            vprintf(fmt, args);
            va_end(args);
        }
        printf("\n");
    }
}

void assert_eq_int(int64_t a, int64_t b) {
    if (a != b) {
        tests_failed++;
        printf("FAIL — expected %lld, got %lld\n",
               (long long)b, (long long)a);
    }
}

void assert_eq_str(const char* a, const char* b) {
    if (!a || !b || strcmp(a, b) != 0) {
        tests_failed++;
        printf("FAIL — expected \"%s\", got \"%s\"\n",
               b ? b : "(null)", a ? a : "(null)");
    }
}

void assert_not_null(void* p) {
    if (p == NULL) {
        tests_failed++;
        printf("FAIL — expected non-null pointer\n");
    }
}

void assert_null(void* p) {
    if (p != NULL) {
        tests_failed++;
        printf("FAIL — expected null pointer, got %p\n", p);
    }
}

/* ================================================================
 * Forward declarations for test entry points
 * ================================================================ */

void test_pal_thread(void);
void test_pal_mutex(void);
void test_pal_cond(void);
void test_pal_atomics(void);
void test_pal_time(void);

void test_gc_lifecycle(void);
void test_gc_alloc_free(void);
void test_gc_mark_sweep(void);
void test_gc_mmap(void);
void test_gc_type_descriptor(void);
void test_gc_stats(void);

void test_vm_value(void);
void test_vm_lexer(void);
void test_vm_parser_basic(void);
void test_vm_dispatch_basic(void);

void test_concurrent_threads(void);
void test_concurrent_mutex(void);
void test_concurrent_gc_alloc(void);

void test_stress_alloc(void);
void test_stress_gc_cyclic(void);

void test_precedence_power(void);
void test_precedence_mult(void);
void test_precedence_shift(void);
void test_precedence_bitwise(void);
void test_precedence_comparison(void);
void test_precedence_logical(void);
void test_precedence_unary(void);
void test_precedence_comprehensive(void);
void test_precedence_edge_cases(void);

void test_acceptance_base64(void);
void test_acceptance_gc_cycle(void);
void test_acceptance_closure(void);
void test_acceptance_edge_cases(void);
void test_acceptance_string_concat(void);
void test_acceptance_global_vars(void);
void test_acceptance_nested_literals(void);
void test_acceptance_cross_type_eq(void);
void test_acceptance_shift_large(void);

/* ================================================================
 * Main
 * ================================================================ */

int main(void) {
    printf("PHMAS Demo VM — Test Suite\n");
    printf("==========================\n");

#if defined(TEST_PAL_ONLY)
    TEST_SUITE("PAL Tests");
    test_pal_thread();
    test_pal_mutex();
    test_pal_cond();
    test_pal_atomics();
    test_pal_time();

#elif defined(TEST_GC_ONLY)
    TEST_SUITE("GC Tests");
    test_gc_lifecycle();
    test_gc_alloc_free();
    test_gc_mark_sweep();
    test_gc_mmap();
    test_gc_type_descriptor();
    test_gc_stats();

#elif defined(TEST_VM_ONLY)
    TEST_SUITE("VM Tests");
    test_vm_value();
    test_vm_lexer();
    test_vm_parser_basic();
    test_vm_dispatch_basic();

#else
    /* Run all tests */
    TEST_SUITE("PAL Tests");
    test_pal_thread();
    test_pal_mutex();
    test_pal_cond();
    test_pal_atomics();
    test_pal_time();

    TEST_SUITE("GC Tests");
    test_gc_lifecycle();
    test_gc_alloc_free();
    test_gc_mark_sweep();
    test_gc_mmap();
    test_gc_type_descriptor();
    test_gc_stats();

    TEST_SUITE("VM Tests");
    test_vm_value();
    test_vm_lexer();
    test_vm_parser_basic();
    test_vm_dispatch_basic();

    TEST_SUITE("Concurrent Tests");
    test_concurrent_threads();
    test_concurrent_mutex();
    test_concurrent_gc_alloc();

    TEST_SUITE("Operator Precedence — Power (**)");
    test_precedence_power();
    TEST_SUITE("Operator Precedence — Multiplicative");
    test_precedence_mult();
    TEST_SUITE("Operator Precedence — Shift");
    test_precedence_shift();
    TEST_SUITE("Operator Precedence — Bitwise");
    test_precedence_bitwise();
    TEST_SUITE("Operator Precedence — Comparison");
    test_precedence_comparison();
    TEST_SUITE("Operator Precedence — Logical");
    test_precedence_logical();
    TEST_SUITE("Operator Precedence — Unary");
    test_precedence_unary();
    TEST_SUITE("Operator Precedence — Comprehensive");
    test_precedence_comprehensive();
    TEST_SUITE("Operator Precedence — Edge Cases");
    test_precedence_edge_cases();

    TEST_SUITE("Stress Tests");
    test_stress_alloc();
    test_stress_gc_cyclic();

    TEST_SUITE("Acceptance Tests — Base64");
    test_acceptance_base64();
    TEST_SUITE("Acceptance Tests — GC Cycle");
    test_acceptance_gc_cycle();
    TEST_SUITE("Acceptance Tests — Closure");
    test_acceptance_closure();
    TEST_SUITE("Acceptance Tests — Edge Cases");
    test_acceptance_edge_cases();
    TEST_SUITE("Acceptance Tests — String Concat");
    test_acceptance_string_concat();
    TEST_SUITE("Acceptance Tests — Global Vars");
    test_acceptance_global_vars();
    TEST_SUITE("Acceptance Tests — Nested Literals");
    test_acceptance_nested_literals();
    TEST_SUITE("Acceptance Tests — Cross-Type Equality");
    test_acceptance_cross_type_eq();
    TEST_SUITE("Acceptance Tests — Shift Large");
    test_acceptance_shift_large();
#endif

    /* Summary */
    printf("\n==========================\n");
    printf("Results: %d/%d passed", tests_passed, tests_run);
    if (tests_failed > 0) {
        printf(", %d FAILED", tests_failed);
    }
    printf("\n");

    return tests_failed > 0 ? 1 : 0;
}
