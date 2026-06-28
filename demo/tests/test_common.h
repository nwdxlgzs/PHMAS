/**
 * Test Framework Common Header
 *
 * Shared macros/functions for all test files.
 * Include this instead of declaring extern wrappers.
 */

#ifndef TEST_COMMON_H
#define TEST_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

/* ================================================================
 * Test state (shared across translation units via test_runner.c)
 * ================================================================ */

extern int        tests_run;
extern int        tests_passed;
extern int        tests_failed;
extern const char* current_suite;

/* ================================================================
 * Test interface (actual functions, not macros)
 * ================================================================ */

void test_suite(const char* name);
void run_test(const char* name);
void pass(void);
void fail(const char* fmt, ...);
void assert_true(int cond, const char* fmt, ...);
void assert_eq_int(int64_t a, int64_t b);
void assert_eq_str(const char* a, const char* b);
void assert_not_null(void* p);
void assert_null(void* p);

/* Convenience macros that call the functions above */
#define TEST_SUITE(name)   test_suite(name)
#define RUN_TEST(name)     run_test(name)
#define PASS()             pass()
#define FAIL(fmt, ...)     fail(fmt, ##__VA_ARGS__)
#define ASSERT(cond, ...)  assert_true((cond), ##__VA_ARGS__)
#define ASSERT_EQ_INT(a,b) assert_eq_int((int64_t)(a), (int64_t)(b))
#define ASSERT_EQ_STR(a,b) assert_eq_str((a), (b))
#define ASSERT_NOT_NULL(p) assert_not_null((void*)(p))
#define ASSERT_NULL(p)     assert_null((void*)(p))

#endif /* TEST_COMMON_H */
