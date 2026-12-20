/* SPDX-License-Identifier: MPL-2.0 */
/* What the two decoders share: the policy table, one allocation per program, the identity hash, the error phrases and
 * the disassembler. The disassembler runs on programs built here by hand, so its expected text does not depend on
 * either decoder. Programs assembled by cgcomp check both decoders from outside. */
#include "program_test.h"
#include "programs_cgcomp.h"

#include <stdlib.h>
#include <string.h>

static void test_policy_table(void)
{
    const struct {
        const char* name;
        uint32_t amb, want, got;
    } k[] = {
#define POL(f, v) {#f, BRR_AMB(f), v, brr_policy_default.f}
        POL(fp_data_slot, BRR_SLOT_TYPE2_ALU), POL(fp_branch_base, BRR_BASE_START), POL(fp_cc_select, 1),
        POL(fp_src_prec, 0), POL(fp_mask0_all, 0), POL(fp_lod_src1, 1), POL(fp_any_lane, 1), POL(fp_loop_signed, 1),
        POL(fp_max_slots, 8192), POL(vp_cc_rule, BRR_VPCC_RPCS3), POL(vp_test_scalar, 1), POL(vp_fl_drops, 0),
        POL(vp_branch_test, 1), POL(vp_any_lane, 1), POL(vp_target_bit9, 1), POL(vp_target_rel, 0),
        POL(vp_snapshot, 0), POL(vp_end_branch, 0), POL(vp_sca_mov_rep, 1), POL(vp_vec_dual, 1),
        POL(vp_vec_mask0_all, 0), POL(vp_txl_lod_w, 0), POL(vp_txl_out, 0), POL(vp_arl_d024, 0),
#undef POL
    };
    const uint32_t n = sizeof k / sizeof k[0];
    CHECK(n == sizeof(brr_policy) / sizeof(uint16_t), "the table names %u of the policy fields", n);
    uint32_t all = 0;
    for (uint32_t i = 0; i < n; i++) {
        CHECK(k[i].got == k[i].want, "%s defaults to %u, not %u", k[i].name, k[i].got, k[i].want);
        CHECK(k[i].amb == 1u << i, "%s has ambiguity bit 0x%x", k[i].name, k[i].amb);
        const char* name = brr_policy_name(i);
        CHECK(name && !strcmp(name, k[i].name), "bit %u is named %s, not %s", i, name ? name : "NULL", k[i].name);
        all |= k[i].amb;
    }
    CHECK(all == (1u << n) - 1, "the ambiguity bits are 0x%x", all);
    CHECK(!brr_policy_name(n) && !brr_policy_name(31) && !brr_policy_name(32) && !brr_policy_name(0xFFFFFFFFu),
          "a bit past the last field has no name");
}

static int inside(const void* blk, size_t nblk, const void* p, size_t n)
{
    const uint8_t *b = blk, *q = p;
    return q >= b && q + n <= b + nblk;
}

static int apart(const void* a, size_t na, const void* b, size_t nb)
{
    const uint8_t *x = a, *y = b;
    return !na || !nb || x + na <= y || y + nb <= x;
}

static int all_zero(const void* p, size_t n)
{
    const uint8_t* b = p;
    for (size_t i = 0; i < n; i++)
        if (b[i])
            return 0;
    return 1;
}

static uint64_t fnv1a(const uint8_t* b, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static void test_alloc(void)
{
    brr_prog p;
    CHECK(brr_prog_alloc(&p, BRR_VERTEX, 5, 4, 0, 7) == BRR_DECODE_OK, "a vertex program allocates");
    {
        const size_t nw = 4 * 16, nc = 7 * 4, ni = 5 * sizeof(brr_ins), nm = 4 * 2, blk = nw + nc + ni + nm + 1;
        CHECK(p.stage == BRR_VERTEX && p.nins == 5 && p.nslots == 4 && p.ncanon == 7 && p.nconst == 0,
              "the counts are kept");
        CHECK(p.words && p.canon && p.ins && p.slot_of && !p.is_data && !p.const_offset, "the vertex blocks are set");
        CHECK(inside(p.words, blk, p.canon, nc) && inside(p.words, blk, p.ins, ni) &&
                  inside(p.words, blk, p.slot_of, nm) && inside(p.words, blk, p.words, nw),
              "every vertex block lies inside the one allocation");
        CHECK(apart(p.words, nw, p.canon, nc) && apart(p.words, nw, p.ins, ni) && apart(p.words, nw, p.slot_of, nm) &&
                  apart(p.canon, nc, p.ins, ni) && apart(p.canon, nc, p.slot_of, nm) && apart(p.ins, ni, p.slot_of, nm),
              "the vertex blocks do not overlap");
        CHECK((uintptr_t)p.ins % _Alignof(brr_ins) == 0 && (uintptr_t)p.canon % 4 == 0 && (uintptr_t)p.slot_of % 2 == 0,
              "the vertex blocks are aligned");
        CHECK(all_zero(p.words, nw) && all_zero(p.canon, nc) && all_zero(p.ins, ni) && all_zero(p.slot_of, nm),
              "a vertex allocation is zero-filled");
        brr_prog_free(&p);
        const brr_prog zero = {0};
        CHECK(!memcmp(&p, &zero, sizeof p), "brr_prog_free zeroes the program");
    }

    CHECK(brr_prog_alloc(&p, BRR_FRAGMENT, 3, 6, 2, 4) == BRR_DECODE_OK, "a fragment program allocates");
    {
        const size_t nw = 6 * 16, nc = 4 * 4, no = 2 * 4, ni = 3 * sizeof(brr_ins), nd = 6;
        const size_t blk = nw + nc + no + ni + nd + 1;
        CHECK(p.stage == BRR_FRAGMENT && p.nins == 3 && p.nslots == 6 && p.ncanon == 4 && p.nconst == 2,
              "the counts are kept");
        CHECK(p.words && p.canon && p.ins && !p.slot_of && p.is_data && p.const_offset, "the fragment blocks are set");
        CHECK(inside(p.words, blk, p.canon, nc) && inside(p.words, blk, p.const_offset, no) &&
                  inside(p.words, blk, p.ins, ni) && inside(p.words, blk, p.is_data, nd),
              "every fragment block lies inside the one allocation");
        CHECK(apart(p.words, nw, p.canon, nc) && apart(p.words, nw, p.const_offset, no) &&
                  apart(p.words, nw, p.ins, ni) && apart(p.words, nw, p.is_data, nd) &&
                  apart(p.canon, nc, p.const_offset, no) && apart(p.canon, nc, p.ins, ni) &&
                  apart(p.canon, nc, p.is_data, nd) && apart(p.const_offset, no, p.ins, ni) &&
                  apart(p.const_offset, no, p.is_data, nd) && apart(p.ins, ni, p.is_data, nd),
              "the fragment blocks do not overlap");
        CHECK((uintptr_t)p.ins % _Alignof(brr_ins) == 0 && (uintptr_t)p.const_offset % 4 == 0,
              "the fragment blocks are aligned");
        CHECK(all_zero(p.words, nw) && all_zero(p.canon, nc) && all_zero(p.const_offset, no) &&
                  all_zero(p.ins, ni) && all_zero(p.is_data, nd),
              "a fragment allocation is zero-filled");

        /* 'BRRP', stage 1, then the body, each word as 4 little-endian bytes. */
        static const uint8_t bytes[] = {0x42, 0x52, 0x52, 0x50, 1, 0, 0, 0, 4, 3, 2, 1, 0xef, 0xbe, 0xad, 0xde};
        CHECK(fnv1a((const uint8_t*)"a", 1) == 0xaf63dc4c8601ec8cull, "the test's FNV-1a 64 is the published one");
        p.canon[2] = 0x01020304u;
        p.canon[3] = 0xdeadbeefu;
        brr_prog_finish(&p);
        CHECK(p.canon[0] == 0x50525242u && p.canon[1] == BRR_FRAGMENT, "the canon header is 'BRRP' and the stage");
        CHECK(p.id == fnv1a(bytes, sizeof bytes) && p.id == 0xb468c3499391205cull, "the id is %016llx",
              (unsigned long long)p.id);
        brr_prog_free(&p);
        const brr_prog zero = {0};
        CHECK(!memcmp(&p, &zero, sizeof p), "brr_prog_free zeroes the program");
    }

    brr_prog z = {0};
    brr_prog_free(&z);
    brr_prog_free(&z);
    const brr_prog zero = {0};
    CHECK(!memcmp(&z, &zero, sizeof z), "brr_prog_free is safe on a zeroed program");

    /* No host has this much memory; a host that overcommits gets a program, which is freed the same way. */
    const int rc = brr_prog_alloc(&z, BRR_VERTEX, 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 0xFFFFFFFFu);
    CHECK(rc == BRR_DECODE_NO_MEMORY || rc == BRR_DECODE_OK, "a huge allocation returns %d", rc);
    if (rc == BRR_DECODE_NO_MEMORY)
        CHECK(!memcmp(&z, &zero, sizeof z), "a failed allocation leaves the program zeroed");
    brr_prog_free(&z);
    CHECK(!memcmp(&z, &zero, sizeof z), "brr_prog_free is safe on a failed program");
}

static void test_errors(void)
{
    static const struct {
        int code;
        const char* text;
    } k[] = {
        {BRR_DECODE_OK, "no error"},
        {BRR_DECODE_NEED_MORE, "a fragment program runs past the bytes given"},
        {BRR_DECODE_TOO_LONG, "a fragment program has no END within its slot limit"},
        {BRR_DECODE_BAD_START, "a vertex program starts past slot 543"},
        {BRR_DECODE_BAD_TARGET, "a branch or block target lies outside the program"},
        {BRR_DECODE_NO_MEMORY, "out of memory"},
        {2, "unknown decode error"},
        {-5, "unknown decode error"},
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++)
        CHECK(!strcmp(brr_prog_error(k[i].code), k[i].text), "code %d reads \"%s\"", k[i].code,
              brr_prog_error(k[i].code));
}

/* An instruction with nothing written, unconditional, with no target. */
static brr_ins mk(uint16_t op, uint16_t slot, uint8_t flags)
{
    brr_ins in = {.op = op, .slot = slot, .flags = flags, .branch_bit = 0xFF, .target = BRR_NONE, .end = BRR_NONE};
    in.dst.out = 0xFF;
    in.pred.cond = BRR_COND_TR;
    in.pred.swz = 0xE4;
    return in;
}

static brr_src sr(uint8_t file, uint16_t index, uint8_t swz)
{
    return (brr_src){.file = file, .index = index, .swz = swz};
}

static void dst(brr_ins* in, uint8_t file, uint8_t index, uint8_t mask)
{
    in->dst.file = file;
    in->dst.index = index;
    in->dst.mask = mask;
}

/* Every cap from 0 to len+1: the full length back, a NUL-terminated prefix, and no byte touched at or past cap. */
static void cap_sweep(const brr_prog* p, int mode, const char* what)
{
    const size_t len = brr_prog_text(p, mode, NULL, 0);
    char* full = malloc(len + 1);
    char* buf = malloc(len + 8);
    if (!full || !buf) {
        CHECK(0, "out of memory");
        free(full);
        free(buf);
        return;
    }
    CHECK(brr_prog_text(p, mode, full, len + 1) == len && full[len] == '\0' && strlen(full) == len,
          "%s: the full text has its length", what);
    int bad = 0;
    for (size_t cap = 0; cap <= len + 1; cap++) {
        memset(buf, 0x7F, len + 8);
        const size_t r = brr_prog_text(p, mode, buf, cap);
        const size_t n = cap ? (cap - 1 < len ? cap - 1 : len) : 0;
        if (r != len || (cap && (buf[n] != '\0' || memcmp(buf, full, n))) || buf[cap] != 0x7F)
            bad++;
    }
    CHECK(!bad, "%s: %d caps of %zu give a wrong prefix, length or overrun", what, bad, len + 2);
    free(full);
    free(buf);
}

static void check_text(const brr_prog* p, int mode, const char* want, const char* what)
{
    static char buf[8192];
    const size_t n = brr_prog_text(p, mode, buf, sizeof buf);
    CHECK(n == strlen(want) && !strcmp(buf, want), "%s text:\n%s\nwanted:\n%s", what, buf, want);
    cap_sweep(p, mode, what);
}

static void test_text_vertex(void)
{
    brr_ins ins[11];
    uint32_t words[5][4];
    uint16_t slot_of[5];
    for (uint32_t s = 0; s < 5; s++) {
        slot_of[s] = (uint16_t)(10 + s);
        for (uint32_t k = 0; k < 4; k++)
            words[s][k] = 0x11110000u * (k + 1) + s;
    }
    ins[0] = mk(BRR_OP_MUL, 0, BRR_INS_PAIR | BRR_INS_SNAPSHOT);
    dst(&ins[0], BRR_FILE_TEMP, 0, 0xF);
    ins[0].dst.out = 0;
    ins[0].pred.cond = 4;
    ins[0].nsrc = 2;
    ins[0].src[0] = sr(BRR_FILE_INPUT, 3, 0xE4);
    ins[0].src[1] = sr(BRR_FILE_CONST, 12, 0x55);
    ins[0].src[1].mods = BRR_SRC_INDEXED;
    ins[1] = mk(BRR_OP_RCP, 0, BRR_INS_SCALAR);
    dst(&ins[1], BRR_FILE_TEMP, 2, 0xF);
    ins[1].nsrc = 1;
    ins[1].src[0] = sr(BRR_FILE_TEMP, 4, 0x00);
    ins[1].src[0].mods = BRR_SRC_NEG | BRR_SRC_ABS;
    ins[2] = mk(BRR_OP_DP4, 1, 0);
    dst(&ins[2], BRR_FILE_NONE, 0, 0x1);
    ins[2].dst.out = 1;
    ins[2].nsrc = 2;
    ins[2].src[0] = sr(BRR_FILE_TEMP, 0, 0xE4);
    ins[2].src[1] = sr(BRR_FILE_CONST, 5, 0xE4);
    ins[3] = mk(BRR_OP_JUMP, 1, BRR_INS_SCALAR);
    ins[3].pred = (brr_pred){.cond = 2, .swz = 0x00, .cc = 1};
    ins[3].target = 6;
    ins[4] = mk(BRR_OP_TEX, 2, 0);
    dst(&ins[4], BRR_FILE_TEMP, 0, 0xF);
    ins[4].nsrc = 2;
    ins[4].tex_kind = BRR_TEX_LOD;
    ins[4].src[0] = sr(BRR_FILE_TEMP, 2, 0xE4);
    ins[4].src[1] = sr(BRR_FILE_ZERO, 0, 0x00);
    ins[5] = mk(BRR_OP_CALL, 2, BRR_INS_SCALAR);
    ins[5].target = 9;
    ins[6] = mk(BRR_OP_ADD, 3, BRR_INS_LABEL);
    dst(&ins[6], BRR_FILE_TEMP, 3, 0x3);
    ins[6].nsrc = 2;
    ins[6].src[0] = sr(BRR_FILE_TEMP, 0, 0xE4);
    ins[6].src[1] = sr(BRR_FILE_ZERO, 470, 0xE4);
    ins[7] = mk(BRR_OP_MOV, 3, BRR_INS_SCALAR);
    dst(&ins[7], BRR_FILE_NONE, 0, 0x1);
    ins[7].dst.cc = 1;
    ins[7].nsrc = 1;
    ins[7].src[0] = sr(BRR_FILE_TEMP, 1, 0x00);
    ins[8] = mk(BRR_OP_END, 3, 0);
    ins[9] = mk(BRR_OP_ARL, 4, BRR_INS_LABEL);
    dst(&ins[9], BRR_FILE_ADDR, 1, 0x1);
    ins[9].nsrc = 1;
    ins[9].src[0] = sr(BRR_FILE_TEMP, 1, 0x00);
    ins[10] = mk(BRR_OP_RET, 4, BRR_INS_SCALAR);

    brr_prog p = {.stage = BRR_VERTEX, .start = 10, .nslots = 5, .nins = 11, .ins = ins, .words = words,
                  .slot_of = slot_of, .id = 0x0123456789abcdefull};
    p.flags = BRR_PF_FLOW | BRR_PF_GOTO | BRR_PF_ADDR | BRR_PF_CC | BRR_PF_CONST_INDEXED;
    p.ambiguous = BRR_AMB(vp_snapshot) | BRR_AMB(vp_txl_lod_w);
    p.inputs = 1u << 0 | 1u << 3;
    p.out_lanes[0] = 0xF;
    p.out_lanes[1] = 0x1;
    p.tex_units = 1;
    p.tex_kinds[0] = 1u << BRR_TEX_LOD;
    p.vp_consts[0] = 0xFull | 1ull << 5 | 1ull << 63;
    p.vp_consts[1] = 1;
    p.vp_consts[467 >> 6] |= 1ull << (467 & 63);

    check_text(&p, BRR_TEXT_ASM,
               "vp start 10 slots 5 ins 11 id 0123456789abcdef\n"
               "flags FLOW|GOTO|ADDR|CC|CONST_INDEXED\n"
               "ambiguous vp_snapshot|vp_txl_lod_w\n"
               "in v[0] v[3]\n"
               "out o[0].xyzw o[1].x\n"
               "tex 0:lod\n"
               "const c[0-3] c[5] c[63-64] c[467]\n"
               "   0  10   vec | MUL R0.xyzw+o[0] (GT.xyzw), v[3].xyzw, c[A0.x+12].yyyy"
               "  ; 11110000 22220000 33330000 44440000\n"
               "   1  10   sca RCP R2.xyzw, -|R4.xxxx|  ; 11110000 22220000 33330000 44440000\n"
               "   2  11   vec DP4 o[1].x, R0.xyzw, c[5].xyzw  ; 11110001 22220001 33330001 44440001\n"
               "   3  11   JUMP (EQ1.xxxx) -> @6  ; 11110001 22220001 33330001 44440001\n"
               "   4  12   vec TEX R0.xyzw, R2.xyzw, vtex[0] lod zero  ; 11110002 22220002 33330002 44440002\n"
               "   5  12   CALL -> @9  ; 11110002 22220002 33330002 44440002\n"
               "   6 @13   vec ADD R3.xy, R0.xyzw, zero(c[470]).xyzw  ; 11110003 22220003 33330003 44440003\n"
               "   7  13   sca MOVC0 -, R1.xxxx  ; 11110003 22220003 33330003 44440003\n"
               "   8  13   END  ; 11110003 22220003 33330003 44440003\n"
               "   9 @14   vec ARL A1.x, R1.xxxx  ; 11110004 22220004 33330004 44440004\n"
               "  10  14   RET  ; 11110004 22220004 33330004 44440004\n",
               "vertex");

    /* One slot with a texture fetch and a branch-bit jump, as raw fields and IR overlays. */
    uint32_t w1[1][4] = {{0x80000001u, 0xF8000000u, 0x00000040u, 0x00000001u}};
    uint16_t s1[1] = {7};
    brr_ins i1[2] = {mk(BRR_OP_TEX, 0, 0), mk(BRR_OP_JUMP, 0, BRR_INS_SCALAR)};
    i1[0].tex_unit = 2;
    i1[1].branch_bit = 3;
    i1[1].branch_if = 1;
    i1[1].target = 0;
    brr_prog f = {.stage = BRR_VERTEX, .start = 7, .nslots = 1, .nins = 2, .ins = i1, .words = w1, .slot_of = s1};
    check_text(&f, BRR_TEXT_FIELDS,
               "7: aswz=0x1 ccswz=0x0 cond=0x0 ctest=0x0 d0b14=0x0 vtmp=0x0 abs0=0x0 abs1=0x0 d0b23=0x0 asel=0x0"
               " ccsel=0x0 sat=0x0 iin=0x0 d0b28=0x0 d0b29=0x0 vres=0x0 d0b31=0x1 s0h=0x0 input=0x0 cidx=0x0 vop=0x0"
               " sop=0x1f s2h=0x0 s1=0x1 s0l=0x0 end=0x1 cin=0x0 dst=0x0 stmp=0x0 vmask=0x0 smask=0x0 s2l=0x0"
               " =txu=2 =tgt=@0 =bbit=3 =bif=1\n",
               "vertex fields");
    char line[256];
    brr_prog_text(&f, BRR_TEXT_ASM, line, sizeof line);
    CHECK(strstr(line, "   1  7    JUMP bit3==1 -> @0  ; 80000001 f8000000 00000040 00000001\n") != NULL,
          "a branch-bit jump prints its bit:\n%s", line);
}

static void test_text_fragment(void)
{
    uint32_t words[12][4];
    uint8_t is_data[12] = {0};
    uint32_t offs[2] = {0x20, 0xb0};
    for (uint32_t s = 0; s < 12; s++)
        for (uint32_t k = 0; k < 4; k++)
            words[s][k] = 0xA0000000u + 0x10000000u * k + s;
    is_data[2] = is_data[11] = 1;
    const uint32_t c2[4] = {0x3f000000u, 0x3e800000u, 0x3f800000u, 0};
    const uint32_t c11[4] = {0x7fc00000u, 0x7f800000u, 0xff800000u, 0x3fc00000u};
    memcpy(words[2], c2, sizeof c2);
    memcpy(words[11], c11, sizeof c11);

    brr_ins ins[13];
    ins[0] = mk(BRR_OP_TEX, 0, 0);
    dst(&ins[0], BRR_FILE_TEMP, 0, 0xF);
    ins[0].nsrc = 1;
    ins[0].src[0] = sr(BRR_FILE_INPUT, 4, 0xE4);
    ins[0].src[0].mods = BRR_SRC_PERSP;
    ins[0].tex_unit = 3;
    ins[0].tex_kind = BRR_TEX_PROJ;
    ins[0].tex_bx2 = 1;
    ins[1] = mk(BRR_OP_MAD, 1, 0);
    dst(&ins[1], BRR_FILE_TEMP, 1, 0xF);
    ins[1].dst.sat = 1;
    ins[1].dst.scale = 1;
    ins[1].nsrc = 3;
    ins[1].src[0] = sr(BRR_FILE_TEMP, 0, 0xE4);
    ins[1].src[1] = sr(BRR_FILE_CONST, 0, 0xFF);
    ins[1].src[2] = sr(BRR_FILE_INPUT, 1, 0xE4);
    ins[1].src[2].mods = BRR_SRC_NEG | BRR_SRC_ABS;
    ins[1].src[2].prec = 1;
    ins[2] = mk(BRR_OP_IF, 3, 0);
    ins[2].pred.cond = 5;
    ins[2].pred.swz = 0x00;
    ins[2].target = 4;
    ins[2].end = 7;
    ins[3] = mk(BRR_OP_MOV, 4, 0);
    dst(&ins[3], BRR_FILE_HALF, 4, 0x3);
    ins[3].dst.prec = 1;
    ins[3].nsrc = 1;
    ins[3].src[0] = sr(BRR_FILE_TEMP, 1, 0xE4);
    ins[4] = mk(BRR_OP_ELSE, 5, 0);
    ins[4].target = 6;
    ins[5] = mk(BRR_OP_MUL, 5, 0);
    dst(&ins[5], BRR_FILE_TEMP, 2, 0xF);
    ins[5].dst.prec = 2;
    ins[5].dst.scale = 5;
    ins[5].dst.cc = 2;
    ins[5].pred = (brr_pred){.cond = 1, .swz = 0xE4, .cc = 1};
    ins[5].nsrc = 2;
    ins[5].src[0] = sr(BRR_FILE_TEMP, 1, 0xE4);
    ins[5].src[1] = sr(BRR_FILE_INPUT, 5, 0xE4);
    ins[5].src[1].mods = BRR_SRC_INDEXED;
    ins[5].src[1].disp = 0x7fc;
    ins[6] = mk(BRR_OP_ENDIF, 6, 0);
    ins[7] = mk(BRR_OP_LOOP, 6, 0);
    ins[7].count = 8;
    ins[7].incr = 1;
    ins[7].target = 10;
    ins[7].end = 11;
    ins[8] = mk(BRR_OP_BRK, 7, 0);
    ins[8].pred.cond = 2;
    ins[8].pred.swz = 0x00;
    ins[8].target = 10;
    ins[9] = mk(BRR_OP_TEX, 8, 0);
    dst(&ins[9], BRR_FILE_TEMP, 3, 0xF);
    ins[9].nsrc = 2;
    ins[9].tex_kind = BRR_TEX_LOD;
    ins[9].src[0] = sr(BRR_FILE_TEMP, 1, 0xE4);
    ins[9].src[1] = sr(BRR_FILE_TEMP, 2, 0x00);
    ins[10] = mk(BRR_OP_ENDLOOP, 9, 0);
    ins[10].target = 7;
    ins[11] = mk(BRR_OP_KIL, 9, 0);
    ins[11].pred.cond = 4;
    ins[11].pred.swz = 0x00;
    ins[12] = mk(BRR_OP_MOV, 10, 0);
    dst(&ins[12], BRR_FILE_TEMP, 0, 0xF);
    ins[12].nsrc = 1;
    ins[12].src[0] = sr(BRR_FILE_CONST, 1, 0xE4);

    brr_prog p = {.stage = BRR_FRAGMENT, .nslots = 12, .size = 192, .nins = 13, .ins = ins, .words = words,
                  .is_data = is_data, .nconst = 2, .const_offset = offs, .id = 0xfedcba9876543210ull};
    p.flags = BRR_PF_FLOW | BRR_PF_KIL | BRR_PF_LOOP_INDEX | BRR_PF_CC;
    p.ambiguous = BRR_AMB(fp_data_slot) | BRR_AMB(fp_lod_src1);
    p.slot_rules = 1u << BRR_SLOT_READ | 1u << BRR_SLOT_TYPE2_ANY;
    p.inputs = 1u << 1 | 1u << 4 | 1u << 5;
    p.input_persp = 1u << 4;
    p.tex_units = 1u << 0 | 1u << 3;
    p.tex_kinds[0] = 1u << BRR_TEX_LOD;
    p.tex_kinds[3] = 1u << BRR_TEX_PLAIN | 1u << BRR_TEX_PROJ;

    check_text(&p, BRR_TEXT_ASM,
               "fp slots 12 size 192 ins 13 id fedcba9876543210\n"
               "flags FLOW|KIL|LOOP_INDEX|CC\n"
               "ambiguous fp_data_slot|fp_lod_src1\n"
               "slot rules READ|TYPE2_ANY\n"
               "in f[COL0] f[TEX0] f[TEX1] persp f[TEX0]\n"
               "tex 0:lod 3:plain|proj\n"
               "const k0@0x0020 k1@0x00b0\n"
               "   0  0    TEX R0.xyzw, g[TEX0].xyzw, tex[3] proj bx2  ; a0000000 b0000000 c0000000 d0000000\n"
               "   1  1    MADR_SAT x2 R1.xyzw, R0.xyzw, k0.wwww, -|f[COL0].xyzw|:p1"
               "  ; a0000001 b0000001 c0000001 d0000001\n"
               "     data 2  (0.5, 0.25, 1, 0)  ; 3f000000 3e800000 3f800000 00000000\n"
               "   2  3    IF (NE.xxxx) -> @4  ; a0000003 b0000003 c0000003 d0000003\n"
               "   3  4    MOVH H4.xy, R1.xyzw  ; a0000004 b0000004 c0000004 d0000004\n"
               "   4  -    ELSE -> @6  ; -\n"
               "   5  5    MULXC1 /2 R2.xyzw (LT1.xyzw), R1.xyzw, f[TEX1+aL+0x7fc].xyzw"
               "  ; a0000005 b0000005 c0000005 d0000005\n"
               "   6  -    ENDIF  ; -\n"
               "   7  6    LOOP 8,0,+1 -> @10  ; a0000006 b0000006 c0000006 d0000006\n"
               "   8  7    BRK (EQ.xxxx) -> @10  ; a0000007 b0000007 c0000007 d0000007\n"
               "   9  8    TEX R3.xyzw, R1.xyzw, tex[0] lod R2.xxxx  ; a0000008 b0000008 c0000008 d0000008\n"
               "  10  -    ENDLOOP -> @7  ; -\n"
               "  11  9    KIL (GT.xxxx)  ; a0000009 b0000009 c0000009 d0000009\n"
               "  12  10   MOVR R0.xyzw, k1.xyzw  ; a000000a b000000a c000000a d000000a\n"
               "     data 11  (nan:7fc00000, inf:7f800000, inf:ff800000, 1.5)  ; 7fc00000 7f800000 ff800000 3fc00000\n",
               "fragment");

    /* A LOOP slot, its data slot and an IF slot with unknown targets, as raw fields and IR overlays. */
    uint32_t w3[3][4] = {{0x00000001u, 0x80000000u, 0x80000000u, 0x0003FFFFu},
                         {0x3f000000u, 0, 0, 0x80000000u},
                         {0, 0x001C0000u, 0, 0}};
    uint8_t d3[3] = {0, 1, 0};
    brr_ins i3[2] = {mk(BRR_OP_LOOP, 0, 0), mk(BRR_OP_IF, 2, 0)};
    i3[0].count = 3;
    i3[0].init = 2;
    i3[0].incr = -1;
    i3[0].target = 1;
    i3[0].end = 2;
    brr_prog f = {.stage = BRR_FRAGMENT, .nslots = 3, .size = 48, .nins = 2, .ins = i3, .words = w3, .is_data = d3};
    check_text(&f, BRR_TEXT_FIELDS,
               "0: end=0x1 dreg=0x0 dhalf=0x0 setcc=0x0 mask=0x0 input=0x0 tex=0x0 bx2=0x0 prec=0x0 op=0x0 nodst=0x0"
               " sat=0x0 s0=0x0 cond=0x0 ccswz=0x0 abs0=0x0 w1b30=0x0 w1b31=0x1 s1=0x0 w2b18=0x0 p0=0x0 p1=0x0 p2=0x0"
               " scale=0x0 ophi=0x1 s2=0x3ffff w3b18=0x0 disp=0x0 iin=0x0 persp=0x0 =fend=@2 =count=3 =init=2"
               " =incr=-1\n"
               "1: data c0=0x3f000000 c1=0x0 c2=0x0 c3=0x80000000\n"
               "2: end=0x0 dreg=0x0 dhalf=0x0 setcc=0x0 mask=0x0 input=0x0 tex=0x0 bx2=0x0 prec=0x0 op=0x0 nodst=0x0"
               " sat=0x0 s0=0x0 cond=0x7 ccswz=0x0 abs0=0x0 w1b30=0x0 w1b31=0x0 s1=0x0 w2b18=0x0 p0=0x0 p1=0x0 p2=0x0"
               " scale=0x0 ophi=0x0 s2=0x0 w3b18=0x0 disp=0x0 iin=0x0 persp=0x0 =else=? =fend=?\n",
               "fragment fields");

    /* An empty program still prints its header; a NULL program prints nothing. */
    brr_prog e = {.stage = BRR_FRAGMENT};
    check_text(&e, BRR_TEXT_ASM,
               "fp slots 0 size 0 ins 0 id 0000000000000000\nflags -\nambiguous -\nslot rules -\nin -\ntex -\n"
               "const -\n",
               "empty");
    char c = 'x';
    CHECK(brr_prog_text(NULL, BRR_TEXT_ASM, &c, 1) == 0 && c == '\0', "a NULL program gives empty text");
}

/* The parts together: programs from instruction words, through a decoder, the disassembler and the identity hash. */

/* Sets the field called `name` of one slot, through the partition brr_prog_fields gives. */
static void setf(uint32_t w[4], int stage, const char* name, uint32_t v)
{
    uint32_t n;
    const brr_field* f = brr_prog_fields(stage, &n);
    for (uint32_t k = 0; k < n; k++)
        if (!strcmp(f[k].name, name)) {
            const uint32_t m = (0xFFFFFFFFu >> (32 - f[k].width)) << f[k].shift;
            w[f[k].word] = (w[f[k].word] & ~m) | (v << f[k].shift & m);
            return;
        }
    CHECK(0, "no field %s", name);
}

/* FIELDS text back to words: every base field of an instruction line once, or c0-c3 of a data line; '=' overlays
 * are skipped. Returns the lines read, or -1 on anything else. */
static int parse_fields(const char* s, int stage, uint32_t (*w)[4], uint32_t* slot, int max)
{
    uint32_t nf;
    const brr_field* f = brr_prog_fields(stage, &nf);
    int n = 0;
    while (*s) {
        char* e;
        if (n == max)
            return -1;
        slot[n] = (uint32_t)strtoul(s, &e, 10);
        if (e == s || *e != ':')
            return -1;
        s = e + 1;
        memset(w[n], 0, sizeof w[n]);
        uint32_t got = 0, want = nf;
        while (*s == ' ') {
            const size_t len = strcspn(++s, " \n");
            const char* eq = memchr(s, '=', len);
            if (len == 4 && !memcmp(s, "data", 4))
                want = 4;
            else if (*s != '=') {
                if (!eq || eq == s)
                    return -1;
                const uint32_t v = (uint32_t)strtoul(eq + 1, &e, 16);
                const size_t nlen = (size_t)(eq - s);
                if (e != s + len)
                    return -1;
                if (want == 4 && nlen == 2 && s[0] == 'c' && s[1] >= '0' && s[1] <= '3')
                    w[n][s[1] - '0'] = v;
                else {
                    uint32_t k = 0;
                    while (k < nf && (strlen(f[k].name) != nlen || memcmp(f[k].name, s, nlen)))
                        k++;
                    if (k == nf)
                        return -1;
                    setf(w[n], stage, f[k].name, v);
                }
                got++;
            }
            s += len;
        }
        if (*s++ != '\n' || got != want)
            return -1;
        n++;
    }
    return n;
}

static void put_slot(uint32_t* store, uint32_t s, const uint32_t w[4])
{
    memcpy(&store[4 * s], w, 16);
}

/* An FP slot in guest memory form: each word as two big-endian halves, low half first. */
static void fp_put(uint8_t* b, const uint32_t w[4])
{
    for (int k = 0; k < 4; k++, b += 4) {
        b[0] = (uint8_t)(w[k] >> 8);
        b[1] = (uint8_t)w[k];
        b[2] = (uint8_t)(w[k] >> 24);
        b[3] = (uint8_t)(w[k] >> 16);
    }
}

static const uint32_t k_rcp[4] = {0x001f9c6c, 0x1000000d, 0x8486c343, 0x623e0004}; /* real RSX, RPCS3 #19778 */
static const uint32_t k_nop_end[4] = {0, 0, 0, 1};
static const uint32_t k_movr_k0[4] = {0x01001E01, 0x1C9DC802, 0, 0}; /* MOVR R0, k0 with END */
static const uint32_t k_half[4] = {0x3F000000, 0x3E800000, 0x3F800000, 0}; /* (0.5, 0.25, 1, 0) */

/* An unconditional BRI to store slot t: D0.23 is target bit 9, D2 0-5 bits 3-8, D3 29-31 bits 0-2. */
static void vp_bri(uint32_t w[4], uint32_t t)
{
    memset(w, 0, 16);
    setf(w, BRR_VERTEX, "sop", 9);
    setf(w, BRR_VERTEX, "cond", BRR_COND_TR);
    setf(w, BRR_VERTEX, "ccswz", 0x1B);
    setf(w, BRR_VERTEX, "d0b23", t >> 9);
    setf(w, BRR_VERTEX, "s2h", t >> 3 & 0x3F);
    setf(w, BRR_VERTEX, "s2l", (t & 7) << 8);
}

/* The last `n` lines of text, from the start of the first of them. */
static const char* last_lines(const char* text, int n)
{
    const char* p = text + strlen(text);
    if (p > text && p[-1] == '\n')
        p--;
    while (p > text && n)
        if (*--p == '\n' && !--n)
            return p + 1;
    return text;
}

static int same_canon(const brr_prog* a, const brr_prog* b)
{
    return a->id == b->id && a->ncanon == b->ncanon && !memcmp(a->canon, b->canon, a->ncanon * sizeof *a->canon);
}

static void test_cross_text(void)
{
    static uint32_t store[BRR_VP_SLOTS * 4];
    static char buf[8192];
    brr_prog p;
    put_slot(store, 0, k_rcp);
    put_slot(store, 1, k_nop_end);
    CHECK(brr_vp_decode(&p, store, 0, &brr_policy_default) == BRR_DECODE_OK, "the RCP program decodes");
    brr_prog_text(&p, BRR_TEXT_ASM, buf, sizeof buf);
    CHECK(!strcmp(last_lines(buf, 2),
                  "   0  0    sca RCP R0.xyzw+o[1], R4.xxxx  ; 001f9c6c 1000000d 8486c343 623e0004\n"
                  "   1  1    END  ; 00000000 00000000 00000000 00000001\n"),
          "the RCP program reads:\n%s", buf);
    cap_sweep(&p, BRR_TEXT_ASM, "decoded VP asm");
    cap_sweep(&p, BRR_TEXT_FIELDS, "decoded VP fields");
    brr_prog_free(&p);

    uint8_t m[32];
    fp_put(m, k_movr_k0);
    fp_put(m + 16, k_half);
    CHECK(brr_fp_decode(&p, m, sizeof m, &brr_policy_default) == BRR_DECODE_OK, "the MOVR program decodes");
    brr_prog_text(&p, BRR_TEXT_ASM, buf, sizeof buf);
    CHECK(!strcmp(last_lines(buf, 2), "   0  0    MOVR R0.xyzw, k0.xyzw  ; 01001e01 1c9dc802 00000000 00000000\n"
                                      "     data 1  (0.5, 0.25, 1, 0)  ; 3f000000 3e800000 3f800000 00000000\n"),
          "the MOVR program reads:\n%s", buf);
    cap_sweep(&p, BRR_TEXT_ASM, "decoded FP asm");
    cap_sweep(&p, BRR_TEXT_FIELDS, "decoded FP fields");
    brr_prog_free(&p);
}

/* Random slots through a decoder, FIELDS text and the parser give back the words they started as. */
static void test_cross_fields(void)
{
    static uint32_t store[BRR_VP_SLOTS * 4];
    static uint32_t w[BRR_VP_SLOTS][4], slot[BRR_VP_SLOTS];
    static char buf[1 << 18];
    uint32_t ok[2] = {0, 0};
    for (int i = 0; i < 1000; i++) {
        brr_prog p;
        uint32_t r[2][4];
        for (int k = 0; k < 8; k++)
            r[k / 4][k % 4] = test_rand();
        if (i & 1) {
            setf(r[0], BRR_FRAGMENT, "end", 1);
            uint8_t m[32];
            fp_put(m, r[0]);
            fp_put(m + 16, r[1]);
            if (brr_fp_decode(&p, m, sizeof m, &brr_policy_default) != BRR_DECODE_OK)
                continue;
        } else {
            memset(store, 0, sizeof store);
            setf(r[0], BRR_VERTEX, "end", i % 4 != 0);
            put_slot(store, 0, r[0]);
            put_slot(store, 1, k_nop_end); /* reached when slot 0 has no END, as are its branch targets */
            if (brr_vp_decode(&p, store, 0, &brr_policy_default) != BRR_DECODE_OK)
                continue;
        }
        const int stage = p.stage;
        const size_t len = brr_prog_text(&p, BRR_TEXT_FIELDS, buf, sizeof buf);
        const int n = len < sizeof buf ? parse_fields(buf, stage, w, slot, BRR_VP_SLOTS) : -1;
        int bad = n != (int)p.nslots;
        for (int k = 0; !bad && k < n; k++)
            bad = stage == BRR_VERTEX ? memcmp(w[k], &store[4 * slot[k]], 16) != 0
                                      : slot[k] != (uint32_t)k || memcmp(w[k], r[k], 16) != 0;
        CHECK(!bad, "%s slot %08x %08x %08x %08x: FIELDS gives other words:\n%s", stage == BRR_VERTEX ? "VP" : "FP",
              r[0][0], r[0][1], r[0][2], r[0][3], buf);
        ok[stage == BRR_FRAGMENT]++;
        if (i < 40)
            cap_sweep(&p, i & 2 ? BRR_TEXT_FIELDS : BRR_TEXT_ASM, "random decoded program");
        brr_prog_free(&p);
    }
    CHECK(ok[0] > 200 && ok[1] > 200, "%u VP and %u FP random slots decode", ok[0], ok[1]);
}

static void test_cross_identity(void)
{
    static uint32_t store[BRR_VP_SLOTS * 4];
    brr_prog a, b;

    /* VP: RCP, a jump over a slot, then END, at slot 0 and at slot 300 */
    brr_prog v[5];
    for (int k = 0; k < 2; k++) {
        const uint32_t base = k ? 300 : 0;
        uint32_t w[4];
        memset(store, 0, sizeof store);
        put_slot(store, base, k_rcp);
        vp_bri(w, base + 3);
        put_slot(store, base + 1, w);
        put_slot(store, base + 3, k_nop_end);
        CHECK(brr_vp_decode(&v[k], store, base, &brr_policy_default) == BRR_DECODE_OK && v[k].nslots == 3,
              "the jump program at slot %u decodes", base);
    }
    CHECK(same_canon(&v[0], &v[1]), "slot 0 and slot 300 with the target moved give one id");
    CHECK(brr_vp_decode(&v[2], store, 301, &brr_policy_default) == BRR_DECODE_OK && v[2].id != v[1].id,
          "another start into the same code gives another id");
    CHECK(brr_vp_decode(&v[3], store, 300, &brr_policy_default) == BRR_DECODE_OK && same_canon(&v[3], &v[1]),
          "decoding twice gives the same canon");
    put_slot(store, 302, k_rcp);
    CHECK(brr_vp_decode(&v[4], store, 300, &brr_policy_default) == BRR_DECODE_OK && same_canon(&v[4], &v[1]),
          "a change to the slot jumped over keeps the id");
    for (int k = 0; k < 5; k++)
        brr_prog_free(&v[k]);

    /* FP: MOVR R0, k0 with its constant, then bytes that are not part of it */
    uint8_t m[64];
    memset(m, 0xA5, sizeof m);
    fp_put(m, k_movr_k0);
    fp_put(m + 16, k_half);
    CHECK(brr_fp_decode(&a, m, 32, &brr_policy_default) == BRR_DECODE_OK, "the MOVR program decodes");
    CHECK(brr_fp_decode(&b, m, sizeof m, &brr_policy_default) == BRR_DECODE_OK && same_canon(&a, &b),
          "bytes after END's data slot keep the id");
    brr_prog_free(&b);
    CHECK(brr_fp_decode(&b, m, 32, &brr_policy_default) == BRR_DECODE_OK && same_canon(&a, &b),
          "decoding twice gives the same canon");
    brr_prog_free(&b);
    const uint32_t other[4] = {0x40000000, 0, 0x3F800000, 0x7FC00000};
    fp_put(m + 16, other);
    CHECK(brr_fp_decode(&b, m, 32, &brr_policy_default) == BRR_DECODE_OK && same_canon(&a, &b) &&
              b.words[1][0] == 0x40000000,
          "another constant keeps the id and the canon");
    brr_prog_free(&b);
    int kept = 0, decoded = 0;
    for (uint32_t bit = 0; bit < 128; bit++) {
        uint32_t w[4];
        memcpy(w, k_movr_k0, sizeof w);
        w[bit / 32] ^= 1u << bit % 32;
        fp_put(m, w);
        if (brr_fp_decode(&b, m, sizeof m, &brr_policy_default) == BRR_DECODE_OK) {
            decoded++;
            kept += b.ncanon == a.ncanon && !memcmp(b.canon, a.canon, a.ncanon * sizeof *a.canon);
            brr_prog_free(&b);
        }
    }
    CHECK(!kept && decoded > 100, "%d of %d one-bit changes to the instruction keep the canon", kept, decoded);
    brr_prog_free(&a);
}

/* A cgcomp fixture's ASM text with the id hidden (test_cross_identity covers it), its ambiguity mask, and FIELDS text
 * that parses back to every slot's words. */
static void cg_check(const brr_prog* p, const char* name, const char* want, uint32_t ambiguous)
{
    static char buf[8192];
    static uint32_t w[16][4], slot[16];
    const size_t n = brr_prog_text(p, BRR_TEXT_ASM, buf, sizeof buf);
    char* id = strstr(buf, " id ");
    if (id && n < sizeof buf)
        memset(id + 4, 'x', 16);
    CHECK(!strcmp(buf, want), "%s text:\n%s\nwanted:\n%s", name, buf, want);
    CHECK(p->ambiguous == ambiguous, "%s: ambiguous %#x, wanted %#x", name, p->ambiguous, ambiguous);
    brr_prog_text(p, BRR_TEXT_FIELDS, buf, sizeof buf);
    const int k = parse_fields(buf, p->stage, w, slot, 16);
    int bad = k != (int)p->nslots;
    for (int i = 0; !bad && i < k; i++)
        bad = memcmp(w[i], p->words[i], 16) != 0;
    CHECK(!bad, "%s: FIELDS does not give back the words:\n%s", name, buf);
}

static void test_cgcomp(void)
{
    static uint32_t store[BRR_VP_SLOTS * 4];
    for (size_t i = 0; i < sizeof k_cg_vp / sizeof k_cg_vp[0]; i++) {
        const cg_vp* f = &k_cg_vp[i];
        brr_prog p;
        memset(store, 0, sizeof store);
        memcpy(store, f->words, f->nslots * 16);
        if (brr_vp_decode(&p, store, 0, &brr_policy_default) != BRR_DECODE_OK) {
            CHECK(0, "%s does not decode", f->name);
            continue;
        }
        cg_check(&p, f->name, f->text, f->ambiguous);
        brr_prog_free(&p);
    }
    for (size_t i = 0; i < sizeof k_cg_fp / sizeof k_cg_fp[0]; i++) {
        const cg_fp* f = &k_cg_fp[i];
        brr_prog p;
        if (brr_fp_decode(&p, f->bytes, f->size, &brr_policy_default) != BRR_DECODE_OK) {
            CHECK(0, "%s does not decode", f->name);
            continue;
        }
        cg_check(&p, f->name, f->text, f->ambiguous);
        int bad = p.nconst != f->nconst;
        for (uint32_t k = 0; !bad && k < f->nconst; k++)
            bad = p.const_offset[k] != f->con[k];
        for (uint32_t t = 0; !bad && t < f->ntable; t++) {
            uint32_t k = 0;
            while (k < p.nconst && p.const_offset[k] != f->table[t])
                k++;
            bad = k == p.nconst;
        }
        CHECK(!bad, "%s: %u constants, wanted %u, or an offset missing from cgcomp's table", f->name, p.nconst,
              f->nconst);
        brr_prog_free(&p);
    }
}

void test_common(void)
{
    test_policy_table();
    test_alloc();
    test_errors();
    test_text_vertex();
    test_text_fragment();
    test_cross_text();
    test_cross_fields();
    test_cross_identity();
    test_cgcomp();
}
