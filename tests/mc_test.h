/* SPDX-License-Identifier: MIT -- minimal test harness, no dependencies. */
#ifndef MC_TEST_H
#define MC_TEST_H

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int mc_test_failures = 0;
static int mc_test_checks = 0;
static int mc_test_cases = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        mc_test_checks++;                                                        \
        if (!(cond)) {                                                           \
            mc_test_failures++;                                                  \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                    \
    do {                                                                         \
        double mc_a_ = (a), mc_b_ = (b);                                         \
        mc_test_checks++;                                                        \
        if (!(fabs(mc_a_ - mc_b_) <= (eps))) {                                   \
            mc_test_failures++;                                                  \
            fprintf(stderr, "%s:%d: CHECK_NEAR failed: %s=%.17g %s=%.17g eps=%g\n", \
                    __FILE__, __LINE__, #a, mc_a_, #b, mc_b_, (double)(eps));    \
        }                                                                        \
    } while (0)

#define RUN(fn)                                                                  \
    do {                                                                         \
        int before_ = mc_test_failures;                                          \
        mc_test_cases++;                                                         \
        fn();                                                                    \
        printf("%s %s\n", mc_test_failures == before_ ? "PASS" : "FAIL", #fn);   \
    } while (0)

#define TEST_MAIN_END()                                                          \
    do {                                                                         \
        printf("%d cases, %d checks, %d failures\n", mc_test_cases, mc_test_checks, \
               mc_test_failures);                                                \
        return mc_test_failures ? EXIT_FAILURE : EXIT_SUCCESS;                   \
    } while (0)

#endif
