/* SPDX-License-Identifier: MPL-2.0 */
/* Shared by the brr_program_test sources: the CHECK macro, the fixed-seed generator and each part's entry point. */
#ifndef BRR_PROGRAM_TEST_H
#define BRR_PROGRAM_TEST_H

#include "program.h"

#include <stdio.h>

extern int g_failures;

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) {                                           \
            g_failures++;                                        \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                        \
            fputc('\n', stderr);                                 \
        }                                                        \
    } while (0)

/* Fixed-seed LCG, so every run tests the same programs. */
uint32_t test_rand(void);

void test_vertex(void);   /* tests/program_vp.c */
void test_fragment(void); /* tests/program_fp.c */
void test_common(void);   /* tests/program_common.c: policy table, identity, text */

#endif
