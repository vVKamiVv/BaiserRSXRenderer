/* SPDX-License-Identifier: MPL-2.0 */
/*
 * brr_program_test: the RSX vertex and fragment program decoders, their intermediate form, the disassembler and the
 * program identity, with no GPU. Expected values come from an encoder written apart from the decoders, from real-RSX
 * instruction words (RPCS3 issue #19778) and from PSL1GHT cgcomp output.
 */
#include "program_test.h"

int g_failures;

static uint32_t g_rng = 1;

uint32_t test_rand(void)
{
    const uint32_t hi = (g_rng = g_rng * 1103515245u + 12345u) >> 16; /* the LCG's low bits are weak */
    return (hi << 16) | ((g_rng = g_rng * 1103515245u + 12345u) >> 16);
}

int main(void)
{
    test_vertex();
    test_fragment();
    test_common();
    if (g_failures)
        fprintf(stderr, "%d check(s) failed\n", g_failures);
    else
        printf("programs: all checks passed\n");
    return g_failures ? 1 : 0;
}
