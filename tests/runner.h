/* runner.h - tiny dependency-free test runner. Include once per test file.
 *
 *   static void test_foo(void) { CHECK(1 + 1 == 2); }
 *   int main(void) { RUN(test_foo); return TEST_REPORT(); }
 *
 * A failed CHECK prints file:line and the expression, marks the current test
 * failed, and keeps going so one run shows every failure. */
#ifndef GH_TEST_RUNNER_H
#define GH_TEST_RUNNER_H

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

static int t_checks, t_failed_checks, t_tests, t_failed_tests, t_cur_failed;

#define CHECK(cond)                                                            \
    do {                                                                       \
        t_checks++;                                                            \
        if (!(cond)) {                                                         \
            t_failed_checks++;                                                 \
            t_cur_failed = 1;                                                  \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                      \
    } while (0)

#define CHECK_EQ_U32(got, want)                                                \
    do {                                                                       \
        uint32_t g_ = (uint32_t)(got), w_ = (uint32_t)(want);                  \
        t_checks++;                                                            \
        if (g_ != w_) {                                                        \
            t_failed_checks++;                                                 \
            t_cur_failed = 1;                                                  \
            fprintf(stderr, "  FAIL %s:%d: %s == 0x%08" PRIx32                 \
                    ", want 0x%08" PRIx32 "\n", __FILE__, __LINE__, #got, g_, w_); \
        }                                                                      \
    } while (0)

#define CHECK_EQ_INT(got, want)                                                \
    do {                                                                       \
        long long g_ = (long long)(got), w_ = (long long)(want);               \
        t_checks++;                                                            \
        if (g_ != w_) {                                                        \
            t_failed_checks++;                                                 \
            t_cur_failed = 1;                                                  \
            fprintf(stderr, "  FAIL %s:%d: %s == %lld, want %lld\n",           \
                    __FILE__, __LINE__, #got, g_, w_);                         \
        }                                                                      \
    } while (0)

#define RUN(fn)                                                                \
    do {                                                                       \
        t_cur_failed = 0;                                                      \
        t_tests++;                                                             \
        fn();                                                                  \
        if (t_cur_failed)                                                      \
            t_failed_tests++;                                                  \
        printf("  %s %s\n", t_cur_failed ? "FAIL" : "ok  ", #fn);              \
    } while (0)

#define TEST_REPORT()                                                          \
    (printf("  %d/%d tests passed, %d/%d checks passed\n",                     \
            t_tests - t_failed_tests, t_tests, t_checks - t_failed_checks,     \
            t_checks),                                                         \
     fflush(stdout), t_failed_tests ? 1 : 0)

#endif
