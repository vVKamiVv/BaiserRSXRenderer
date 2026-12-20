/* SPDX-License-Identifier: MPL-2.0 */
/* The fragment program decoder, against an encoder written from the bitfield declarations of RPCS3's
 * RSXFragmentProgram.h (facts, typed by hand), Mesa's IF words and hand-built programs. IR fields are checked
 * directly, not through the disassembler. */
#include "program_test.h"

#include <stdlib.h>
#include <string.h>

/* Widths in the declaration order of OPDEST, SRC0, SRC1 and SRC2 (RPCS3 RSXFragmentProgram.h), so every shift is
 * summed here rather than read from the decoder's table. A source operand (reg_type .. neg, 18 bits) is one key. */
static const struct { const char* key; uint8_t word, width; } k_enc[] = {
    {"end", 0, 1},   {"dreg", 0, 6},  {"dhalf", 0, 1}, {"setcc", 0, 1}, {"mask", 0, 4},  {"input", 0, 4},
    {"tex", 0, 4},   {"bx2", 0, 1},   {"prec", 0, 2},  {"op", 0, 6},    {"nodst", 0, 1}, {"sat", 0, 1},
    {"s0", 1, 18},   {"cond", 1, 3},  {"ccswz", 1, 8}, {"abs0", 1, 1},  {"w1b30", 1, 1}, {"w1b31", 1, 1},
    {"s1", 2, 18},   {"w2b18", 2, 1}, {"p0", 2, 3},    {"p1", 2, 3},    {"p2", 2, 3},    {"scale", 2, 3},
    {"ophi", 2, 1},  {"s2", 3, 18},   {"w3b18", 3, 1}, {"disp", 3, 11}, {"iin", 3, 1},   {"persp", 3, 1},
};
/* The flow views of SRC1 and SRC2 in the same header: else_offset, rep_count, init_counter, increment, end_offset. */
static const struct { const char* key; uint8_t word, shift, width; } k_enc_flow[] = {
    {"else", 2, 0, 31}, {"count", 2, 2, 8}, {"init", 2, 10, 8}, {"incr", 2, 19, 8}, {"fend", 3, 0, 32},
};
#define NENC (sizeof k_enc / sizeof k_enc[0])

static int enc_pos(const char* key, uint32_t* word, uint32_t* shift, uint32_t* width)
{
    uint32_t at[4] = {0};
    for (size_t i = 0; i < NENC; i++) {
        if (!strcmp(k_enc[i].key, key)) {
            *word = k_enc[i].word, *shift = at[k_enc[i].word], *width = k_enc[i].width;
            return 1;
        }
        at[k_enc[i].word] += k_enc[i].width;
    }
    for (size_t i = 0; i < sizeof k_enc_flow / sizeof k_enc_flow[0]; i++)
        if (!strcmp(k_enc_flow[i].key, key)) {
            *word = k_enc_flow[i].word, *shift = k_enc_flow[i].shift, *width = k_enc_flow[i].width;
            return 1;
        }
    return 0;
}

static void enc_fp(uint32_t w[4], const char* key, uint32_t v)
{
    uint32_t word = 0, shift = 0, width = 0;
    if (!enc_pos(key, &word, &shift, &width)) {
        CHECK(0, "unknown encoder key %s", key);
        return;
    }
    const uint32_t m = (width == 32 ? 0xFFFFFFFFu : (1u << width) - 1u) << shift;
    w[word] = (w[word] & ~m) | ((v << shift) & m);
}

/* The PS3 memory form: per word b0 = w >> 8, b1 = w, b2 = w >> 24, b3 = w >> 16. */
static void enc_fp_store(uint8_t b[16], const uint32_t w[4])
{
    for (int k = 0; k < 4; k++, b += 4)
        b[0] = (uint8_t)(w[k] >> 8), b[1] = (uint8_t)w[k], b[2] = (uint8_t)(w[k] >> 24), b[3] = (uint8_t)(w[k] >> 16);
}

static void load_words(const uint8_t* b, uint32_t w[4])
{
    for (int k = 0; k < 4; k++, b += 4)
        w[k] = (uint32_t)b[2] << 24 | (uint32_t)b[3] << 16 | (uint32_t)b[0] << 8 | b[1];
}

enum { T_TEMP, T_INPUT, T_CONST, T_BAD };
#define XYZW 0xE4u
static uint32_t swz(uint32_t x, uint32_t y, uint32_t z, uint32_t w)
{
    return x | y << 2 | z << 4 | w << 6;
}
/* SRC_Common in declaration order: reg_type 2, tmp_reg_index 6, fp16 1, swizzle_x..w 2 each, neg 1. */
static uint32_t opnd(uint32_t type, uint32_t index, uint32_t sw)
{
    return type | index << 2 | sw << 9;
}
static uint32_t R(uint32_t n)
{
    return opnd(T_TEMP, n, XYZW);
}

#define FPB_MAX 160
typedef struct fpb { uint32_t w[FPB_MAX][4]; uint32_t n; } fpb;

static uint32_t* slot(fpb* b)
{
    uint32_t* w = b->w[b->n++];
    memset(w, 0, 16);
    return w;
}

/* op R<d>.xyzw under TR.xyzw, with operand words s0-s2. */
static uint32_t* alu(fpb* b, uint32_t op, uint32_t d, uint32_t s0, uint32_t s1, uint32_t s2)
{
    uint32_t* w = slot(b);
    enc_fp(w, "op", op), enc_fp(w, "dreg", d), enc_fp(w, "mask", 0xF), enc_fp(w, "cond", 7);
    enc_fp(w, "ccswz", XYZW), enc_fp(w, "s0", s0), enc_fp(w, "s1", s1), enc_fp(w, "s2", s2);
    return w;
}
static uint32_t* mov(fpb* b, uint32_t d)
{
    return alu(b, 0x01, d, R(1), 0, 0);
}
static uint32_t* mov_end(fpb* b, uint32_t d)
{
    uint32_t* w = mov(b, d);
    enc_fp(w, "end", 1);
    return w;
}
static void cdata(fpb* b, uint32_t x, uint32_t y, uint32_t z, uint32_t w)
{
    uint32_t* s = slot(b);
    s[0] = x, s[1] = y, s[2] = z, s[3] = w;
}
/* Mesa's IF words (nvfx_fragprog.c): IFE with no destination and fp16, NE.xxxx, else and end as dword offsets. */
static uint32_t* fif(fpb* b, uint32_t els, uint32_t end)
{
    uint32_t* w = slot(b);
    w[0] = 0x42400000u, w[1] = 0x00140000u, w[2] = 0x80000000u | els * 4, w[3] = end * 4;
    return w;
}
/* A flow op 0x40 + n under TR.xyzw with no destination. */
static uint32_t* fflow(fpb* b, uint32_t op7)
{
    uint32_t* w = slot(b);
    enc_fp(w, "op", op7 & 0x3F), enc_fp(w, "ophi", 1), enc_fp(w, "nodst", 1), enc_fp(w, "cond", 7);
    enc_fp(w, "ccswz", XYZW);
    return w;
}
static uint32_t* floop(fpb* b, uint32_t op7, uint32_t count, uint32_t init, uint32_t incr, uint32_t end)
{
    uint32_t* w = fflow(b, op7);
    enc_fp(w, "count", count), enc_fp(w, "init", init), enc_fp(w, "incr", incr), enc_fp(w, "fend", end * 4);
    return w;
}

static int dec_len(brr_prog* p, const fpb* b, uint32_t len, const brr_policy* pol)
{
    uint8_t* m = malloc((size_t)b->n * 16 + 1);
    if (!m) return BRR_DECODE_NO_MEMORY;
    for (uint32_t i = 0; i < b->n; i++)
        enc_fp_store(m + 16 * i, b->w[i]);
    const int r = brr_fp_decode(p, m, len, pol ? pol : &brr_policy_default);
    free(m);
    return r;
}
static int dec(brr_prog* p, const fpb* b, const brr_policy* pol)
{
    return dec_len(p, b, b->n * 16, pol);
}

static int zeroed(const brr_prog* p)
{
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < sizeof *p; i++)
        if (b[i]) return 0;
    return 1;
}

static const brr_ins k_none = {0};
static const brr_ins* I(const brr_prog* p, uint32_t i)
{
    return i < p->nins ? &p->ins[i] : &k_none;
}
static uint32_t count_op(const brr_prog* p, uint32_t op)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < p->nins; i++)
        n += p->ins[i].op == op;
    return n;
}
static uint32_t find_op(const brr_prog* p, uint32_t op)
{
    for (uint32_t i = 0; i < p->nins; i++)
        if (p->ins[i].op == op) return i;
    return BRR_NONE;
}

static brr_policy pol_with(int field, uint16_t v)
{
    brr_policy q = brr_policy_default;
    ((uint16_t*)&q)[field] = v;
    return q;
}
#define FIELD(name) ((int)(offsetof(brr_policy, name) / sizeof(uint16_t)))
#define FP_AMB                                                                                              \
    (BRR_AMB(fp_data_slot) | BRR_AMB(fp_branch_base) | BRR_AMB(fp_cc_select) | BRR_AMB(fp_src_prec) |       \
     BRR_AMB(fp_mask0_all) | BRR_AMB(fp_lod_src1) | BRR_AMB(fp_any_lane) | BRR_AMB(fp_loop_signed))

static void test_fp_byte_order(void)
{
    /* NOP with END; W3 = 0x12345678 as stored: 56 78 12 34. */
    const uint8_t m[16] = {0x00, 0x01, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0x56, 0x78, 0x12, 0x34};
    brr_prog p;
    CHECK(brr_fp_decode(&p, m, 16, &brr_policy_default) == 0 && p.words[0][3] == 0x12345678u &&
              p.words[0][0] == 1 && p.nins == 0 && p.nslots == 1 && p.size == 16,
          "halfword order");
    brr_prog_free(&p);

    const uint32_t opdest[4] = {0x17069e00u, 0, 0, 0}; /* cgcomp's TEX OPDEST */
    uint8_t b[16];
    enc_fp_store(b, opdest);
    CHECK(b[0] == 0x9e && b[1] == 0x00 && b[2] == 0x17 && b[3] == 0x06, "cgcomp OPDEST stored as 9e 00 17 06");

    /* MOV R0, k0 with END, then k0 = (0.5, 0.25, 1, 0). */
    fpb f = {0};
    enc_fp(alu(&f, 0x01, 0, opnd(T_CONST, 0, XYZW), 0, 0), "end", 1);
    cdata(&f, 0x3F000000u, 0x3E800000u, 0x3F800000u, 0);
    uint8_t s[32];
    enc_fp_store(s, f.w[0]), enc_fp_store(s + 16, f.w[1]);
    CHECK(s[16] == 0x00 && s[17] == 0x00 && s[18] == 0x3f && s[19] == 0x00, "0.5 stored as 00 00 3f 00");
    CHECK(brr_fp_decode(&p, s, 32, &brr_policy_default) == 0, "constant program");
    int in_canon = 0;
    for (uint32_t i = 0; i < p.ncanon; i++)
        in_canon |= p.canon[i] == 0x3F000000u;
    CHECK(p.nconst == 1 && p.const_offset[0] == 16 && p.words[1][0] == 0x3F000000u && p.is_data[1] &&
              !p.is_data[0] && !in_canon && I(&p, 0)->src[0].file == BRR_FILE_CONST && I(&p, 0)->src[0].index == 0,
          "constant slot");
    brr_prog_free(&p);

    for (int n = 0; n < 200; n++) { /* enc_fp_store is the inverse of the decoder's load */
        uint32_t w[4] = {test_rand() | 1u, test_rand(), test_rand() & ~3u, test_rand() & ~3u}, got[4];
        w[1] &= ~3u, w[2] &= 0x7FFFFFFFu;
        enc_fp_store(b, w);
        load_words(b, got);
        CHECK(!memcmp(w, got, 16) && brr_fp_decode(&p, b, 16, &brr_policy_default) == 0 &&
                  !memcmp(p.words[0], w, 16),
              "store and load round trip");
        brr_prog_free(&p);
    }
}

static void test_fp_canon(void)
{
    fpb f = {0};
    enc_fp(alu(&f, 0x01, 0, opnd(T_CONST, 0, XYZW), 0, 0), "end", 1);
    cdata(&f, 0x3F000000u, 0, 0, 0);
    brr_prog a, b;
    CHECK(dec(&a, &f, NULL) == 0, "canon program");
    CHECK(a.ncanon == BRR_CANON_HEADER + 1 + 5 && a.canon[2] == 2 && a.canon[3] == 0 &&
              !memcmp(&a.canon[4], a.words[0], 16),
          "FP canon body: nslots, then slot and words of each instruction");
    f.w[1][0] = 0x40000000u;
    CHECK(dec(&b, &f, NULL) == 0 && b.id == a.id && !memcmp(a.canon, b.canon, a.ncanon * 4), "constant change");
    brr_prog_free(&b);
    f.n++; /* trailing bytes after END's data slot */
    memset(f.w[2], 0xA5, 16);
    CHECK(dec(&b, &f, NULL) == 0 && b.id == a.id && b.nslots == 2, "trailing bytes");
    brr_prog_free(&b);
    f.n--;
    f.w[0][1] ^= 1u << 20;
    CHECK(dec(&b, &f, NULL) == 0 && b.id != a.id, "an instruction bit changes the id");
    brr_prog_free(&b);
    f.w[0][1] ^= 1u << 20;
    const brr_policy q = pol_with(FIELD(fp_mask0_all), 1);
    CHECK(dec(&b, &f, &q) == 0 && b.id == a.id, "an IR-only policy keeps the id");
    brr_prog_free(&b);
    brr_prog_free(&a);

    /* The same bytes split another way give another id. */
    fpb g = {0};
    enc_fp(slot(&g), "s2", opnd(T_CONST, 0, 0)); /* NOP with an unread type-2 src2 */
    cdata(&g, 1, 0, 0, 0);
    mov_end(&g, 1);
    const brr_policy rd = pol_with(FIELD(fp_data_slot), BRR_SLOT_READ);
    CHECK(dec(&a, &g, NULL) == 0 && dec(&b, &g, &rd) == 0 && a.id != b.id, "slot rule changes the id");
    brr_prog_free(&a), brr_prog_free(&b);
}

static void test_fp_fields(void)
{
    brr_prog p;
    fpb f = {0};
    uint32_t* w = alu(&f, 0x01, 5, R(1), 0, 0);
    enc_fp(w, "dhalf", 1), enc_fp(w, "mask", 5), enc_fp(w, "prec", 2), enc_fp(w, "sat", 1), enc_fp(w, "scale", 3);
    enc_fp(w, "setcc", 1), enc_fp(w, "w1b30", 1), enc_fp(w, "end", 1);
    CHECK(dec(&p, &f, NULL) == 0, "destination");
    const brr_dst* d = &I(&p, 0)->dst;
    CHECK(I(&p, 0)->op == BRR_OP_MOV && I(&p, 0)->hwop == 1 && d->file == BRR_FILE_HALF && d->index == 5 &&
              d->mask == 5 && d->out == 0xFF && d->prec == 2 && d->sat == 1 && d->scale == 3 && d->cc == 2 &&
              p.halves == 1ull << 5 && p.temps == 1ull << 1 && (p.flags & BRR_PF_CC),
          "H5.xz fx12 sat x8, CC1 (mask x = W0.9)");
    brr_prog_free(&p);
    enc_fp(w, "w1b30", 0), enc_fp(w, "nodst", 1);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->dst.cc == 1 && I(&p, 0)->dst.file == BRR_FILE_NONE &&
              I(&p, 0)->dst.mask == 5 && p.halves == 0,
          "CC0 only, no register");
    brr_prog_free(&p);

    f.n = 0; /* predicate and abs */
    w = alu(&f, 0x04, 0, R(1) | 1u << 17, R(2), R(3));
    enc_fp(w, "cond", 4), enc_fp(w, "ccswz", 0x1B), enc_fp(w, "w1b31", 1), enc_fp(w, "abs0", 1);
    enc_fp(w, "w2b18", 1), enc_fp(w, "w3b18", 1), enc_fp(w, "p0", 1), enc_fp(w, "p1", 2), enc_fp(w, "p2", 3);
    enc_fp(w, "end", 1);
    CHECK(dec(&p, &f, NULL) == 0, "MAD");
    const brr_ins* in = I(&p, 0);
    CHECK(in->pred.cond == 4 && in->pred.swz == 0x1B && in->pred.cc == 1 && in->nsrc == 3, "GT1.wzyx");
    CHECK(in->src[0].mods == (BRR_SRC_ABS | BRR_SRC_NEG) && in->src[1].mods == BRR_SRC_ABS &&
              in->src[2].mods == BRR_SRC_ABS && in->src[0].index == 1 && in->src[2].index == 3,
          "abs at W1.29, W2.18, W3.18; neg");
    CHECK(in->src[0].prec == 1 && in->src[1].prec == 2 && in->src[2].prec == 3 && !(p.flags & BRR_PF_DOUBTFUL),
          "three source precision fields");
    brr_prog_free(&p);

    f.n = 0; /* inputs */
    w = alu(&f, 0x01, 0, opnd(T_INPUT, 0, XYZW), 0, 0);
    enc_fp(w, "input", 6), enc_fp(w, "persp", 1), enc_fp(w, "end", 1);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->src[0].file == BRR_FILE_INPUT && I(&p, 0)->src[0].index == 6 &&
              I(&p, 0)->src[0].mods == BRR_SRC_PERSP && p.inputs == 1u << 6 && p.input_persp == 1u << 6,
          "g[TEX2]");
    brr_prog_free(&p);
    enc_fp(w, "input", 1);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->src[0].mods == 0 && p.input_persp == 0 && p.inputs == 2,
          "persp applies to TEX0-9 only");
    brr_prog_free(&p);
    enc_fp(w, "input", 4), enc_fp(w, "persp", 0), enc_fp(w, "iin", 1), enc_fp(w, "disp", 0x7FC);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->src[0].mods == BRR_SRC_INDEXED && I(&p, 0)->src[0].disp == 0x7FC &&
              (p.flags & BRR_PF_LOOP_INDEX) && p.inputs == 0x7FFF,
          "indexed input with raw disp");
    brr_prog_free(&p);
    /* An indexed read is f[TEX0 + disp + aL] (RPCS3's FragmentProgramDecompiler): W0 INPUT plays no part, and W3.31
     * applies to it as to any texture coordinate. */
    for (uint32_t inp = 0; inp < 16; inp += 15) {
        enc_fp(w, "input", inp), enc_fp(w, "persp", 1), enc_fp(w, "disp", 0);
        CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->src[0].index == 4 &&
                  I(&p, 0)->src[0].mods == (BRR_SRC_INDEXED | BRR_SRC_PERSP) && !(p.flags & BRR_PF_INVALID) &&
                  (p.flags & BRR_PF_LOOP_INDEX) && p.input_persp == 0x3FF0,
              "indexed input with W0 INPUT %u", inp);
        brr_prog_free(&p);
    }
    enc_fp(w, "persp", 0);
    enc_fp(w, "iin", 0), enc_fp(w, "input", 15);
    CHECK(dec(&p, &f, NULL) == 0 && (p.flags & BRR_PF_INVALID) && p.inputs == 0, "f[15] is invalid");
    brr_prog_free(&p);
    for (uint32_t inp = 0; inp < 15; inp++) { /* W3.31 counts for TEX0-TEX9 (4-13) only */
        enc_fp(w, "input", inp), enc_fp(w, "persp", 1);
        const int tex = inp >= 4 && inp <= 13;
        CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->src[0].mods == (tex ? BRR_SRC_PERSP : 0) &&
                  p.input_persp == (tex ? 1u << inp : 0),
              "persp on input %u", inp);
        brr_prog_free(&p);
    }
    enc_fp(w, "persp", 0), enc_fp(w, "input", 15);
    enc_fp(w, "s0", opnd(T_BAD, 0, XYZW));
    CHECK(dec(&p, &f, NULL) == 0 && (p.flags & BRR_PF_INVALID) && I(&p, 0)->src[0].file == BRR_FILE_NONE,
          "read type 3 is invalid");
    brr_prog_free(&p);
    enc_fp(w, "s0", R(2)), enc_fp(w, "s1", opnd(T_BAD, 0, 0)), enc_fp(w, "s2", opnd(T_BAD, 0, 0));
    CHECK(dec(&p, &f, NULL) == 0 && !(p.flags & BRR_PF_INVALID) && I(&p, 0)->nsrc == 1 &&
              I(&p, 0)->src[1].file == BRR_FILE_NONE,
          "unread type 3 is ignored");
    brr_prog_free(&p);
    enc_fp(w, "s1", 0), enc_fp(w, "s2", 0), enc_fp(w, "s0", R(2) | 1u << 8);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->src[0].file == BRR_FILE_HALF && I(&p, 0)->src[0].index == 2 &&
              p.halves == 4,
          "H source");
    brr_prog_free(&p);

    /* texture ops */
    static const struct { uint32_t op; uint8_t kind, nsrc; } tex[] = {
        {0x17, BRR_TEX_PLAIN, 1}, {0x18, BRR_TEX_PROJ, 1},    {0x19, BRR_TEX_GRAD, 3},     {0x2F, BRR_TEX_LOD, 2},
        {0x31, BRR_TEX_BIAS, 2},  {0x33, BRR_TEX_BEM, 3}, {0x34, BRR_TEX_BEM_PROJ, 3},
    };
    for (size_t i = 0; i < sizeof tex / sizeof tex[0]; i++) {
        f.n = 0;
        w = alu(&f, tex[i].op, 0, opnd(T_INPUT, 0, XYZW), R(2), R(3));
        enc_fp(w, "input", 4), enc_fp(w, "tex", 9), enc_fp(w, "bx2", 1), enc_fp(w, "end", 1);
        CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->op == BRR_OP_TEX && I(&p, 0)->tex_kind == tex[i].kind &&
                  I(&p, 0)->tex_unit == 9 && I(&p, 0)->tex_bx2 == 1 && I(&p, 0)->nsrc == tex[i].nsrc &&
                  p.tex_units == 1u << 9 && p.tex_kinds[9] == 1u << tex[i].kind,
              "texture op 0x%02x", tex[i].op);
        CHECK(tex[i].kind != BRR_TEX_GRAD ||
                  (I(&p, 0)->src[1].index == 2 && I(&p, 0)->src[2].index == 3 && I(&p, 0)->src[2].swz == XYZW),
              "TXD gradients");
        brr_prog_free(&p);
    }

    /* replication */
    f.n = 0;
    enc_fp(alu(&f, 0x1A, 0, opnd(T_TEMP, 1, swz(1, 2, 3, 0)), 0, 0), "end", 1);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->op == BRR_OP_RCP && I(&p, 0)->src[0].swz == 0x55, "RCP R1.yzwx");
    brr_prog_free(&p);
    f.n = 0;
    enc_fp(alu(&f, 0x3A, 0, opnd(T_TEMP, 1, swz(1, 2, 3, 0)), opnd(T_TEMP, 2, swz(2, 3, 0, 0)), 0), "end", 1);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->op == BRR_OP_DIV && I(&p, 0)->src[0].swz == swz(1, 2, 3, 0) &&
              I(&p, 0)->src[1].swz == 0xAA,
          "DIV denominator R2.zzzz");
    brr_prog_free(&p);
    f.n = 0;
    enc_fp(alu(&f, 0x2E, 0, R(1), R(2), opnd(T_TEMP, 3, swz(3, 2, 1, 0))), "end", 1);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->op == BRR_OP_DP2A && I(&p, 0)->src[1].swz == XYZW &&
              I(&p, 0)->src[2].swz == 0xFF,
          "DP2A src2.x replicated");
    brr_prog_free(&p);

    /* flags and errors */
    static const struct { uint32_t op; uint16_t ir; uint32_t flag; } ops[] = {
        {0x12, BRR_OP_KIL, BRR_PF_KIL},     {0x15, BRR_OP_DDX, BRR_PF_DERIV},     {0x16, BRR_OP_DDY, BRR_PF_DERIV},
        {0x30, BRR_OP_UNKNOWN, BRR_PF_UNKNOWN}, {0x3F, BRR_OP_UNKNOWN, BRR_PF_UNKNOWN},
        {0x1F, BRR_OP_LRP, BRR_PF_DOUBTFUL}, {0x2B, BRR_OP_BEM, BRR_PF_DOUBTFUL}, {0x36, BRR_OP_REFL, BRR_PF_DOUBTFUL},
    };
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        f.n = 0;
        enc_fp(alu(&f, ops[i].op, 0, R(1), R(2), R(3)), "end", 1);
        CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->op == ops[i].ir && I(&p, 0)->hwop == ops[i].op &&
                  (p.flags & ops[i].flag),
              "op 0x%02x", ops[i].op);
        CHECK(ops[i].ir != BRR_OP_KIL || (I(&p, 0)->nsrc == 0 && I(&p, 0)->dst.mask == 0), "KIL reads nothing");
        brr_prog_free(&p);
    }
    f.n = 0;
    w = alu(&f, 0x01, 0, R(1), 0, 0);
    enc_fp(w, "scale", 4), enc_fp(w, "end", 1);
    CHECK(dec(&p, &f, NULL) == 0 && (p.flags & BRR_PF_DOUBTFUL), "scale 4 is doubtful");
    brr_prog_free(&p);
    enc_fp(w, "scale", 0), enc_fp(w, "p0", 5);
    CHECK(dec(&p, &f, NULL) == 0 && (p.flags & BRR_PF_DOUBTFUL) && I(&p, 0)->src[0].prec == 5,
          "source precision 5 is doubtful");
    brr_prog_free(&p);
    /* Exec bits 000 (FL) drop the instruction: no write, no CC, no kill (RPCS3's FragmentProgramDecompiler). */
    f.n = 0;
    w = mov_end(&f, 1);
    enc_fp(w, "cond", 0), enc_fp(w, "setcc", 1);
    CHECK(f.w[0][0] == 0x01001F03u && dec(&p, &f, NULL) == 0 && p.nins == 0 && p.temps == 0 && p.flags == 0,
          "MOVRC R1 (FL) is dropped");
    brr_prog_free(&p);
    enc_fp(w, "op", 0x12), enc_fp(w, "setcc", 0);
    CHECK(dec(&p, &f, NULL) == 0 && p.nins == 0 && p.flags == 0, "KIL (FL) is dropped");
    brr_prog_free(&p);
    f.n = 0; /* NOP, FENCT and FENCB give no IR */
    alu(&f, 0x3D, 0, R(1), 0, 0), alu(&f, 0x3E, 0, R(1), 0, 0);
    enc_fp(slot(&f), "end", 1);
    CHECK(dec(&p, &f, NULL) == 0 && p.nins == 0 && p.nslots == 3, "fences and NOP");
    brr_prog_free(&p);
}

/* Every ALU opcode, typed from the operand forms in Mesa's nvfx_shader.h, cgcomp's nvfx_shader.h and RPCS3's
 * FragmentProgramDecompiler, not from the decoder's table. reads/rep: bit s = source s; rep = lane x replicated
 * (RCP s0.x, DIV s1.x, DP2A s2.x). TXL/TXB read their LOD or bias from src1.x under the default fp_lod_src1. */
enum { E_DOUBT = 1, E_SKIP = 2, E_UNKNOWN = 4 };
static const struct { uint8_t op7; uint16_t ir; uint8_t kind, reads, rep, flags; } k_ops[] = {
    {0x00, BRR_OP_NOP, 0, 0, 0, E_SKIP},
    {0x01, BRR_OP_MOV, 0, 1, 0, 0},
    {0x02, BRR_OP_MUL, 0, 3, 0, 0},
    {0x03, BRR_OP_ADD, 0, 3, 0, 0},
    {0x04, BRR_OP_MAD, 0, 7, 0, 0},
    {0x05, BRR_OP_DP3, 0, 3, 0, 0},
    {0x06, BRR_OP_DP4, 0, 3, 0, 0},
    {0x07, BRR_OP_DST, 0, 3, 0, 0},
    {0x08, BRR_OP_MIN, 0, 3, 0, 0},
    {0x09, BRR_OP_MAX, 0, 3, 0, 0},
    {0x0A, BRR_OP_SLT, 0, 3, 0, 0},
    {0x0B, BRR_OP_SGE, 0, 3, 0, 0},
    {0x0C, BRR_OP_SLE, 0, 3, 0, 0},
    {0x0D, BRR_OP_SGT, 0, 3, 0, 0},
    {0x0E, BRR_OP_SNE, 0, 3, 0, 0},
    {0x0F, BRR_OP_SEQ, 0, 3, 0, 0},
    {0x10, BRR_OP_FRC, 0, 1, 0, 0},
    {0x11, BRR_OP_FLR, 0, 1, 0, 0},
    {0x12, BRR_OP_KIL, 0, 0, 0, 0},
    {0x13, BRR_OP_PK4, 0, 1, 0, 0},
    {0x14, BRR_OP_UP4, 0, 1, 1, 0},
    {0x15, BRR_OP_DDX, 0, 1, 0, 0},
    {0x16, BRR_OP_DDY, 0, 1, 0, 0},
    {0x17, BRR_OP_TEX, BRR_TEX_PLAIN, 1, 0, 0},
    {0x18, BRR_OP_TEX, BRR_TEX_PROJ, 1, 0, 0},
    {0x19, BRR_OP_TEX, BRR_TEX_GRAD, 7, 0, 0},
    {0x1A, BRR_OP_RCP, 0, 1, 1, 0},
    {0x1B, BRR_OP_RSQ, 0, 1, 1, 0},
    {0x1C, BRR_OP_EX2, 0, 1, 1, 0},
    {0x1D, BRR_OP_LG2, 0, 1, 1, 0},
    {0x1E, BRR_OP_LIT, 0, 1, 0, E_DOUBT},
    {0x1F, BRR_OP_LRP, 0, 7, 0, E_DOUBT},
    {0x20, BRR_OP_STR, 0, 0, 0, 0},
    {0x21, BRR_OP_SFL, 0, 0, 0, 0},
    {0x22, BRR_OP_COS, 0, 1, 1, 0},
    {0x23, BRR_OP_SIN, 0, 1, 1, 0},
    {0x24, BRR_OP_PK2, 0, 1, 0, 0},
    {0x25, BRR_OP_UP2, 0, 1, 1, 0},
    {0x26, BRR_OP_POW, 0, 3, 3, E_DOUBT},
    {0x27, BRR_OP_PKB, 0, 1, 0, 0},
    {0x28, BRR_OP_UPB, 0, 1, 1, 0},
    {0x29, BRR_OP_PK16, 0, 1, 0, 0},
    {0x2A, BRR_OP_UP16, 0, 1, 1, 0},
    {0x2B, BRR_OP_BEM, 0, 7, 0, E_DOUBT},
    {0x2C, BRR_OP_PKG, 0, 1, 0, 0},
    {0x2D, BRR_OP_UPG, 0, 1, 1, 0},
    {0x2E, BRR_OP_DP2A, 0, 7, 4, 0},
    {0x2F, BRR_OP_TEX, BRR_TEX_LOD, 3, 2, 0},
    {0x30, BRR_OP_UNKNOWN, 0, 0, 0, E_UNKNOWN},
    {0x31, BRR_OP_TEX, BRR_TEX_BIAS, 3, 2, 0},
    {0x32, BRR_OP_UNKNOWN, 0, 0, 0, E_UNKNOWN},
    {0x33, BRR_OP_TEX, BRR_TEX_BEM, 7, 0, E_DOUBT},
    {0x34, BRR_OP_TEX, BRR_TEX_BEM_PROJ, 7, 0, E_DOUBT},
    {0x35, BRR_OP_UNKNOWN, 0, 0, 0, E_UNKNOWN},
    {0x36, BRR_OP_REFL, 0, 3, 0, E_DOUBT},
    {0x37, BRR_OP_UNKNOWN, 0, 0, 0, E_UNKNOWN},
    {0x38, BRR_OP_DP2, 0, 3, 0, 0},
    {0x39, BRR_OP_NRM, 0, 1, 0, 0},
    {0x3A, BRR_OP_DIV, 0, 3, 2, 0},
    {0x3B, BRR_OP_DIVSQ, 0, 3, 2, 0},
    {0x3C, BRR_OP_LIF, 0, 1, 0, 0},
    {0x3D, BRR_OP_FENCT, 0, 0, 0, E_SKIP},
    {0x3E, BRR_OP_FENCB, 0, 0, 0, E_SKIP},
    {0x3F, BRR_OP_UNKNOWN, 0, 0, 0, E_UNKNOWN},
};

/* Each opcode on R1.yzwx, R2.zwxy, R3.wxyz: which op, which sources, which replicated, which flags. Flow opcodes
 * 0x40-0x45 are checked in test_fp_flow; 0x46-0x7F have no known meaning. */
static void test_fp_ops(void)
{
    CHECK(sizeof k_ops / sizeof k_ops[0] == 0x40, "one row per ALU opcode");
    const uint32_t sw[3] = {swz(1, 2, 3, 0), swz(2, 3, 0, 1), swz(3, 0, 1, 2)}, lane_x[3] = {0x55, 0xAA, 0xFF};
    for (uint32_t op7 = 0; op7 < 0x80; op7++) {
        if (op7 >= 0x40 && op7 <= 0x45) continue;
        const int known = op7 < 0x40;
        const uint16_t ir = known ? k_ops[op7].ir : BRR_OP_UNKNOWN;
        const uint8_t reads = known ? k_ops[op7].reads : 0, rep = known ? k_ops[op7].rep : 0;
        const uint8_t eflags = known ? k_ops[op7].flags : E_UNKNOWN;
        CHECK(!known || k_ops[op7].op7 == op7, "row 0x%02x in order", op7);
        fpb f = {0};
        uint32_t* w = alu(&f, op7 & 0x3F, 0, opnd(T_TEMP, 1, sw[0]), opnd(T_TEMP, 2, sw[1]), opnd(T_TEMP, 3, sw[2]));
        enc_fp(w, "ophi", op7 >> 6), enc_fp(w, "tex", 5), enc_fp(w, "end", 1);
        brr_prog p;
        CHECK(dec(&p, &f, NULL) == 0, "op 0x%02x decodes", op7);
        if (eflags & E_SKIP) {
            CHECK(p.nins == 0, "op 0x%02x gives no instruction", op7);
            brr_prog_free(&p);
            continue;
        }
        const brr_ins* in = I(&p, 0);
        const uint8_t nsrc = reads & 4 ? 3 : reads & 2 ? 2 : reads & 1 ? 1 : 0;
        CHECK(p.nins == 1 && in->op == ir && in->hwop == op7 && in->nsrc == nsrc, "op 0x%02x: op %u nsrc %u", op7,
              in->op, in->nsrc);
        for (int j = 0; j < 3; j++) {
            const brr_src* s = &in->src[j];
            if (!(reads >> j & 1)) {
                CHECK(s->file == BRR_FILE_NONE, "op 0x%02x src%d unread", op7, j);
                continue;
            }
            CHECK(s->file == BRR_FILE_TEMP && s->index == (uint16_t)(j + 1) &&
                      s->swz == (rep >> j & 1 ? lane_x[j] : sw[j]),
                  "op 0x%02x src%d R%u swz 0x%02x", op7, j, s->index, s->swz);
        }
        CHECK(in->op != BRR_OP_TEX || (in->tex_kind == k_ops[op7].kind && in->tex_unit == 5), "op 0x%02x texture",
              op7);
        const int nodst = in->op == BRR_OP_KIL || in->op == BRR_OP_UNKNOWN;
        CHECK(nodst ? !in->dst.mask && in->dst.file == BRR_FILE_NONE
                    : in->dst.mask == 0xF && in->dst.file == BRR_FILE_TEMP && in->dst.index == 0,
              "op 0x%02x destination", op7);
        CHECK(!(p.flags & BRR_PF_DOUBTFUL) == !(eflags & E_DOUBT) &&
                  !(p.flags & BRR_PF_UNKNOWN) == !(eflags & E_UNKNOWN),
              "op 0x%02x flags 0x%x", op7, p.flags);
        brr_prog_free(&p);
    }
}

static void fill(uint8_t* m, uint32_t n, const uint32_t w[4])
{
    for (uint32_t i = 0; i < n; i++)
        enc_fp_store(m + 16 * i, w);
}

static void test_fp_walk(void)
{
    brr_prog p;
    fpb f = {0};
    enc_fp(alu(&f, 0x01, 0, opnd(T_CONST, 0, XYZW), 0, 0), "end", 1);
    cdata(&f, 1, 2, 3, 4);
    CHECK(dec_len(&p, &f, 32, NULL) == 0 && p.nslots == 2 && p.size == 32, "END and its data slot inside size");
    brr_prog_free(&p);
    static const uint32_t short_len[] = {31, 24, 16, 15, 0};
    for (size_t i = 0; i < sizeof short_len / sizeof short_len[0]; i++) {
        CHECK(dec_len(&p, &f, short_len[i], NULL) == BRR_DECODE_NEED_MORE && zeroed(&p), "truncated at %u",
              short_len[i]);
    }
    f.n = 0;
    enc_fp(slot(&f), "end", 1);
    CHECK(dec(&p, &f, NULL) == 0 && p.nins == 0 && p.nslots == 1, "NOP+END is an empty program");
    brr_prog_free(&p);

    const uint32_t body[4] = {0x01001E00u, R(1) | 0x1C9C0000u, 0, 0}; /* MOV R0, R1 */
    uint32_t last[4] = {0x01001E01u, R(1) | 0x1C9C0000u, 0, 0};
    uint8_t* m = malloc(16385 * 16);
    if (!m) return;
    fill(m, 16385, body);
    CHECK(brr_fp_decode(&p, m, 16, &brr_policy_default) == BRR_DECODE_NEED_MORE, "len 16 with no END");
    CHECK(brr_fp_decode(&p, m, 8191 * 16, &brr_policy_default) == BRR_DECODE_NEED_MORE && zeroed(&p),
          "below the cap");
    CHECK(brr_fp_decode(&p, m, 8192 * 16, &brr_policy_default) == BRR_DECODE_TOO_LONG && zeroed(&p), "at the cap");
    CHECK(brr_fp_decode(&p, m, 16385 * 16, &brr_policy_default) == BRR_DECODE_TOO_LONG, "past the cap");
    enc_fp_store(m + 8191 * 16, last);
    CHECK(brr_fp_decode(&p, m, 8192 * 16, &brr_policy_default) == 0 && p.nslots == 8192 && p.nins == 8192,
          "exactly 8192 slots with END");
    brr_prog_free(&p);
    enc_fp_store(m + 8191 * 16, body);
    const brr_policy big = pol_with(FIELD(fp_max_slots), 60000);
    CHECK(brr_fp_decode(&p, m, 16385 * 16, &big) == BRR_DECODE_TOO_LONG, "fp_max_slots clamped to 16384");
    enc_fp_store(m + 16383 * 16, last);
    CHECK(brr_fp_decode(&p, m, 16385 * 16, &big) == 0 && p.nslots == 16384, "16384 slots under the clamp");
    brr_prog_free(&p);
    const brr_policy none = pol_with(FIELD(fp_max_slots), 0);
    CHECK(brr_fp_decode(&p, m + 16383 * 16, 16, &none) == 0 && p.nslots == 1, "fp_max_slots 0 is clamped to 1");
    brr_prog_free(&p);
    CHECK(brr_fp_decode(&p, m + 16382 * 16, 32, &none) == BRR_DECODE_TOO_LONG, "one slot cap");
    /* a data slot past the cap */
    last[1] = opnd(T_CONST, 0, XYZW) | 0x1C9C0000u;
    enc_fp_store(m + 8191 * 16, last);
    CHECK(brr_fp_decode(&p, m, 16385 * 16, &brr_policy_default) == BRR_DECODE_TOO_LONG, "END's data slot past the cap");
    free(m);
}

/* Random slots that reach flow, constants, unknown opcodes and END often enough to matter. */
static void rand_slot(uint32_t w[4], uint32_t s)
{
    for (int k = 0; k < 4; k++)
        w[k] = test_rand();
    for (int k = 1; k < 4; k++) {
        uint32_t t = test_rand() % 4;
        if (t == 3 && test_rand() % 4) t = 1;
        w[k] = (w[k] & ~3u) | t;
    }
    enc_fp(w, "end", test_rand() % 12 == 0);
    if (test_rand() % 2) enc_fp(w, "cond", 7);
    if (test_rand() % 4) {
        enc_fp(w, "ophi", 0);
        return;
    }
    enc_fp(w, "op", test_rand() % 8);
    enc_fp(w, "ophi", 1);
    if (test_rand() % 8) {
        enc_fp(w, "else", 4 * (s + 1 + test_rand() % 6));
        enc_fp(w, "fend", 4 * (s + 1 + test_rand() % 8) | (test_rand() % 16 ? 0 : 0x80000000u));
    }
}

/* 1 to nmax random slots in memory form; returns the length, sometimes cut inside a slot. */
static uint32_t rand_prog(uint8_t* m, uint32_t nmax, int rare_end)
{
    const uint32_t n = 1 + test_rand() % nmax;
    for (uint32_t s = 0; s < n; s++) {
        uint32_t w[4];
        rand_slot(w, s);
        if (rare_end) enc_fp(w, "end", test_rand() % 4096 == 0);
        enc_fp_store(m + 16 * s, w);
    }
    return n * 16 - (test_rand() % 4 ? 0 : test_rand() % 16);
}

static int same(int ra, const brr_prog* a, int rb, const brr_prog* b)
{
    if (ra != rb) return 0;
    if (ra) return zeroed(a) && zeroed(b);
    return a->nins == b->nins && a->nslots == b->nslots && a->flags == b->flags && a->ambiguous == b->ambiguous &&
           a->slot_rules == b->slot_rules && a->size == b->size && a->nconst == b->nconst && a->id == b->id &&
           a->ncanon == b->ncanon && a->inputs == b->inputs && a->input_persp == b->input_persp &&
           a->temps == b->temps && a->halves == b->halves && a->tex_units == b->tex_units &&
           !memcmp(a->tex_kinds, b->tex_kinds, 16) && !memcmp(a->canon, b->canon, a->ncanon * 4) &&
           !memcmp(a->words, b->words, a->nslots * 16) && !memcmp(a->is_data, b->is_data, a->nslots) &&
           !memcmp(a->const_offset, b->const_offset, a->nconst * 4u) &&
           !memcmp(a->ins, b->ins, a->nins * sizeof *a->ins);
}

/* Bytes at and past len never change the result: END slots there, then non-END slots. */
static void check_len(const uint8_t* m, uint32_t len, const brr_policy* pol)
{
    const uint32_t tail = 64 * 16;
    uint8_t* exact = malloc(len ? len : 1); /* exact size, so a sanitiser catches a read at len */
    uint8_t* a = malloc(len + tail);
    uint8_t* b = malloc(len + tail);
    if (!exact || !a || !b) {
        free(exact), free(a), free(b);
        return;
    }
    memcpy(exact, m, len), memcpy(a, m, len), memcpy(b, m, len);
    const uint32_t end_nop[4] = {1, 0, 0, 0};
    for (uint32_t i = 0; i < tail; i += 16)
        enc_fp_store(a + len + i, end_nop);
    for (uint32_t i = 0; i < tail; i++)
        b[len + i] = (uint8_t)test_rand();
    for (uint32_t i = 0; i + 16 <= tail; i += 16)
        b[len + i + 1] &= 0xFE; /* END clear */
    brr_prog pe, pa, pb;
    const int re = brr_fp_decode(&pe, exact, len, pol);
    const int ra = brr_fp_decode(&pa, a, len, pol);
    const int rb = brr_fp_decode(&pb, b, len, pol);
    CHECK(same(re, &pe, ra, &pa) && same(re, &pe, rb, &pb), "bytes past len %u changed the result", len);
    brr_prog_free(&pe), brr_prog_free(&pa), brr_prog_free(&pb);
    free(exact), free(a), free(b);
}

static void test_no_read_past_len(void)
{
    uint8_t m[64 * 16];
    fpb f = {0};
    fif(&f, 3, 4), mov(&f, 1), alu(&f, 0x01, 2, opnd(T_CONST, 0, XYZW), 0, 0), cdata(&f, 1, 2, 3, 4), mov_end(&f, 4);
    for (uint32_t i = 0; i < f.n; i++)
        enc_fp_store(m + 16 * i, f.w[i]);
    for (uint32_t len = 0; len <= f.n * 16 + 16; len++)
        check_len(m, len, &brr_policy_default);
    for (int n = 0; n < 500; n++)
        check_len(m, rand_prog(m, 64, 0), &brr_policy_default);
}

static void test_fp_flow(void)
{
    brr_prog p;
    fpb f = {0};
    fif(&f, 3, 4), mov(&f, 1), mov(&f, 2), mov(&f, 3), mov_end(&f, 4);
    CHECK(dec(&p, &f, NULL) == 0 && p.nins == 7, "Mesa IF/ELSE");
    static const uint16_t ops[] = {BRR_OP_IF,  BRR_OP_MOV,   BRR_OP_MOV, BRR_OP_ELSE,
                                   BRR_OP_MOV, BRR_OP_ENDIF, BRR_OP_MOV};
    for (uint32_t i = 0; i < 7; i++)
        CHECK(I(&p, i)->op == ops[i], "IF/ELSE order at %u", i);
    CHECK(I(&p, 0)->target == 3 && I(&p, 0)->end == 6 && I(&p, 3)->target == 5 && I(&p, 3)->end == BRR_NONE &&
              I(&p, 5)->target == BRR_NONE && I(&p, 0)->hwop == 0x42 && I(&p, 3)->hwop == 0 &&
              I(&p, 3)->slot == 0 && I(&p, 4)->slot == 3 && I(&p, 6)->slot == 4,
          "IF/ELSE targets");
    CHECK(I(&p, 0)->pred.cond == 5 && I(&p, 0)->pred.swz == 0 && I(&p, 0)->pred.cc == 0 && p.ambiguous == 0 &&
              (p.flags & BRR_PF_FLOW) && (p.flags & BRR_PF_CC) && !(p.flags & BRR_PF_UNSTRUCTURED) &&
              p.words[0][0] == 0x42400000u && p.words[0][1] == 0x00140000u,
          "IF NE.xxxx");
    brr_prog_free(&p);

    f.n = 0;
    fif(&f, 3, 3), mov(&f, 1), mov(&f, 2), mov_end(&f, 3);
    CHECK(dec(&p, &f, NULL) == 0 && p.nins == 5 && I(&p, 0)->target == 3 && I(&p, 0)->end == 4 &&
              I(&p, 3)->op == BRR_OP_ENDIF && count_op(&p, BRR_OP_ELSE) == 0,
          "else == end has no ELSE");
    brr_prog_free(&p);

    f.n = 0;
    uint32_t* brk = (floop(&f, 0x43, 3, 2, 1, 5), fif(&f, 3, 3), fflow(&f, 0x40));
    enc_fp(brk, "cond", 2), enc_fp(brk, "ccswz", 0), mov(&f, 1), mov(&f, 2);
    mov_end(&f, 3);
    CHECK(dec(&p, &f, NULL) == 0 && p.nins == 8, "LOOP, IF, BRK");
    CHECK(I(&p, 0)->op == BRR_OP_LOOP && I(&p, 0)->target == 6 && I(&p, 0)->end == 7 && I(&p, 1)->op == BRR_OP_IF &&
              I(&p, 1)->target == 3 && I(&p, 1)->end == 4 && I(&p, 2)->op == BRR_OP_BRK && I(&p, 2)->target == 6 &&
              I(&p, 3)->op == BRR_OP_ENDIF && I(&p, 6)->op == BRR_OP_ENDLOOP && I(&p, 6)->target == 0 &&
              I(&p, 7)->slot == 5,
          "IF inside LOOP, BRK to its ENDLOOP");
    CHECK((p.words[0][2] & 0x7FFFFFFFu) == 0x8080Cu && I(&p, 0)->count == 3 && I(&p, 0)->init == 2 &&
              I(&p, 0)->incr == 1 && p.ambiguous == 0,
          "LOOP (3,2,1)");
    brr_prog_free(&p);

    f.n = 0;
    floop(&f, 0x44, 255, 255, 255, 2), mov_end(&f, 1);
    CHECK(dec(&p, &f, NULL) == 0 && p.nins == 3 && I(&p, 0)->op == BRR_OP_REP && I(&p, 0)->count == 255 &&
              I(&p, 0)->incr == 0 && I(&p, 0)->end == 3 && I(&p, 2)->op == BRR_OP_ENDLOOP && p.ambiguous == 0,
          "a block ending at nslots puts its marker last");
    brr_prog_free(&p);

    f.n = 0;
    fflow(&f, 0x40), mov_end(&f, 1);
    CHECK(dec(&p, &f, NULL) == 0 && (p.flags & BRR_PF_UNSTRUCTURED) && p.nins == 2 && I(&p, 0)->op == BRR_OP_BRK &&
              I(&p, 0)->target == BRR_NONE,
          "top-level BRK");
    brr_prog_free(&p);

    f.n = 0;
    fif(&f, 3, 3), floop(&f, 0x43, 1, 0, 1, 4), mov(&f, 1), mov(&f, 2), mov_end(&f, 3);
    CHECK(dec(&p, &f, NULL) == 0 && (p.flags & BRR_PF_UNSTRUCTURED) && p.nins == 5 && I(&p, 0)->target == 3 &&
              I(&p, 0)->end == 3 && I(&p, 1)->target == 4 && I(&p, 1)->end == 4,
          "overlapping IF and LOOP: no markers, targets at slot instructions");
    brr_prog_free(&p);

    f.n = 0; /* an IF inside a LOOP that runs past the LOOP's end, to the program end */
    floop(&f, 0x43, 1, 0, 1, 2), fif(&f, 3, 3), mov_end(&f, 1);
    CHECK(dec(&p, &f, NULL) == 0 && (p.flags & BRR_PF_UNSTRUCTURED) && p.nins == 3 && I(&p, 0)->target == 2 &&
              I(&p, 0)->end == 2 && I(&p, 1)->target == p.nins && I(&p, 1)->end == p.nins,
          "unstructured targets at the program end are nins");
    brr_prog_free(&p);

    f.n = 0;
    fif(&f, 3, 2), mov(&f, 1), mov(&f, 2), mov_end(&f, 3);
    CHECK(dec(&p, &f, NULL) == 0 && (p.flags & BRR_PF_UNSTRUCTURED) && I(&p, 0)->target == 3 && I(&p, 0)->end == 2,
          "else past end");
    brr_prog_free(&p);

    for (uint32_t n = 64; n <= 65; n++) {
        f.n = 0;
        for (uint32_t i = 0; i < n; i++)
            fif(&f, n + 1, n + 1);
        mov(&f, 1), mov_end(&f, 2);
        CHECK(dec(&p, &f, NULL) == 0, "nested IFs");
        CHECK(n == 64 ? !(p.flags & BRR_PF_UNSTRUCTURED) && count_op(&p, BRR_OP_ENDIF) == 64 && p.nins == 130
                      : (p.flags & BRR_PF_UNSTRUCTURED) && count_op(&p, BRR_OP_ENDIF) == 0 && p.nins == 67,
              "%u nested IFs", n);
        brr_prog_free(&p);
    }

    f.n = 0;
    fif(&f, 2, 2), alu(&f, 0x01, 0, opnd(T_CONST, 0, XYZW), 0, 0), cdata(&f, 0, 0, 0, 0), mov_end(&f, 1);
    CHECK(dec(&p, &f, NULL) == 0 && (p.flags & BRR_PF_DOUBTFUL) && p.nins == 4 && I(&p, 2)->op == BRR_OP_ENDIF &&
              I(&p, 3)->slot == 3 && I(&p, 0)->target == 2,
          "offset onto a data slot moves to the next instruction");
    brr_prog_free(&p);

    static const uint32_t bad_end[] = {0x0D, 0, 4, 9 * 4};
    for (size_t i = 0; i < sizeof bad_end / sizeof bad_end[0]; i++) {
        f.n = 0;
        mov(&f, 1), fif(&f, 2, 2)[3] = bad_end[i];
        mov(&f, 2), mov_end(&f, 3);
        CHECK(dec(&p, &f, NULL) == BRR_DECODE_BAD_TARGET && zeroed(&p), "bad end offset 0x%x", bad_end[i]);
    }
    f.n = 0;
    fif(&f, 2, 2)[2] = 0x80000006u, mov(&f, 1), mov_end(&f, 2);
    CHECK(dec(&p, &f, NULL) == BRR_DECODE_BAD_TARGET && zeroed(&p), "unaligned else");

    f.n = 0;
    fif(&f, 2, 2)[3] |= 0x80000000u, mov(&f, 1), mov_end(&f, 2);
    CHECK(dec(&p, &f, NULL) == 0 && (p.flags & BRR_PF_DOUBTFUL) && I(&p, 0)->end == 3, "W3.31 on IFE");
    brr_prog_free(&p);

    static const struct { uint32_t op7; uint16_t ir; uint32_t flags; } fl[] = {
        {0x41, BRR_OP_CALL, BRR_PF_UNKNOWN | BRR_PF_FLOW},
        {0x45, BRR_OP_RET, BRR_PF_FLOW},
        {0x46, BRR_OP_UNKNOWN, BRR_PF_UNKNOWN},
    };
    for (size_t i = 0; i < sizeof fl / sizeof fl[0]; i++) {
        f.n = 0;
        fflow(&f, fl[i].op7), mov_end(&f, 1);
        CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->op == fl[i].ir && I(&p, 0)->hwop == fl[i].op7 &&
                  (p.flags & fl[i].flags) == fl[i].flags && I(&p, 0)->target == BRR_NONE,
              "flow op 0x%02x", fl[i].op7);
        brr_prog_free(&p);
    }
}

static void test_fp_policies(void)
{
    const brr_policy* d = &brr_policy_default;
    CHECK(d->fp_data_slot == BRR_SLOT_TYPE2_ALU && d->fp_branch_base == BRR_BASE_START && d->fp_cc_select == 1 &&
              d->fp_src_prec == 0 && d->fp_mask0_all == 0 && d->fp_lod_src1 == 1 && d->fp_any_lane == 1 &&
              d->fp_loop_signed == 1 && d->fp_max_slots == 8192,
          "FP policy defaults");
    brr_prog p;
    fpb f = {0};

    /* fp_data_slot: NOP with an unread type-2 src2, then bytes that read as NOP+END. */
    enc_fp(slot(&f), "s2", opnd(T_CONST, 0, 0));
    cdata(&f, 1, 0, 0, 0);
    mov_end(&f, 1);
    static const struct { uint16_t rule; uint32_t nslots, nconst, nins; uint8_t rules; } ds[] = {
        {BRR_SLOT_TYPE2_ALU, 3, 1, 1, 1u << BRR_SLOT_READ},
        {BRR_SLOT_TYPE2_ALU_NOFENCE, 3, 1, 1, 1u << BRR_SLOT_READ},
        {BRR_SLOT_READ, 2, 0, 0,
         1u << BRR_SLOT_TYPE2_ALU | 1u << BRR_SLOT_TYPE2_ALU_NOFENCE | 1u << BRR_SLOT_TYPE2_ANY},
        {BRR_SLOT_TYPE2_ANY, 3, 1, 1, 1u << BRR_SLOT_READ},
    };
    for (size_t i = 0; i < sizeof ds / sizeof ds[0]; i++) {
        const brr_policy q = pol_with(FIELD(fp_data_slot), ds[i].rule);
        CHECK(dec(&p, &f, &q) == 0 && p.nslots == ds[i].nslots && p.nconst == ds[i].nconst && p.nins == ds[i].nins &&
                  p.slot_rules == ds[i].rules && (p.ambiguous & BRR_AMB(fp_data_slot)) &&
                  (!p.nconst || p.const_offset[0] == 16),
              "fp_data_slot rule %u", ds[i].rule);
        brr_prog_free(&p);
    }
    f.n = 0;
    alu(&f, 0x3D, 0, opnd(T_CONST, 0, 0), 0, 0), cdata(&f, 0, 0, 0, 0), mov_end(&f, 1);
    CHECK(dec(&p, &f, NULL) == 0 && p.nslots == 3 &&
              p.slot_rules == (1u << BRR_SLOT_TYPE2_ALU_NOFENCE | 1u << BRR_SLOT_READ),
          "FENCT with type 2");
    brr_prog_free(&p);
    f.n = 0;
    fif(&f, 2, 2)[1] |= T_CONST, mov(&f, 1), mov_end(&f, 2);
    CHECK(dec(&p, &f, NULL) == 0 && p.slot_rules == 1u << BRR_SLOT_TYPE2_ANY, "IFE with a type-2 W1");
    brr_prog_free(&p);
    const brr_policy any = pol_with(FIELD(fp_data_slot), BRR_SLOT_TYPE2_ANY);
    CHECK(dec(&p, &f, &any) == 0 && p.nconst == 1 && p.nins == 3 && p.slot_rules == 0x7, "TYPE2_ANY takes it");
    brr_prog_free(&p);
    f.n = 0;
    mov_end(&f, 1);
    CHECK(dec(&p, &f, NULL) == 0 && p.slot_rules == 0 && p.ambiguous == 0, "no type-2 field");
    brr_prog_free(&p);

    /* fp_branch_base: two NOPs, then IFE else 0x10 end 0x14 dwords. */
    f.n = 0;
    slot(&f), slot(&f), fif(&f, 4, 5);
    for (int i = 0; i < 4; i++)
        mov(&f, 1);
    mov_end(&f, 2);
    const brr_policy first = pol_with(FIELD(fp_branch_base), BRR_BASE_FIRST_OP);
    for (int alt = 0; alt < 2; alt++) {
        CHECK(dec(&p, &f, alt ? &first : NULL) == 0 && (p.ambiguous & BRR_AMB(fp_branch_base)), "branch base");
        const uint32_t e = find_op(&p, BRR_OP_ELSE), n = find_op(&p, BRR_OP_ENDIF);
        CHECK(I(&p, e + 1)->slot == (alt ? 6 : 4) && I(&p, n + 1)->slot == (alt ? 7 : 5), "ELSE/ENDIF slots, base %d",
              alt);
        brr_prog_free(&p);
    }
    f.n = 6;
    enc_fp(f.w[5], "end", 1);
    CHECK(dec(&p, &f, &first) == BRR_DECODE_BAD_TARGET && zeroed(&p), "FIRST_OP end past nslots");
    f.n = 0;
    fif(&f, 2, 3), mov(&f, 1), mov(&f, 1), mov_end(&f, 2);
    CHECK(dec(&p, &f, NULL) == 0 && !(p.ambiguous & BRR_AMB(fp_branch_base)), "no leading NOP");
    brr_prog_free(&p);

    /* fp_cc_select */
    const brr_policy old = pol_with(FIELD(fp_cc_select), 0);
    f.n = 0;
    uint32_t* w = alu(&f, 0x02, 0, R(1), R(2), 0);
    enc_fp(w, "setcc", 1), enc_fp(w, "w1b30", 1), enc_fp(w, "w2b18", 1), enc_fp(w, "end", 1);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->dst.cc == 2 && I(&p, 0)->src[1].mods == BRR_SRC_ABS &&
              (p.ambiguous & BRR_AMB(fp_cc_select)),
          "MULRC default");
    brr_prog_free(&p);
    CHECK(dec(&p, &f, &old) == 0 && I(&p, 0)->dst.cc == 1 && I(&p, 0)->src[1].mods == BRR_SRC_ABS, "MULRC old Mesa");
    brr_prog_free(&p);
    enc_fp(w, "setcc", 0), enc_fp(w, "w2b18", 0);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->src[1].mods == 0 && (p.ambiguous & BRR_AMB(fp_cc_select)),
          "src1 abs bit clear");
    brr_prog_free(&p);
    CHECK(dec(&p, &f, &old) == 0 && I(&p, 0)->src[1].mods == BRR_SRC_ABS, "src1 abs from W1.30 under old Mesa");
    brr_prog_free(&p);
    enc_fp(w, "w1b30", 0);
    CHECK(dec(&p, &f, NULL) == 0 && p.ambiguous == 0, "plain MUL");
    brr_prog_free(&p);
    f.n = 0;
    fif(&f, 2, 2)[1] |= 1u << 31, mov(&f, 1), mov_end(&f, 2);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->pred.cc == 1 && (p.ambiguous & BRR_AMB(fp_cc_select)), "IF NE1");
    brr_prog_free(&p);
    CHECK(dec(&p, &f, &old) == 0 && I(&p, 0)->pred.cc == 0, "IF NE0 under old Mesa");
    brr_prog_free(&p);

    /* fp_src_prec */
    f.n = 0;
    w = alu(&f, 0x04, 0, R(1), R(2), R(3));
    enc_fp(w, "p0", 4), enc_fp(w, "p1", 1), enc_fp(w, "p2", 2), enc_fp(w, "end", 1);
    const brr_policy one = pol_with(FIELD(fp_src_prec), 1);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->src[0].prec == 4 && I(&p, 0)->src[1].prec == 1 &&
              I(&p, 0)->src[2].prec == 2 && (p.ambiguous & BRR_AMB(fp_src_prec)),
          "precision 4,1,2");
    brr_prog_free(&p);
    CHECK(dec(&p, &f, &one) == 0 && I(&p, 0)->src[0].prec == 0 && I(&p, 0)->src[1].prec == 0 &&
              I(&p, 0)->src[2].prec == 0,
          "one 2-bit field");
    brr_prog_free(&p);
    enc_fp(w, "p0", 0), enc_fp(w, "p1", 0), enc_fp(w, "p2", 0);
    CHECK(dec(&p, &f, NULL) == 0 && p.ambiguous == 0, "no precision");
    brr_prog_free(&p);

    /* fp_mask0_all */
    f.n = 0;
    enc_fp(mov_end(&f, 1), "mask", 0);
    const brr_policy all = pol_with(FIELD(fp_mask0_all), 1);
    CHECK(dec(&p, &f, NULL) == 0 && p.nins == 0 && (p.ambiguous & BRR_AMB(fp_mask0_all)) && p.temps == 0,
          "mask 0 writes nothing");
    brr_prog_free(&p);
    CHECK(dec(&p, &f, &all) == 0 && p.nins == 1 && I(&p, 0)->dst.file == BRR_FILE_TEMP && I(&p, 0)->dst.index == 1 &&
              I(&p, 0)->dst.mask == 0xF,
          "mask 0 as xyzw");
    brr_prog_free(&p);
    f.n = 0;
    w = alu(&f, 0x12, 0, 0, 0, 0);
    enc_fp(w, "mask", 0), enc_fp(w, "nodst", 1), enc_fp(w, "end", 1);
    CHECK(dec(&p, &f, NULL) == 0 && p.nins == 1 && p.ambiguous == 0, "KIL mask 0");
    brr_prog_free(&p);

    /* fp_lod_src1 */
    const brr_policy w0 = pol_with(FIELD(fp_lod_src1), 0);
    for (uint32_t op = 0x2F; op <= 0x31; op += 2) {
        f.n = 0;
        enc_fp(alu(&f, op, 0, R(1), opnd(T_TEMP, 2, 0x55), 0), "end", 1);
        CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->src[1].file == BRR_FILE_TEMP && I(&p, 0)->src[1].index == 2 &&
                  I(&p, 0)->src[1].swz == 0x55 && I(&p, 0)->nsrc == 2 && (p.ambiguous & BRR_AMB(fp_lod_src1)) &&
                  p.temps == 7,
              "LOD/bias src1.x");
        brr_prog_free(&p);
        CHECK(dec(&p, &f, &w0) == 0 && I(&p, 0)->src[1].index == 1 && I(&p, 0)->src[1].swz == 0xFF && p.temps == 3,
              "LOD/bias src0.w");
        brr_prog_free(&p);
        f.w[0][2] = opnd(T_TEMP, 1, 0xFF); /* cgcomp's s1 = s0.wwww */
        CHECK(dec(&p, &f, NULL) == 0 && p.ambiguous == 0, "cgcomp TXL");
        brr_prog_free(&p);
    }

    /* fp_any_lane */
    const brr_policy lane0 = pol_with(FIELD(fp_any_lane), 0);
    const uint32_t zyxw = swz(2, 1, 0, 3);
    f.n = 0;
    w = fif(&f, 2, 2), mov(&f, 1), mov_end(&f, 2);
    enc_fp(w, "ccswz", zyxw);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->pred.swz == zyxw && (p.ambiguous & BRR_AMB(fp_any_lane)), "NE.zyxw");
    brr_prog_free(&p);
    CHECK(dec(&p, &f, &lane0) == 0 && I(&p, 0)->pred.swz == 0xAA, "NE.zzzz");
    brr_prog_free(&p);
    enc_fp(w, "ccswz", 0);
    CHECK(dec(&p, &f, NULL) == 0 && p.ambiguous == 0, "NE.xxxx");
    brr_prog_free(&p);
    f.n = 0;
    w = alu(&f, 0x12, 0, 0, 0, 0);
    enc_fp(w, "cond", 5), enc_fp(w, "ccswz", zyxw), enc_fp(w, "end", 1);
    CHECK(dec(&p, &f, &lane0) == 0 && I(&p, 0)->pred.swz == 0xAA && (p.ambiguous & BRR_AMB(fp_any_lane)), "KIL");
    brr_prog_free(&p);
    f.n = 0;
    w = mov_end(&f, 1);
    enc_fp(w, "cond", 5), enc_fp(w, "ccswz", zyxw);
    CHECK(dec(&p, &f, &lane0) == 0 && I(&p, 0)->pred.swz == zyxw && p.ambiguous == 0, "ALU writes stay per lane");
    brr_prog_free(&p);

    /* fp_loop_signed */
    const brr_policy uns = pol_with(FIELD(fp_loop_signed), 0);
    f.n = 0;
    floop(&f, 0x43, 4, 0, 0xFF, 2), mov_end(&f, 1);
    CHECK(dec(&p, &f, NULL) == 0 && I(&p, 0)->incr == -1 && (p.ambiguous & BRR_AMB(fp_loop_signed)), "incr -1");
    brr_prog_free(&p);
    CHECK(dec(&p, &f, &uns) == 0 && I(&p, 0)->incr == 255, "incr 255");
    brr_prog_free(&p);
}

static uint32_t field_get(const uint32_t w[4], const brr_field* f)
{
    return (w[f->word] >> f->shift) & (f->width == 32 ? 0xFFFFFFFFu : (1u << f->width) - 1u);
}

static void test_fp_fields_round_trip(void)
{
    uint32_t n = 0;
    const brr_field* t = brr_prog_fields(BRR_FRAGMENT, &n);
    uint32_t cover[4] = {0}, twice = 0;
    CHECK(n == 30 && n == NENC, "30 FP fields");
    for (uint32_t i = 0; i < n; i++) {
        uint32_t word = 9, shift = 0, width = 0;
        CHECK(enc_pos(t[i].name, &word, &shift, &width) && word == t[i].word && shift == t[i].shift &&
                  width == t[i].width,
              "field %s matches the RPCS3 layout", t[i].name);
        const uint32_t m = (t[i].width == 32 ? 0xFFFFFFFFu : (1u << t[i].width) - 1u) << t[i].shift;
        twice |= cover[t[i].word & 3] & m;
        cover[t[i].word & 3] |= m;
        uint32_t z[4] = {0};
        enc_fp(z, t[i].name, 0xFFFFFFFFu);
        for (uint32_t j = 0; j < n; j++)
            CHECK(field_get(z, &t[j]) == (j == i ? (1u << t[j].width) - 1u : 0), "all-ones %s shows in %s",
                  t[i].name, t[j].name);
    }
    CHECK(!twice && cover[0] == ~0u && cover[1] == ~0u && cover[2] == ~0u && cover[3] == ~0u,
          "each of 128 bits in one field");

    for (int r = 0; r < 2000; r++) {
        uint32_t w[4], dw[4], back[4] = {0};
        rand_slot(w, 0);
        enc_fp(w, "end", 1), enc_fp(w, "ophi", 0);
        for (int k = 0; k < 4; k++)
            dw[k] = test_rand();
        uint8_t m[32];
        enc_fp_store(m, w), enc_fp_store(m + 16, dw);
        brr_prog p;
        CHECK(brr_fp_decode(&p, m, 32, &brr_policy_default) == 0 && !memcmp(p.words[0], w, 16) &&
                  (p.nslots == 1 || !memcmp(p.words[1], dw, 16)),
              "words[] keeps the halfword-swapped input");
        if (p.nslots)
            for (uint32_t i = 0; i < n; i++)
                enc_fp(back, t[i].name, field_get(p.words[0], &t[i]));
        CHECK(!memcmp(back, w, 16), "re-encoding the field values gives the same words");
        brr_prog_free(&p);
    }
}

/* The IR contract on any program that decodes. */
#define REQ(c, ...)                \
    do {                           \
        if (!(c)) {                \
            CHECK(0, __VA_ARGS__); \
            return;                \
        }                          \
    } while (0)
static void check_contract(const brr_prog* p, const uint8_t* m, uint32_t len)
{
    const uint32_t fp_flags = BRR_PF_FLOW | BRR_PF_UNKNOWN | BRR_PF_DOUBTFUL | BRR_PF_INVALID | BRR_PF_KIL |
                              BRR_PF_DERIV | BRR_PF_LOOP_INDEX | BRR_PF_CC | BRR_PF_UNSTRUCTURED;
    const int uns = (p->flags & BRR_PF_UNSTRUCTURED) != 0, bad = (p->flags & BRR_PF_INVALID) != 0;
    REQ(p->stage == BRR_FRAGMENT && p->nslots >= 1 && p->size == 16 * p->nslots && p->size <= len && p->entry == 0 &&
            !p->slot_of && p->is_data,
        "program shape");
    REQ(!(p->flags & ~fp_flags) && !(p->ambiguous & ~FP_AMB) && !(p->slot_rules & ~0xFu) &&
            !(p->ambiguous & BRR_AMB(fp_data_slot)) == !p->slot_rules,
        "flags 0x%x ambiguous 0x%x", p->flags, p->ambiguous);
    uint32_t k = 0, ninstr = 0;
    for (uint32_t s = 0; s < p->nslots; s++) {
        uint32_t w[4];
        load_words(m + 16 * s, w);
        REQ(!memcmp(w, p->words[s], 16), "words[%u]", s);
        if (p->is_data[s]) {
            REQ(s > 0 && !p->is_data[s - 1] && k < p->nconst && p->const_offset[k] == 16 * s &&
                    p->const_offset[k] + 16 <= p->size,
                "data slot %u", s);
            k++;
            continue;
        }
        ninstr++;
        uint32_t nf = 0, back[4] = {0};
        const brr_field* t = brr_prog_fields(BRR_FRAGMENT, &nf);
        for (uint32_t i = 0; i < nf; i++)
            enc_fp(back, t[i].name, field_get(w, &t[i]));
        REQ(!memcmp(back, w, 16), "fields round trip at slot %u", s);
    }
    REQ(k == p->nconst && p->ncanon == BRR_CANON_HEADER + 1 + 5 * ninstr && p->canon[2] == p->nslots,
        "constants and canon");
    uint32_t nif = 0, nendif = 0, nloop = 0, nendloop = 0;
    for (uint32_t i = 0; i < p->nins; i++) {
        const brr_ins* in = &p->ins[i];
        REQ(in->op != BRR_OP_NOP && in->op < BRR_OP_COUNT && in->slot < p->nslots && !p->is_data[in->slot] &&
                in->dst.out == 0xFF && in->branch_bit == 0xFF && in->tex_unit < 16 && in->nsrc <= 3,
            "ins %u", i);
        REQ(in->pred.cond != BRR_COND_FL || (in->op >= BRR_OP_IF && in->op <= BRR_OP_RET), "ins %u under FL", i);
        for (int j = 0; j < 3; j++) {
            const brr_src* s = &in->src[j];
            REQ(j < in->nsrc || s->file == BRR_FILE_NONE, "ins %u unread src %d", i, j);
            if (j >= in->nsrc) continue;
            REQ(s->file != BRR_FILE_NONE || bad, "ins %u src %d none", i, j);
            REQ(s->file == BRR_FILE_NONE || s->file == BRR_FILE_TEMP || s->file == BRR_FILE_HALF ||
                    s->file == BRR_FILE_INPUT || s->file == BRR_FILE_CONST,
                "ins %u src %d file", i, j);
            REQ((s->file != BRR_FILE_TEMP && s->file != BRR_FILE_HALF) || s->index < 64, "temp index");
            REQ(s->file != BRR_FILE_INPUT || s->index < 15 || bad, "input index %u", s->index);
            REQ(s->file != BRR_FILE_CONST ||
                    (s->index < p->nconst && p->const_offset[s->index] == 16u * (in->slot + 1u)),
                "ins %u constant %u", i, s->index);
        }
        const brr_dst* d = &in->dst;
        REQ((d->mask != 0) == (d->file != BRR_FILE_NONE || d->cc != 0) && d->mask <= 0xF && d->cc <= 2 &&
                d->index < 64 && (d->file == BRR_FILE_NONE || d->file == BRR_FILE_TEMP || d->file == BRR_FILE_HALF),
            "ins %u destination", i);
        const uint16_t tg = in->target, en = in->end;
        switch (in->op) {
        case BRR_OP_IF:
        case BRR_OP_LOOP:
        case BRR_OP_REP:
            nif += in->op == BRR_OP_IF, nloop += in->op != BRR_OP_IF;
            if (uns) {
                REQ(tg <= p->nins && en <= p->nins && tg > i && en > i, "unstructured block %u", i);
                break;
            }
            REQ(tg < p->nins && en <= p->nins && en > tg && tg > i, "block %u", i);
            REQ(in->op == BRR_OP_IF ? (p->ins[tg].op == BRR_OP_ELSE || p->ins[tg].op == BRR_OP_ENDIF) &&
                                          p->ins[en - 1].op == BRR_OP_ENDIF
                                    : p->ins[tg].op == BRR_OP_ENDLOOP && p->ins[tg].target == i && en == tg + 1u,
                "block %u markers", i);
            break;
        case BRR_OP_ELSE:
            REQ(!uns && tg < p->nins && tg > i && p->ins[tg].op == BRR_OP_ENDIF && en == BRR_NONE, "ELSE %u", i);
            break;
        case BRR_OP_ENDLOOP:
            nendloop++;
            REQ(!uns && tg < i && (p->ins[tg].op == BRR_OP_LOOP || p->ins[tg].op == BRR_OP_REP), "ENDLOOP %u", i);
            break;
        case BRR_OP_BRK:
            REQ(uns ? tg == BRR_NONE : tg < p->nins && tg > i && p->ins[tg].op == BRR_OP_ENDLOOP, "BRK %u", i);
            break;
        default:
            nendif += in->op == BRR_OP_ENDIF;
            REQ(!uns || in->op != BRR_OP_ENDIF, "ENDIF %u when unstructured", i);
            REQ(tg == BRR_NONE && en == BRR_NONE, "ins %u has no target", i);
            break;
        }
    }
    REQ(uns || (nif == nendif && nloop == nendloop), "markers matched");
    REQ(p->nins <= ninstr + 2 * (nif + nloop) && !(p->inputs & 0x8000) && !(p->input_persp & ~p->inputs),
        "IR size and inputs");
    for (int u = 0; u < 16; u++)
        REQ(!p->tex_kinds[u] == !(p->tex_units >> u & 1), "texture unit %d", u);
}

/* One FP field set to another value. */
static brr_policy rand_flip(void)
{
    static const int fields[] = {FIELD(fp_data_slot), FIELD(fp_branch_base), FIELD(fp_cc_select),
                                 FIELD(fp_src_prec),  FIELD(fp_mask0_all),   FIELD(fp_lod_src1),
                                 FIELD(fp_any_lane),  FIELD(fp_loop_signed), FIELD(fp_max_slots)};
    const int f = fields[test_rand() % (sizeof fields / sizeof fields[0])];
    const uint16_t v = ((const uint16_t*)&brr_policy_default)[f];
    const uint32_t r = test_rand();
    return pol_with(f, (uint16_t)(f == FIELD(fp_data_slot) ? 1 + r % 3 : f == FIELD(fp_max_slots) ? r % 64 : !v));
}

static void decode_checked(const uint8_t* m, uint32_t len, const brr_policy* pol)
{
    brr_prog p;
    const int r = brr_fp_decode(&p, m, len, pol);
    CHECK(r == BRR_DECODE_OK || r == BRR_DECODE_NEED_MORE || r == BRR_DECODE_TOO_LONG || r == BRR_DECODE_BAD_TARGET,
          "return code %d", r);
    if (r) {
        CHECK(zeroed(&p), "*out zeroed on %d", r);
        return;
    }
    check_contract(&p, m, len);
    brr_prog_free(&p);
}

static void test_fp_random(void)
{
    const uint32_t cap = 8194 * 16;
    uint8_t* m = malloc(cap);
    if (!m) return;
    for (int n = 0; n < 4000; n++) {
        const int big = test_rand() % 50 == 0;
        const uint32_t len = rand_prog(m, big ? 8194 : 300, big);
        const brr_policy q = rand_flip();
        decode_checked(m, len, &brr_policy_default);
        decode_checked(m, len, &q);
        brr_prog p;
        if (big || brr_fp_decode(&p, m, len, &brr_policy_default)) continue;
        brr_prog_free(&p);
        for (int k = 0; k < 10; k++) { /* single-bit and single-word mutations of a program that decodes */
            const uint32_t at = test_rand() % len, old = m[at];
            uint32_t word[4] = {0};
            if (k < 8) {
                m[at] ^= (uint8_t)(1u << (test_rand() % 8));
                decode_checked(m, len, &brr_policy_default);
                m[at] = (uint8_t)old;
                continue;
            }
            const uint32_t wat = (at & ~3u) + 4 <= len ? at & ~3u : 0;
            uint8_t saved[4];
            memcpy(saved, m + wat, 4);
            word[0] = test_rand();
            memcpy(m + wat, word, 4);
            decode_checked(m, len, &q);
            memcpy(m + wat, saved, 4);
        }
    }
    free(m);
}

/* The words tests/scenes.c writes for the ucode_dump and ucode_noend captures, decoded as the shader dump fetches
 * them: the first window of 256 bytes, zero past the program, and growing windows for the program with no END. */
static void test_scene_words(void)
{
    static const uint32_t movk[4] = {0x01001E01u, 0x1C9DC802u, 0, 0}, movr[4] = {0x01001E00u, 0x1C9DC804u, 0, 0};
    static const uint32_t k0[4] = {0x3F000000u, 0x3E800000u, 0x3F800000u, 0};
    fpb b = {0};
    enc_fp(alu(&b, 0x01, 0, opnd(T_CONST, 0, XYZW), 0, 0), "end", 1);
    CHECK(!memcmp(b.w[0], movk, 16), "ucode_dump MOVR R0, k0 words %08x %08x", b.w[0][0], b.w[0][1]);
    mov(&b, 0);
    CHECK(!memcmp(b.w[1], movr, 16), "ucode_noend MOVR R0, R1 words %08x %08x", b.w[1][0], b.w[1][1]);

    uint8_t m[256] = {0};
    enc_fp_store(m, movk);
    enc_fp_store(m + 16, k0);
    brr_prog p;
    char text[1024];
    CHECK(brr_fp_decode(&p, m, sizeof m, &brr_policy_default) == BRR_DECODE_OK && p.nins == 1 && p.nconst == 1 &&
              p.ins[0].op == BRR_OP_MOV && p.ins[0].src[0].file == BRR_FILE_CONST && p.size == 32,
          "ucode_dump FP decodes");
    brr_prog_text(&p, BRR_TEXT_ASM, text, sizeof text);
    CHECK(strstr(text, "MOVR R0.xyzw, k0.xyzw") && strstr(text, "(0.5, 0.25, 1, 0)"), "ucode_dump FP text:\n%s", text);
    brr_prog_free(&p);

    const uint32_t n = 8193;
    uint8_t* big = malloc((size_t)n * 16);
    if (!big) return;
    for (uint32_t i = 0; i < n; i++)
        enc_fp_store(big + 16 * i, movr);
    CHECK(brr_fp_decode(&p, big, 65536, &brr_policy_default) == BRR_DECODE_NEED_MORE &&
              brr_fp_decode(&p, big, brr_policy_default.fp_max_slots * 16u, &brr_policy_default) ==
                  BRR_DECODE_TOO_LONG,
          "ucode_noend: NEED_MORE, then TOO_LONG");
    free(big);
}

void test_fragment(void)
{
    test_fp_byte_order();
    test_fp_canon();
    test_fp_fields();
    test_fp_ops();
    test_fp_walk();
    test_no_read_past_len();
    test_fp_flow();
    test_fp_policies();
    test_fp_fields_round_trip();
    test_fp_random();
    test_scene_words();
}
