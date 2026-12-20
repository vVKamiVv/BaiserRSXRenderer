/* SPDX-License-Identifier: MPL-2.0 */
/* Programs assembled by PSL1GHT cgcomp (tools/cgcomp, MIT, commit 63bed9b6330f3f781142194bf01641fcc0125f7c), as an
 * outside check on the decoders. Each source was assembled with `cgcomp -v -a x.vp x.vpo` or
 * `cgcomp -f -a x.fp x.fpo`; the output is pasted here, so ctest never needs cgcomp:
 * - VP: the .vpo ucode as host-order words (the file stores each word big-endian);
 * - FP: the .fpo ucode bytes as stored, which is the guest memory form, and the uniform's constant-offset table
 *   (byte offsets from the ucode start).
 * The sources avoid the constructs cgcomp assembles wrongly or not at all. The expected text and ambiguity masks
 * were written from a field reading of these words, not from what the source meant.
 *
 * cgcomp quirks the text keeps: FP sources an op does not read are TEMP R0 (never printed); the IF, LOOP and REP
 * slots carry fp16 precision; an FP read of f[TEX0-7] gets displacement 0x7FC in W3 19-29 without the index bit,
 * TEX included; RC destinations and KIL carry dst 0x3F with W0.30; VP vector-only slots carry scalar temp 0x3F, and
 * VP flow slots scalar mask xyzw. FP flow markers (ELSE, ENDIF, ENDLOOP) own no slot, so they print '-' for it and
 * its words. A #const is an internal constant, so only the #var uniform has an offset table. */
#ifndef BRR_PROGRAMS_CGCOMP_H
#define BRR_PROGRAMS_CGCOMP_H

#include <stdint.h>

typedef struct cg_vp {
    const char* name;
    uint32_t nslots;
    uint32_t words[8][4];
    const char* text; /* BRR_TEXT_ASM, with the 16 id digits as x */
    uint32_t ambiguous;
} cg_vp;

typedef struct cg_fp {
    const char* name;
    uint32_t size;
    uint8_t bytes[14 * 16];
    uint32_t nconst, con[4];  /* every inline-constant slot's byte offset, from the slot walk */
    uint32_t ntable, table[4]; /* cgcomp's constant-offset table entries */
    const char* text;
    uint32_t ambiguous;
} cg_fp;

static const cg_vp k_cg_vp[] = {
    /* !!VP2.0
     * DP4 R0.x, v[0], c[0];
     * DP4 R0.y, v[0], c[1];
     * DP4 R0.z, v[0], c[2];
     * DP4 R0.w, v[0], c[3];
     * MOV o[HPOS], R0;
     * MOV o[1], v[3];
     * END */
    {"vp_transform", 6,
        {
            {0x00001c6c, 0x01c0000d, 0x8106c0c3, 0x60411ffc},
            {0x00001c6c, 0x01c0100d, 0x8106c0c3, 0x60409ffc},
            {0x00001c6c, 0x01c0200d, 0x8106c0c3, 0x60405ffc},
            {0x00001c6c, 0x01c0300d, 0x8106c0c3, 0x60403ffc},
            {0x401f9c6c, 0x0040000d, 0x8086c083, 0x6041ff80},
            {0x401f9c6c, 0x0040030d, 0x8106c083, 0x6041ff85},
        },
        "vp start 0 slots 6 ins 7 id xxxxxxxxxxxxxxxx\n"
        "flags -\n"
        "ambiguous -\n"
        "in v[0] v[3]\n"
        "out o[0].xyzw o[1].xyzw\n"
        "tex -\n"
        "const c[0-3]\n"
        "   0  0    vec DP4 R0.x, v[0].xyzw, c[0].xyzw  ; 00001c6c 01c0000d 8106c0c3 60411ffc\n"
        "   1  1    vec DP4 R0.y, v[0].xyzw, c[1].xyzw  ; 00001c6c 01c0100d 8106c0c3 60409ffc\n"
        "   2  2    vec DP4 R0.z, v[0].xyzw, c[2].xyzw  ; 00001c6c 01c0200d 8106c0c3 60405ffc\n"
        "   3  3    vec DP4 R0.w, v[0].xyzw, c[3].xyzw  ; 00001c6c 01c0300d 8106c0c3 60403ffc\n"
        "   4  4    vec MOV o[0].xyzw, R0.xyzw  ; 401f9c6c 0040000d 8086c083 6041ff80\n"
        "   5  5    vec MOV o[1].xyzw, v[3].xyzw  ; 401f9c6c 0040030d 8106c083 6041ff85\n"
        "   6  5    END  ; 401f9c6c 0040030d 8106c083 6041ff85\n",
        0},
    /* !!ARBvp1.0
     * OPTION NV_vertex_program3;
     * RCP R1.x, v[0].w;
     * ARL A0.x, v[1];
     * MOVC RC.x, v[0];
     * BRA skip (GT.x);
     * MOV o[COL0], v[3];
     * skip:
     * CAL tail;
     * MOV o[TEX0], R1;
     * tail:
     * MOV o[HPOS], v[0];
     * END
     * BRA and CAL are scalar 0x09 and 0x0B (RPCS3 BRI and CLI) with 9-bit absolute targets; MOVC sets D0 14 and 29,
     * which both vp_cc_rule readings take as a CC0 write when the slot has no other destination. */
    {"vp_flow", 8,
        {
            {0x001f9c6c, 0x1000000d, 0x8106c09f, 0xe05000fc},
            {0x00001c6c, 0x0340010d, 0x8106c083, 0x60411ffc},
            {0x201fdc6c, 0x0040000d, 0x8106c083, 0x60411ffc},
            {0x001fb000, 0x4800000d, 0x8106c080, 0xa05e1ffc},
            {0x401f9c6c, 0x0040030d, 0x8106c083, 0x6041ff84},
            {0x001f9c6c, 0x5800000d, 0x8106c080, 0xe05e1ffc},
            {0x401f9c6c, 0x0040000d, 0x8286c083, 0x6041ff9c},
            {0x401f9c6c, 0x0040000d, 0x8106c083, 0x6041ff81},
        },
        "vp start 0 slots 8 ins 9 id xxxxxxxxxxxxxxxx\n"
        "flags FLOW|GOTO|ADDR|CC\n"
        "ambiguous -\n"
        "in v[0] v[1] v[3]\n"
        "out o[0].xyzw o[1].xyzw o[7].xyzw\n"
        "tex -\n"
        "const -\n"
        "   0  0    sca RCP R1.x, v[0].wwww  ; 001f9c6c 1000000d 8106c09f e05000fc\n"
        "   1  1    vec ARL A0.x, v[1].xyzw  ; 00001c6c 0340010d 8106c083 60411ffc\n"
        "   2  2    vec MOVC0 -, v[0].xyzw  ; 201fdc6c 0040000d 8106c083 60411ffc\n"
        "   3  3    JUMP (GT.xxxx) -> @5  ; 001fb000 4800000d 8106c080 a05e1ffc\n"
        "   4  4    vec MOV o[1].xyzw, v[3].xyzw  ; 401f9c6c 0040030d 8106c083 6041ff84\n"
        "   5 @5    CALL -> @7  ; 001f9c6c 5800000d 8106c080 e05e1ffc\n"
        "   6 @6    vec MOV o[7].xyzw, R1.xyzw  ; 401f9c6c 0040000d 8286c083 6041ff9c\n"
        "   7 @7    vec MOV o[0].xyzw, v[0].xyzw  ; 401f9c6c 0040000d 8106c083 6041ff81\n"
        "   8  7    END  ; 401f9c6c 0040000d 8106c083 6041ff81\n",
        0},
};

static const cg_fp k_cg_fp[] = {
    /* !!FP2.0
     * #var float4 tint : : c[1] : 1 : 1
     * #const c[0] = 0.5 0.25 1 2
     * TEX R1, f[TEX0], texture[0], 2D;
     * MULR R2, R1, f[COL0];
     * MADR R3, R2, R1, c[0];
     * TXL R4, R3, texture[1], 2D;
     * ADDR R4, R4, c[1];
     * MOVR o[COLR], R4;
     * END
     * TXL's src1 is R3.wwww, which both fp_lod_src1 readings take as the LOD. */
    {"fp_tex_const", 8 * 16,
        {
            0x9e, 0x02, 0x17, 0x00, 0xc8, 0x01, 0x1c, 0x9d, 0xc8, 0x00, 0x00, 0x01, 0xc8, 0x00, 0x3f, 0xe1,
            0x3e, 0x04, 0x02, 0x00, 0xc8, 0x04, 0x1c, 0x9d, 0xc8, 0x01, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
            0x1e, 0x06, 0x04, 0x00, 0xc8, 0x08, 0x1c, 0x9d, 0xc8, 0x04, 0x00, 0x01, 0xc8, 0x02, 0x00, 0x01,
            0x00, 0x00, 0x3f, 0x00, 0x00, 0x00, 0x3e, 0x80, 0x00, 0x00, 0x3f, 0x80, 0x00, 0x00, 0x40, 0x00,
            0x1e, 0x08, 0x2f, 0x02, 0xc8, 0x0c, 0x1c, 0x9d, 0xfe, 0x0c, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
            0x1e, 0x08, 0x03, 0x00, 0xc8, 0x10, 0x1c, 0x9d, 0xc8, 0x02, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x1e, 0x01, 0x01, 0x00, 0xc8, 0x10, 0x1c, 0x9d, 0xc8, 0x00, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
        },
        2, {0x30, 0x60}, 1, {0x60},
        "fp slots 8 size 128 ins 6 id xxxxxxxxxxxxxxxx\n"
        "flags -\n"
        "ambiguous -\n"
        "slot rules -\n"
        "in f[COL0] f[TEX0]\n"
        "tex 0:plain 1:lod\n"
        "const k0@0x0030 k1@0x0060\n"
        "   0  0    TEX R1.xyzw, f[TEX0].xyzw, tex[0]  ; 17009e02 1c9dc801 0001c800 3fe1c800\n"
        "   1  1    MULR R2.xyzw, R1.xyzw, f[COL0].xyzw  ; 02003e04 1c9dc804 0001c801 0001c800\n"
        "   2  2    MADR R3.xyzw, R2.xyzw, R1.xyzw, k0.xyzw  ; 04001e06 1c9dc808 0001c804 0001c802\n"
        "     data 3  (0.5, 0.25, 1, 2)  ; 3f000000 3e800000 3f800000 40000000\n"
        "   3  4    TEX R4.xyzw, R3.xyzw, tex[1] lod R3.wwww  ; 2f021e08 1c9dc80c 0001fe0c 0001c800\n"
        "   4  5    ADDR R4.xyzw, R4.xyzw, k1.xyzw  ; 03001e08 1c9dc810 0001c802 0001c800\n"
        "     data 6  (0, 0, 0, 0)  ; 00000000 00000000 00000000 00000000\n"
        "   5  7    MOVR R0.xyzw, R4.xyzw  ; 01001e01 1c9dc810 0001c800 0001c800\n",
        0},
    /* !!FP2.0
     * #var float4 bias : : c[2] : 1 : 1
     * #const c[0] = 4 0 1 0
     * #const c[1] = 3 0 0 0
     * MOVRC RC.x, f[COL0];
     * IF GT.x;
     * ADDR R1, f[COL0], c[2];
     * ELSE;
     * MOVR R1, f[COL1];
     * ENDIF;
     * LOOP c[0];
     * ADDR R1, R1, f[COL0];
     * ENDLOOP;
     * REP c[1];
     * MOVRC RC.x, R1;
     * BRK GT.x;
     * ADDR R1, R1, c[2];
     * ENDREP;
     * KIL GT.x;
     * MOVR o[COLR], R1;
     * END
     * The uniform's slots sit inside the IF and the REP, so their dword offsets count the data slots. */
    {"fp_flow", 14 * 16,
        {
            0x23, 0x7e, 0x41, 0x00, 0xc8, 0x01, 0x1c, 0x9d, 0xc8, 0x00, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x42, 0x40, 0x00, 0x00, 0x00, 0x10, 0x00, 0x10, 0x80, 0x00, 0x00, 0x14, 0x00, 0x00,
            0x3e, 0x02, 0x03, 0x00, 0xc8, 0x01, 0x1c, 0x9d, 0xc8, 0x02, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x5e, 0x02, 0x01, 0x00, 0xc8, 0x01, 0x1c, 0x9d, 0xc8, 0x00, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x43, 0x40, 0x00, 0x00, 0x1c, 0x9c, 0x00, 0x10, 0x80, 0x08, 0x00, 0x1c, 0x00, 0x00,
            0x3e, 0x02, 0x03, 0x00, 0xc8, 0x04, 0x1c, 0x9d, 0xc8, 0x01, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x44, 0x40, 0x00, 0x00, 0x1c, 0x9c, 0x0c, 0x0c, 0x80, 0x18, 0x00, 0x30, 0x00, 0x00,
            0x03, 0x7e, 0x41, 0x00, 0xc8, 0x04, 0x1c, 0x9d, 0xc8, 0x00, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x1e, 0x02, 0x03, 0x00, 0xc8, 0x04, 0x1c, 0x9d, 0xc8, 0x02, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x1e, 0x7e, 0x52, 0x00, 0xc8, 0x00, 0x00, 0x11, 0xc8, 0x00, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
            0x1e, 0x01, 0x01, 0x00, 0xc8, 0x04, 0x1c, 0x9d, 0xc8, 0x00, 0x00, 0x01, 0xc8, 0x00, 0x00, 0x01,
        },
        2, {0x30, 0xb0}, 2, {0x30, 0xb0},
        "fp slots 14 size 224 ins 16 id xxxxxxxxxxxxxxxx\n"
        "flags FLOW|KIL|CC\n"
        "ambiguous -\n"
        "slot rules -\n"
        "in f[COL0] f[COL1]\n"
        "tex -\n"
        "const k0@0x0030 k1@0x00b0\n"
        "   0  0    MOVRC0 -, f[COL0].xyzw  ; 4100237e 1c9dc801 0001c800 0001c800\n"
        "   1  1    IF (GT.xxxx) -> @3  ; 42400000 00100000 80000010 00000014\n"
        "   2  2    ADDR R1.xyzw, f[COL0].xyzw, k0.xyzw  ; 03003e02 1c9dc801 0001c802 0001c800\n"
        "     data 3  (0, 0, 0, 0)  ; 00000000 00000000 00000000 00000000\n"
        "   3  -    ELSE -> @5  ; -\n"
        "   4  4    MOVR R1.xyzw, f[COL1].xyzw  ; 01005e02 1c9dc801 0001c800 0001c800\n"
        "   5  -    ENDIF  ; -\n"
        "   6  5    LOOP 4,0,+1 -> @8  ; 43400000 1c9c0000 80080010 0000001c\n"
        "   7  6    ADDR R1.xyzw, R1.xyzw, f[COL0].xyzw  ; 03003e02 1c9dc804 0001c801 0001c800\n"
        "   8  -    ENDLOOP -> @6  ; -\n"
        "   9  7    REP 3 -> @13  ; 44400000 1c9c0000 80180c0c 00000030\n"
        "  10  8    MOVRC0 -, R1.xyzw  ; 4100037e 1c9dc804 0001c800 0001c800\n"
        "  11  9    BRK (GT.xxxx) -> @13  ; 40000000 00100000 80000000 00000000\n"
        "  12  10   ADDR R1.xyzw, R1.xyzw, k1.xyzw  ; 03001e02 1c9dc804 0001c802 0001c800\n"
        "     data 11  (0, 0, 0, 0)  ; 00000000 00000000 00000000 00000000\n"
        "  13  -    ENDLOOP -> @9  ; -\n"
        "  14  12   KIL (GT.xxxx)  ; 52001e7e 0011c800 0001c800 0001c800\n"
        "  15  13   MOVR R0.xyzw, R1.xyzw  ; 01001e01 1c9dc804 0001c800 0001c800\n",
        0},
};

#endif
