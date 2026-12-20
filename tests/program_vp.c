/* SPDX-License-Identifier: MPL-2.0 */
/* The vertex decoder, checked against an encoder written from envytools docs/hw/graph/xf/isa.rst's Curie column (not
 * from src/vp_decode.c's table) and against the real-RSX instruction words of RPCS3 issue #19778. */
#include "program_test.h"

#include <stdarg.h>
#include <string.h>

/* isa.rst numbers the 128-bit Curie word with bit 0 = END; Curie bit n is word D(3 - n/32), bit n%32. The first 32 keys
 * are the decoder's FIELDS names. The rest lay whole values over them: the 17-bit operands (SRC0 55-71, SRC1 38-54,
 * SRC2 21-37), and on flow ops the branch target (bits 0-8 at Curie 29-37, bit 9 is d0b23) and the branch-bit test
 * (index D3 23-27, polarity D3 28), as RPCS3 RSXVertexProgram.h gives them. */
typedef struct curie {
    const char* key;
    uint8_t bit, width;
} curie;
static const curie k_curie[] = {
    {"end", 0, 1},     {"cin", 1, 1},     {"dst", 2, 5},     {"stmp", 7, 6},    {"vmask", 13, 4},  {"smask", 17, 4},
    {"s2l", 21, 11},   {"s2h", 32, 6},    {"s1", 38, 17},    {"s0l", 55, 9},    {"s0h", 64, 8},    {"input", 72, 4},
    {"cidx", 76, 10},  {"vop", 86, 5},    {"sop", 91, 5},    {"aswz", 96, 2},   {"ccswz", 98, 8},  {"cond", 106, 3},
    {"ctest", 109, 1}, {"d0b14", 110, 1}, {"vtmp", 111, 6},  {"abs0", 117, 1},  {"abs1", 118, 1},  {"d0b23", 119, 1},
    {"asel", 120, 1},  {"ccsel", 121, 1}, {"sat", 122, 1},   {"iin", 123, 1},   {"d0b28", 124, 1}, {"d0b29", 125, 1},
    {"vres", 126, 1},  {"d0b31", 127, 1},
    {"src0", 55, 17},  {"src1", 38, 17},  {"src2", 21, 17},  {"tgt", 29, 9},    {"bbit", 23, 5},   {"bif", 28, 1},
};
enum { NBASE = 32, NCURIE = sizeof k_curie / sizeof k_curie[0] };

#define SW(x, y, z, w) ((x) << 6 | (y) << 4 | (z) << 2 | (w)) /* isa.rst: X in bits 6-7 .. W in bits 0-1 */
#define XYZW SW(0, 1, 2, 3)
#define IRS(x, y, z, w) ((x) | (y) << 2 | (z) << 4 | (w) << 6) /* the IR's order, lane i at bits 2i */
#define OPD(type, reg, swz) ((type) | (reg) << 2 | (swz) << 8) /* SRCx_MUX 0-1, REG 2-7, SWZ 8-15, NEG 16 */
#define TMP(r, s) OPD(1, r, s)
#define INP(s) OPD(2, 0, s)
#define CON(s) OPD(3, 0, s)
#define NEG (1 << 16)
enum { MX = 8, MY = 4, MZ = 2, MW = 1 }; /* write masks keep x in their top bit (Mesa: vector mask x = D3 bit 16) */
enum { FL = 0, LT = 1, EQ = 2, GT = 4, NE = 5, TR = 7 };
#define DONE ((const char*)0)
#define TGT(t) "tgt", (uint32_t)(t) & 0x1FF, "d0b23", (uint32_t)(t) >> 9 /* bits 0-8, then bit 9 */
#define FIELD(name) ((uint32_t)(offsetof(brr_policy, name) / sizeof(uint16_t)))
enum { VP_FIRST = FIELD(vp_cc_rule), VP_LAST = FIELD(vp_arl_d024) };
enum { STORE = BRR_VP_SLOTS * 4 };

static const curie* curie_of(const char* key)
{
    for (uint32_t i = 0; i < NCURIE; i++)
        if (!strcmp(k_curie[i].key, key))
            return &k_curie[i];
    return NULL;
}

static int enc_vp(uint32_t w[4], const char* key, uint32_t v)
{
    const curie* c = curie_of(key);
    if (!c)
        return 0;
    for (uint32_t k = 0; k < c->width; k++) {
        const uint32_t n = c->bit + k, word = 3 - n / 32, bit = n % 32;
        w[word] = (w[word] & ~(1u << bit)) | ((v >> k & 1u) << bit);
    }
    return 1;
}

static void enc_va(uint32_t w[4], va_list a)
{
    for (const char* k; (k = va_arg(a, const char*)) != NULL;) {
        const uint32_t v = va_arg(a, uint32_t);
        CHECK(enc_vp(w, k, v), "the test encoder has no key %s", k);
    }
}

/* Key/value pairs over a zero slot, ending with DONE. */
static void enc(uint32_t w[4], ...)
{
    va_list a;
    memset(w, 0, 16);
    va_start(a, w);
    enc_va(w, a);
    va_end(a);
}

/* Key/value pairs over a NOP slot as Mesa fills one: no temps, no output, cond TR, identity swizzles, and unread
 * sources of type 2. */
static void slot_va(uint32_t w[4], va_list a)
{
    memset(w, 0, 16);
    enc_vp(w, "vtmp", 0x3F);
    enc_vp(w, "stmp", 0x3F);
    enc_vp(w, "dst", 0x1F);
    enc_vp(w, "cond", TR);
    enc_vp(w, "ccswz", XYZW);
    enc_vp(w, "src0", INP(XYZW));
    enc_vp(w, "src1", INP(XYZW));
    enc_vp(w, "src2", INP(XYZW));
    enc_va(w, a);
}

/* store slot s = a Mesa NOP slot with these pairs */
static void at(uint32_t* store, uint32_t s, ...)
{
    va_list a;
    va_start(a, s);
    slot_va(store + 4 * s, a);
    va_end(a);
}

static void put(uint32_t* store, uint32_t s, const uint32_t w[4])
{
    memcpy(store + 4 * s, w, 16);
}

static uint32_t field(const uint32_t w[4], const brr_field* f)
{
    return (w[f->word] >> f->shift) & (f->width < 32 ? (1u << f->width) - 1u : ~0u);
}

/* Every table field's value, re-encoded through the Curie numbering, gives the slot back. */
static int round_trip(const uint32_t w[4])
{
    uint32_t n, z[4] = {0};
    const brr_field* f = brr_prog_fields(BRR_VERTEX, &n);
    for (uint32_t i = 0; i < n; i++)
        if (!enc_vp(z, f[i].name, field(w, &f[i])))
            return 0;
    return !memcmp(z, w, sizeof z);
}

static brr_policy flipped(uint32_t f)
{
    brr_policy q = brr_policy_default;
    uint16_t v;
    memcpy(&v, (char*)&q + 2 * f, 2);
    v = (uint16_t)!v;
    memcpy((char*)&q + 2 * f, &v, 2);
    return q;
}

/* The IR contract of program.h, on a successful decode. */
static void check_contract(const brr_prog* o, const uint32_t* store)
{
    const int invalid = (o->flags & BRR_PF_INVALID) != 0;
    CHECK(o->stage == BRR_VERTEX && o->nins > 0 && o->entry < o->nins && o->nslots > 0, "program shape");
    CHECK(o->slot_of && !o->is_data && !o->const_offset && !o->nconst && !o->size, "VP-only tables");
    CHECK(o->ncanon == BRR_CANON_HEADER + 2 + 5 * o->nslots && o->canon[0] == 0x50525242u &&
              o->canon[1] == BRR_VERTEX,
          "canon size and header");
    CHECK(!(o->flags & (BRR_PF_KIL | BRR_PF_DERIV | BRR_PF_LOOP_INDEX | BRR_PF_UNSTRUCTURED)) && !o->slot_rules &&
              !(o->ambiguous & ((1u << VP_FIRST) - 1)) && !o->input_persp && !o->halves,
          "only VP flags and ambiguity bits");
    CHECK(o->slot_of[o->ins[o->entry].slot] >= o->start &&
              (o->entry == 0 || o->slot_of[o->ins[o->entry - 1].slot] < o->start),
          "entry is the first instruction at or after the start slot");
    for (uint32_t k = 0; k < o->nslots; k++) {
        CHECK(o->slot_of[k] < BRR_VP_SLOTS && (k == 0 || o->slot_of[k] > o->slot_of[k - 1]), "slot order at %u", k);
        CHECK(!memcmp(o->words[k], store + 4 * o->slot_of[k], 16), "words[%u] are the store's", k);
        CHECK(round_trip(o->words[k]), "slot %u round-trips through the fields", o->slot_of[k]);
    }
    for (uint32_t i = 0; i < o->nins; i++) {
        const brr_ins* in = &o->ins[i];
        const int writes = in->dst.file != BRR_FILE_NONE || in->dst.out != 0xFF || in->dst.cc;
        CHECK(in->op != BRR_OP_NOP && in->op < BRR_OP_COUNT, "ins %u op %u", i, in->op);
        CHECK(in->slot < o->nslots && (i == 0 || in->slot >= o->ins[i - 1].slot), "ins %u slot", i);
        if (in->op == BRR_OP_JUMP || in->op == BRR_OP_CALL)
            CHECK(in->target < o->nins && (o->ins[in->target].flags & BRR_INS_LABEL), "ins %u target", i);
        else
            CHECK(in->target == BRR_NONE, "ins %u has no target", i);
        if (in->op == BRR_OP_CALL)
            CHECK(i + 1 < o->nins && (o->ins[i + 1].flags & BRR_INS_LABEL), "ins %u return site", i);
        CHECK(in->end == BRR_NONE, "ins %u end", i);
        CHECK((in->dst.mask != 0) == writes && in->dst.mask < 16, "ins %u mask non-zero exactly when it writes", i);
        CHECK(in->dst.file == BRR_FILE_NONE || in->dst.file == BRR_FILE_TEMP || in->dst.file == BRR_FILE_ADDR,
              "ins %u dst file", i);
        CHECK(in->dst.file != BRR_FILE_TEMP || in->dst.index < 64, "ins %u temp", i);
        CHECK(in->dst.file != BRR_FILE_ADDR || in->dst.index < 2 || invalid, "ins %u A index", i);
        CHECK(in->dst.out == 0xFF || in->dst.out < 16 || (invalid && in->dst.out < 31), "ins %u out", i);
        CHECK(in->dst.cc <= 2 && in->pred.cond <= 7 && in->pred.cc <= 1 && !in->dst.prec && !in->dst.scale,
              "ins %u cc and predicate", i);
        CHECK(in->nsrc <= 3 && in->tex_unit < 4, "ins %u nsrc and unit", i);
        for (uint32_t k = 0; k < 3; k++) {
            const brr_src* s = &in->src[k];
            if (k >= in->nsrc) {
                CHECK(s->file == BRR_FILE_NONE, "ins %u src %u unread is NONE", i, k);
                continue;
            }
            CHECK(s->file != BRR_FILE_NONE || invalid, "ins %u src %u read", i, k);
            CHECK(s->file != BRR_FILE_TEMP || s->index < 64, "ins %u src %u temp", i, k);
            CHECK(s->file != BRR_FILE_INPUT || s->index < 16, "ins %u src %u input", i, k);
            CHECK((s->file != BRR_FILE_CONST && s->file != BRR_FILE_ZERO) || s->index < 1024, "ins %u src %u c", i, k);
            CHECK(s->file != BRR_FILE_ZERO || s->index >= BRR_VP_CONST_DIRECT || (in->op == BRR_OP_TEX && k == 1),
                  "ins %u src %u zero", i, k);
            CHECK(s->file != BRR_FILE_ADDR || (in->op == BRR_OP_JUMP_A && s->index < 2), "ins %u src %u A", i, k);
            CHECK(!(s->mods & BRR_SRC_INDEXED) || (s->areg < 2 && s->acomp < 4), "ins %u src %u indexed", i, k);
        }
    }
}

static int dec(brr_prog* o, const uint32_t* store, uint32_t start, const brr_policy* p)
{
    const int r = brr_vp_decode(o, store, start, p ? p : &brr_policy_default);
    if (r == BRR_DECODE_OK)
        check_contract(o, store);
    else
        CHECK(!o->ins && !o->words && !o->nins && !o->flags, "a failed decode leaves the program zeroed");
    return r;
}

/* One slot at store slot 0, decoded from there. */
static int dec_one(brr_prog* o, uint32_t* store, const uint32_t w[4], const brr_policy* p)
{
    memset(store, 0, STORE * 4);
    put(store, 0, w);
    return dec(o, store, 0, p);
}

static int ir_differs(const brr_prog* a, const brr_prog* b)
{
    return a->nins != b->nins || a->nslots != b->nslots || memcmp(a->ins, b->ins, a->nins * sizeof *a->ins) ||
           memcmp(a->slot_of, b->slot_of, a->nslots * sizeof *a->slot_of);
}

static void test_fields_partition(void)
{
    uint32_t n, cover[4] = {0};
    const brr_field* f = brr_prog_fields(BRR_VERTEX, &n);
    CHECK(f == brr_vp_fields && n == brr_vp_nfields && n == NBASE, "32 VP fields");
    for (uint32_t i = 0; i < n; i++) {
        const brr_field* d = &f[i];
        CHECK(d->word < 4 && d->width >= 1 && d->width < 32 && d->shift + d->width <= 32, "field %s shape", d->name);
        const uint32_t m = ((1u << d->width) - 1u) << d->shift;
        CHECK(!(cover[d->word & 3] & m), "field %s overlaps another", d->name);
        cover[d->word & 3] |= m;
        const curie* c = curie_of(d->name);
        CHECK(c && c - k_curie < NBASE && c->width == d->width, "field %s is an isa.rst base field", d->name);
        uint32_t z[4] = {0}, e[4] = {0};
        enc_vp(z, d->name, ~0u);
        e[d->word & 3] = m;
        CHECK(!memcmp(z, e, sizeof z), "field %s sits at isa.rst's Curie bits", d->name);
        for (uint32_t j = 0; j < n; j++)
            CHECK((field(z, &f[j]) != 0) == (j == i), "all-ones %s shows only in itself, not in %s", d->name,
                  f[j].name);
    }
    for (int w = 0; w < 4; w++)
        CHECK(cover[w] == ~0u, "D%d bits covered %08x", w, cover[w]);
    for (uint32_t b = 0; b < NBASE; b++) {
        uint32_t seen = 0;
        for (uint32_t i = 0; i < n; i++)
            seen += !strcmp(f[i].name, k_curie[b].key);
        CHECK(seen == 1, "encoder key %s is in the table once", k_curie[b].key);
    }
}

/* Random slots with END set: words[] keeps them, and their table fields re-encode to the same words. */
static void test_fields_round_trip(void)
{
    static uint32_t store[STORE];
    for (int it = 0; it < 2000; it++) {
        uint32_t w[4] = {test_rand(), test_rand(), test_rand(), test_rand()};
        const uint32_t s = test_rand() % BRR_VP_SLOTS;
        brr_prog o;
        enc_vp(w, "end", 1);
        memset(store, 0, sizeof store);
        put(store, s, w);
        CHECK(dec(&o, store, s, NULL) == BRR_DECODE_OK, "random END slot decodes");
        if (o.nins) {
            CHECK(o.nslots == 1 && o.slot_of[0] == s && !memcmp(o.words[0], w, 16), "words[0] is the slot");
            CHECK(round_trip(o.words[0]), "fields re-encode the slot");
            CHECK(o.ins[o.nins - 1].op == BRR_OP_END, "END last");
        }
        brr_prog_free(&o);
    }
}

/* The seven distinct instruction words of RPCS3 issue #19778 (github.com/RPCS3/rpcs3/issues/19778, the "Real RSX"
 * log), each run on a real RSX with 0 of 4479 cases differing: public instruction encodings, used as facts. */
typedef struct hw_case {
    const char* name;
    uint32_t w[4];
} hw_case;
static const hw_case k_hw[7] = {
    {"CONTROL SCA", {0x00009c6c, 0x0000000d, 0x8186c0c3, 0x607fe084}},
    {"CONTROL VEC", {0x40009c6c, 0x0000000d, 0x8186c0c3, 0x607fe084}},
    {"SCA MOV #0", {0x001f9c6c, 0x0800000d, 0x8486c340, 0x02200004}},
    {"SCA RCP #4470", {0x001f9c6c, 0x1000000d, 0x8486c343, 0x623e0004}},
    {"VEC TXL #4127", {0x40001c6c, 0x0640000d, 0x8486c043, 0x6221ff84}},
    {"SCA EXP #4466", {0x001f9c6c, 0x2800000d, 0x8486c340, 0x01be0004}},
    {"SCA LOG #4467", {0x001f9c6c, 0x3000000d, 0x8486c340, 0x01be0004}},
};

/* The same words from their named field values. */
static void hw_encode(uint32_t i, uint32_t w[4])
{
    const uint32_t sop[7] = {0, 0, 1, 2, 0, 5, 6};
    if (i < 2) {
        enc(w, "ccswz", XYZW, "cond", TR, "vtmp", 1, "vres", i, "src0", CON(XYZW), "src1", CON(XYZW), "src2",
            CON(XYZW), "dst", 1, "stmp", 1, "vmask", 0xF, "smask", 0xF, DONE);
    } else if (i == 4) {
        enc(w, "ccswz", XYZW, "cond", TR, "vtmp", 0, "vres", 1, "vop", 0x19, "src0", TMP(2, XYZW), "src1",
            TMP(0, XYZW), "src2", TMP(4, XYZW), "dst", 1, "stmp", 0x3F, "vmask", 0xF, DONE);
    } else {
        const uint32_t src2 = i == 3 ? TMP(4, XYZW) : i == 2 ? TMP(4, SW(0, 0, 0, 0)) : TMP(3, SW(0, 0, 0, 0));
        enc(w, "ccswz", XYZW, "cond", TR, "vtmp", 0x3F, "sop", sop[i], "src0", TMP(2, XYZW), "src1", TMP(3, XYZW),
            "src2", src2, "dst", 1, "stmp", 0, "smask", i == 2 ? 0 : 0xF, DONE);
    }
}

static void hw_check(uint32_t i, const brr_prog* o, const char* pol)
{
    const char* n = k_hw[i].name;
    const uint32_t nopend[4] = {0, 0, 0, 1};
    CHECK(o->nslots == 2 && o->slot_of[0] == 10 && !memcmp(o->words[0], k_hw[i].w, 16) &&
              !memcmp(o->words[1], nopend, 16),
          "%s (%s): words[] holds the raw words", n, pol);
    CHECK(!(o->flags & (BRR_PF_INVALID | BRR_PF_DOUBTFUL | BRR_PF_UNKNOWN | BRR_PF_CC)), "%s (%s): flags %x", n, pol,
          o->flags);
    const brr_ins* a = &o->ins[0];
    if (i < 3) {
        CHECK(o->nins == 1 && a->op == BRR_OP_END && a->slot == 1, "%s (%s): END only", n, pol);
        return;
    }
    CHECK(o->nins == 2 && o->ins[1].op == BRR_OP_END && o->ins[1].slot == 1 && a->slot == 0, "%s (%s): one op", n,
          pol);
    CHECK(a->dst.file == BRR_FILE_TEMP && a->dst.index == 0 && a->dst.mask == 0xF && !a->dst.cc && !a->dst.sat &&
              a->pred.cond == BRR_COND_TR,
          "%s (%s): writes R0.xyzw, no CC", n, pol);
    if (i == 4) {
        CHECK(a->op == BRR_OP_TEX && a->tex_kind == BRR_TEX_LOD && a->tex_unit == 0 && a->dst.out == 0xFF &&
                  !(a->flags & BRR_INS_SCALAR) && a->src[0].file == BRR_FILE_TEMP && a->src[0].index == 2 &&
                  a->src[0].swz == 0xE4 && !a->src[0].mods && o->tex_units == 1 &&
                  o->tex_kinds[0] == 1u << BRR_TEX_LOD,
              "%s (%s): TEX lod R0, out 0xFF, unit 0, R2.xyzw", n, pol);
        return;
    }
    const uint16_t op = i == 3 ? BRR_OP_RCP : i == 5 ? BRR_OP_EXP : BRR_OP_LOG;
    const uint16_t reg = i == 3 ? 4 : 3;
    CHECK(a->op == op && a->flags == BRR_INS_SCALAR && a->dst.out == 1 && a->nsrc == 1 &&
              a->src[0].file == BRR_FILE_TEMP && a->src[0].index == reg && a->src[0].swz == IRS(0, 0, 0, 0) &&
              !a->src[0].mods && o->out_lanes[1] == 0xF,
          "%s (%s): R0.xyzw+o[1] from R%u.xxxx", n, pol, reg);
}

static void test_hw_vertex_words(void)
{
    static uint32_t store[STORE];
    for (uint32_t i = 0; i < 7; i++) {
        uint32_t w[4];
        brr_prog o;
        hw_encode(i, w);
        CHECK(!memcmp(w, k_hw[i].w, 16), "%s rebuilt bit for bit: %08x %08x %08x %08x", k_hw[i].name, w[0], w[1],
              w[2], w[3]);
        memset(store, 0, sizeof store);
        put(store, 10, k_hw[i].w);
        store[4 * 11 + 3] = 1; /* NOP + END */
        for (uint32_t f = VP_FIRST - 1; f <= VP_LAST; f++) {
            const brr_policy q = f < VP_FIRST ? brr_policy_default : flipped(f);
            const char* pol = f < VP_FIRST ? "default" : brr_policy_name(f);
            CHECK(dec(&o, store, 10, &q) == BRR_DECODE_OK, "%s (%s) decodes", k_hw[i].name, pol);
            if (o.nins)
                hw_check(i, &o, pol);
            if (f < VP_FIRST)
                CHECK(o.ambiguous == (i == 4 ? BRR_AMB(vp_txl_lod_w) : 0u), "%s: ambiguous %x", k_hw[i].name,
                      o.ambiguous);
            brr_prog_free(&o);
        }
    }
}

static void test_vp_operands(void)
{
    static uint32_t store[STORE];
    uint32_t w[4];
    brr_prog o;

    /* MAD with every modifier, one input and one constant shared by the sources that name them */
    enc(w, "vop", 4, "vtmp", 1, "vmask", 0xF, "stmp", 0x3F, "dst", 0x1F, "cond", TR, "sat", 1, "input", 3, "cidx",
        7, "src0", INP(SW(1, 2, 3, 0)) | NEG, "src1", CON(SW(0, 0, 0, 0)), "src2", INP(SW(3, 2, 1, 0)) | NEG, "abs0",
        1, "abs1", 1, "d0b23", 1, "end", 1, DONE);
    CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && o.nins == 2, "MAD decodes");
    if (o.nins == 2) {
        const brr_ins* a = &o.ins[0];
        CHECK(a->op == BRR_OP_MAD && a->hwop == 4 && a->nsrc == 3 && a->dst.file == BRR_FILE_TEMP &&
                  a->dst.index == 1 && a->dst.mask == 0xF && a->dst.sat == 1 && a->dst.out == 0xFF,
              "MAD R1.xyzw sat");
        CHECK(a->src[0].file == BRR_FILE_INPUT && a->src[0].index == 3 && a->src[0].swz == IRS(1, 2, 3, 0) &&
                  a->src[0].mods == (BRR_SRC_NEG | BRR_SRC_ABS),
              "src0 -|v[3].yzwx|");
        CHECK(a->src[1].file == BRR_FILE_CONST && a->src[1].index == 7 && a->src[1].swz == 0 &&
                  a->src[1].mods == BRR_SRC_ABS,
              "src1 |c[7].xxxx|");
        CHECK(a->src[2].file == BRR_FILE_INPUT && a->src[2].index == 3 && a->src[2].swz == IRS(3, 2, 1, 0) &&
                  a->src[2].mods == (BRR_SRC_NEG | BRR_SRC_ABS),
              "src2 -|v[3].wzyx| (abs from d0b23)");
        CHECK(o.inputs == 1u << 3 && o.vp_consts[0] == 1ull << 7 && o.temps == 1ull << 1 && !o.ambiguous,
              "tables of the MAD");
    }
    brr_prog_free(&o);

    /* every opcode row, typed from the sources and not from the decoder's table. The numbers are Mesa nvfx_shader.h's
     * NVFX_VP_INST_{VEC,SCA}_OP_* and envytools isa.rst's. vec_reads bit s is hardware source s: Mesa nvfx_vertprog.c
     * and RPCS3 VertexProgramDecompiler.cpp give ADD as src0 + src2, MAD all three, the dot products, DST, MIN, MAX and
     * the set-on ops src0 and src1, MOV, ARL, FRC, FLR and SSG src0 alone, SFL and STR none (constant 0 and 1); TXL
     * reads src0 and keeps its unit in src1's register bits, then gains a LOD operand. Every vector source is
     * unreplicated. The scalar unit reads src2 alone (RPCS3, Mesa), its first lane spread to all four except LIT's
     * vector (RPCS3 issue #19778 for RCP, EXP and LOG); 0x08 jumps through A[D0.24], 0x09-0x0B and 0x11-0x12 carry an
     * immediate target, and 0x11-0x12 test TRANSFORM_BRANCH_BITS (RPCS3 RSXVertexProgram.h BRA, BRI, CAL, CLI, BRB,
     * CLB). */
    static const uint8_t vec_op[32] = {
        BRR_OP_NOP, BRR_OP_MOV, BRR_OP_MUL, BRR_OP_ADD, BRR_OP_MAD, BRR_OP_DP3, BRR_OP_DPH, BRR_OP_DP4,
        BRR_OP_DST, BRR_OP_MIN, BRR_OP_MAX, BRR_OP_SLT, BRR_OP_SGE, BRR_OP_ARL, BRR_OP_FRC, BRR_OP_FLR,
        BRR_OP_SEQ, BRR_OP_SFL, BRR_OP_SGT, BRR_OP_SLE, BRR_OP_SNE, BRR_OP_STR, BRR_OP_SSG, BRR_OP_UNKNOWN,
        BRR_OP_UNKNOWN, BRR_OP_TEX, BRR_OP_UNKNOWN, BRR_OP_UNKNOWN, BRR_OP_UNKNOWN, BRR_OP_UNKNOWN, BRR_OP_UNKNOWN,
        BRR_OP_UNKNOWN};
    static const uint8_t vec_reads[32] = {0, 1, 3, 5, 7, 3, 3, 3, 3, 3, 3, 3, 3, 1, 1, 1,
                                          3, 0, 3, 3, 3, 0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0};
    static const uint8_t sca_op[32] = {
        BRR_OP_NOP, BRR_OP_MOV, BRR_OP_RCP, BRR_OP_RCC, BRR_OP_RSQ, BRR_OP_EXP, BRR_OP_LOG, BRR_OP_LIT,
        BRR_OP_JUMP_A, BRR_OP_JUMP, BRR_OP_CALL, BRR_OP_CALL, BRR_OP_RET, BRR_OP_LG2, BRR_OP_EX2, BRR_OP_SIN,
        BRR_OP_COS, BRR_OP_JUMP, BRR_OP_CALL, BRR_OP_UNKNOWN};
    for (uint32_t op = 1; op < 32; op++) {
        at(store, 0, "vop", op, "vtmp", 1, "vmask", 0xF, "src0", TMP(1, XYZW), "src1", TMP(2, XYZW), "src2",
           TMP(3, XYZW), "end", 1, DONE);
        memcpy(w, store, 16);
        CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && o.nins == 2 && o.ins[0].op == vec_op[op] &&
                  o.ins[0].hwop == op,
              "vector opcode %02x", op);
        if (o.nins == 2) {
            uint32_t j = 0, ok = 1;
            for (uint32_t s = 0; s < 3; s++) /* hardware source s holds R(s + 1) */
                if (vec_reads[op] >> s & 1) {
                    const brr_src* r = &o.ins[0].src[j++];
                    ok &= r->file == BRR_FILE_TEMP && r->index == s + 1 && r->swz == 0xE4 && !r->mods;
                }
            CHECK(ok && o.ins[0].nsrc == j + (op == 0x19), "vector opcode %02x reads sources %x", op, vec_reads[op]);
        }
        brr_prog_free(&o);
        const int flow = op >= 8 && op <= 0x12 && (op <= 0x0C || op >= 0x11);
        if (flow) /* the target overlays src2's high bits, the branch-bit test its low ones */
            at(store, 0, "sop", op, TGT(1), "bbit", 5, DONE);
        else
            at(store, 0, "sop", op, "stmp", 1, "smask", 0xF, "src2", TMP(3, SW(1, 2, 3, 0)), DONE);
        at(store, 1, "end", 1, DONE);
        const uint16_t sop = op >= 0x13 ? BRR_OP_UNKNOWN : sca_op[op];
        CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && o.ins[0].op == sop && o.ins[0].hwop == op &&
                  (o.ins[0].flags & BRR_INS_SCALAR),
              "scalar opcode %02x", op);
        if (o.nins && !flow && sop != BRR_OP_UNKNOWN)
            CHECK(o.ins[0].nsrc == 1 && o.ins[0].src[0].file == BRR_FILE_TEMP && o.ins[0].src[0].index == 3 &&
                      o.ins[0].src[0].swz == (op == 7 ? IRS(1, 2, 3, 0) : IRS(1, 1, 1, 1)),
                  "scalar opcode %02x reads src2 %s", op, op == 7 ? "as a vector" : "replicated");
        if (o.nins && flow) {
            const brr_ins* f = &o.ins[0];
            const int imm = sop == BRR_OP_JUMP || sop == BRR_OP_CALL;
            CHECK(f->target == (imm ? 1 : BRR_NONE) && f->branch_bit == (op >= 0x11 ? 5 : 0xFF) &&
                      f->nsrc == (op == 8) && (op != 8 || (f->src[0].file == BRR_FILE_ADDR && f->src[0].index == 0)),
                  "scalar opcode %02x: target %u, branch bit %u, %u sources", op, f->target, f->branch_bit, f->nsrc);
        }
        brr_prog_free(&o);
    }

    /* raw identity 0x1B is IR 0xE4; vmask x (field bit 3) is IR bit 0; temp 40 */
    enc(w, "vop", 1, "vtmp", 40, "vmask", MX, "stmp", 0x3F, "dst", 0x1F, "cond", TR, "src0", TMP(40, XYZW), "end", 1,
        DONE);
    CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && o.nins == 2 && o.ins[0].op == BRR_OP_MOV &&
              o.ins[0].dst.index == 40 && o.ins[0].dst.mask == 1 && o.ins[0].src[0].index == 40 &&
              o.ins[0].src[0].swz == 0xE4 && o.ins[0].nsrc == 1 && o.temps == 1ull << 40,
          "MOV R40.x, R40.xyzw");
    brr_prog_free(&o);

    /* ADD reads src0 and src2; the scalar op reads src2, its first swizzled lane, and keeps sat */
    at(store, 0, "vop", 3, "vtmp", 1, "vmask", MY | MW, "src0", TMP(1, XYZW), "src1", TMP(2, XYZW), "src2",
       TMP(3, XYZW), "sop", 2, "stmp", 5, "smask", 0xF, "sat", 1, "end", 1, DONE);
    memcpy(w, store, 16);
    CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && o.nins == 3, "ADD + RCP decode");
    if (o.nins == 3) {
        const brr_ins *a = &o.ins[0], *s = &o.ins[1];
        CHECK(a->op == BRR_OP_ADD && a->nsrc == 2 && a->src[0].index == 1 && a->src[1].index == 3 &&
                  a->src[2].file == BRR_FILE_NONE && a->dst.mask == (2 | 8) && (a->flags & BRR_INS_PAIR),
              "ADD R1.yw, R1, R3");
        CHECK(s->op == BRR_OP_RCP && s->flags == BRR_INS_SCALAR && s->nsrc == 1 && s->src[0].index == 3 &&
                  s->src[0].swz == 0 && s->dst.index == 5 && s->dst.sat == 1 && s->src[1].file == BRR_FILE_NONE,
              "RCP R5, R3.xxxx sat");
    }
    brr_prog_free(&o);

    /* the owner of o[] is D0.30: vector with 1, scalar with 0 */
    for (uint32_t vres = 0; vres < 2; vres++) {
        at(store, 0, "vop", 1, "vtmp", 1, "vmask", MX | MY, "sop", 2, "stmp", 2, "smask", MZ, "src0", TMP(4, XYZW),
           "src2", TMP(4, XYZW), "dst", 3, "vres", vres, "end", 1, DONE);
        memcpy(w, store, 16);
        CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && o.nins == 3, "vres %u decodes", vres);
        if (o.nins == 3)
            CHECK(o.ins[0].dst.index == 1 && o.ins[0].dst.out == (vres ? 3 : 0xFF) && o.ins[1].dst.index == 2 &&
                      o.ins[1].dst.out == (vres ? 0xFF : 3) && o.out_lanes[3] == (vres ? 3 : 4),
                  "vres %u owns o[3]", vres);
        brr_prog_free(&o);
    }

    /* constants: direct below 468, ZERO above, indexed keeps its base */
    const struct {
        uint32_t cidx, cin, asel, aswz, file;
    } cs[] = {{467, 0, 0, 0, BRR_FILE_CONST}, {468, 0, 0, 0, BRR_FILE_ZERO}, {1000, 0, 0, 0, BRR_FILE_ZERO},
              {5, 1, 1, 2, BRR_FILE_CONST},   {500, 1, 0, 0, BRR_FILE_CONST}};
    for (uint32_t i = 0; i < sizeof cs / sizeof cs[0]; i++) {
        at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0xF, "src0", CON(XYZW), "cidx", cs[i].cidx, "cin", cs[i].cin,
           "asel", cs[i].asel, "aswz", cs[i].aswz, "end", 1, DONE);
        memcpy(w, store, 16);
        CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && o.nins == 2, "c[%u] decodes", cs[i].cidx);
        if (o.nins != 2)
            continue;
        const brr_src* s = &o.ins[0].src[0];
        uint64_t any = 0;
        for (int k = 0; k < 8; k++)
            any |= o.vp_consts[k];
        CHECK(s->file == cs[i].file && s->index == cs[i].cidx, "c[%u] file %u", cs[i].cidx, s->file);
        if (cs[i].cin)
            CHECK((s->mods & BRR_SRC_INDEXED) && s->areg == cs[i].asel && s->acomp == cs[i].aswz && !any &&
                      (o.flags & BRR_PF_CONST_INDEXED) && (o.flags & BRR_PF_ADDR),
                  "c[A%u.%u+%u] indexed", cs[i].asel, cs[i].aswz, cs[i].cidx);
        else if (cs[i].file == BRR_FILE_CONST)
            CHECK(o.vp_consts[467 >> 6] == 1ull << (467 & 63) && !(o.flags & BRR_PF_CONST_INDEXED), "c[467] marked");
        else
            CHECK(!any && !s->mods, "c[%u] reads zero and is not marked", cs[i].cidx);
        brr_prog_free(&o);
    }

    /* indexed input: every input is needed */
    at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0xF, "src0", INP(XYZW), "input", 2, "iin", 1, "asel", 1, "aswz", 3,
       "end", 1, DONE);
    memcpy(w, store, 16);
    CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && o.nins == 2 && o.ins[0].src[0].file == BRR_FILE_INPUT &&
              o.ins[0].src[0].index == 2 && (o.ins[0].src[0].mods & BRR_SRC_INDEXED) && o.ins[0].src[0].areg == 1 &&
              o.ins[0].src[0].acomp == 3 && o.inputs == 0xFFFF && (o.flags & BRR_PF_ADDR),
          "v[A1.w+2]");
    brr_prog_free(&o);

    /* a read type-0 source is INVALID, an unread one is not */
    for (uint32_t k = 0; k < 2; k++) {
        at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0xF, k ? "src1" : "src0", 0, "end", 1, DONE);
        memcpy(w, store, 16);
        CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && !(o.flags & BRR_PF_INVALID) == (k == 1),
              "type 0 in src%u: INVALID %d", k, !(o.flags & BRR_PF_INVALID));
        brr_prog_free(&o);
    }

    /* TXL's unit is D2 bits 8-9 (src1's register bits 0-1); bits 10-13 have no known meaning */
    for (uint32_t reg = 3; reg <= 6; reg += 3) {
        at(store, 0, "vop", 0x19, "vtmp", 1, "vmask", 0xF, "src0", TMP(2, XYZW), "src1", TMP(reg, XYZW), "end", 1,
           DONE);
        memcpy(w, store, 16);
        CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && o.ins[0].tex_unit == (reg & 3) &&
                  o.tex_units == 1u << (reg & 3) && !(o.flags & BRR_PF_DOUBTFUL) == (reg == 3),
              "TXL src1 register %u", reg);
        brr_prog_free(&o);
    }

    /* o[20] is INVALID */
    at(store, 0, "vop", 1, "vmask", 0xF, "vres", 1, "dst", 20, "end", 1, DONE);
    memcpy(w, store, 16);
    CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && (o.flags & BRR_PF_INVALID) && o.ins[0].dst.out == 20,
          "o[20] INVALID");
    brr_prog_free(&o);

    /* D0 bits 28 and 31 have no known meaning */
    for (uint32_t k = 0; k < 2; k++) {
        at(store, 0, k ? "d0b31" : "d0b28", 1, "end", 1, DONE);
        memcpy(w, store, 16);
        CHECK(dec_one(&o, store, w, NULL) == BRR_DECODE_OK && (o.flags & BRR_PF_DOUBTFUL), "d0b%s DOUBTFUL",
              k ? "31" : "28");
        brr_prog_free(&o);
    }
}

static void test_vp_flow(void)
{
    static uint32_t store[STORE];
    brr_prog o, a;
    const brr_ins* in;

    /* forward conditional BRI: both successors, LABEL on the target */
    memset(store, 0, sizeof store);
    at(store, 0, "sop", 9, "ctest", 1, "cond", GT, "ccswz", SW(0, 0, 0, 0), TGT(3), DONE);
    at(store, 1, "vop", 1, "vtmp", 1, "vmask", 0xF, "end", 1, DONE);
    at(store, 3, "vop", 1, "vtmp", 2, "vmask", 0xF, "end", 1, DONE);
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && o.nslots == 3 && o.nins == 5, "BRI GT decodes");
    if (o.nins == 5) {
        in = o.ins;
        CHECK(o.slot_of[2] == 3 && in[0].op == BRR_OP_JUMP && in[0].hwop == 9 && in[0].target == 3 &&
                  in[0].pred.cond == GT && in[0].pred.swz == 0 && in[0].branch_bit == 0xFF &&
                  in[3].op == BRR_OP_MOV && in[3].dst.index == 2 && (in[3].flags & BRR_INS_LABEL) &&
                  !(in[1].flags & BRR_INS_LABEL) && o.entry == 0,
              "JUMP (GT.xxxx) -> @3");
        CHECK(o.flags == (BRR_PF_FLOW | BRR_PF_GOTO | BRR_PF_CC) && !o.ambiguous, "BRI flags %x amb %x", o.flags,
              o.ambiguous);
    }
    brr_prog_free(&o);

    /* CAL and RET: LABEL on the return site; 0x0A and 0x0B are both CALL */
    for (uint32_t op = 0x0A; op <= 0x0B; op++) {
        memset(store, 0, sizeof store);
        at(store, 0, "sop", op, TGT(4), DONE);
        at(store, 1, "vop", 1, "vtmp", 1, "vmask", 0xF, "end", 1, DONE);
        at(store, 4, "vop", 1, "vtmp", 2, "vmask", 0xF, DONE);
        at(store, 5, "sop", 0x0C, DONE);
        CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && o.nslots == 4 && o.nins == 5, "CAL %x decodes", op);
        if (o.nins == 5) {
            in = o.ins;
            CHECK(in[0].op == BRR_OP_CALL && in[0].hwop == op && in[0].target == 3 &&
                      (in[1].flags & BRR_INS_LABEL) && (in[3].flags & BRR_INS_LABEL) && in[4].op == BRR_OP_RET &&
                      in[4].target == BRR_NONE && in[2].op == BRR_OP_END,
                  "CALL -> @3, return site @1, RET");
        }
        brr_prog_free(&o);
    }

    /* a backward loop: the visited set ends the walk */
    memset(store, 0, sizeof store);
    at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0xF, DONE);
    at(store, 1, "sop", 9, "ctest", 1, "cond", NE, TGT(0), DONE);
    at(store, 2, "end", 1, DONE);
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && o.nslots == 3 && o.nins == 3 && o.ins[1].target == 0 &&
              (o.ins[0].flags & BRR_INS_LABEL),
          "backward loop");
    brr_prog_free(&o);

    /* entry not at the lowest slot */
    memset(store, 0, sizeof store);
    at(store, 5, "sop", 9, TGT(2), DONE);
    at(store, 2, "end", 1, DONE);
    CHECK(dec(&o, store, 5, NULL) == BRR_DECODE_OK && o.nslots == 2 && o.slot_of[0] == 2 && o.nins == 2 &&
              o.entry == 1 && o.ins[1].target == 0 && o.ins[0].op == BRR_OP_END && o.start == 5,
          "entry at slot 5 above slot 2");
    brr_prog_free(&o);

    /* targets and starts outside the store */
    memset(store, 0, sizeof store);
    at(store, 0, "sop", 9, TGT(600), DONE);
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_BAD_TARGET, "target 600");
    const uint32_t bad[] = {544, 1023, 0xFFFFFFFFu};
    for (int i = 0; i < 3; i++)
        CHECK(dec(&o, store, bad[i], NULL) == BRR_DECODE_BAD_START, "start %u", bad[i]);

    /* no END from slot 540: an implicit END after 4 slots */
    memset(store, 0, sizeof store);
    CHECK(dec(&o, store, 540, NULL) == BRR_DECODE_OK && o.nslots == 4 && o.nins == 1 &&
              o.ins[0].op == BRR_OP_END && o.ins[0].slot == 3 && o.flags == BRR_PF_NO_END,
          "implicit END at 543");
    brr_prog_free(&o);

    /* unknown opcodes count only when reached */
    memset(store, 0, sizeof store);
    at(store, 0, "end", 1, DONE);
    at(store, 1, "vop", 0x1F, "sop", 0x1F, "end", 1, DONE);
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && !(o.flags & BRR_PF_UNKNOWN), "unreached unknown");
    brr_prog_free(&o);
    CHECK(dec(&o, store, 1, NULL) == BRR_DECODE_OK && (o.flags & BRR_PF_UNKNOWN) && o.nins == 3 &&
              o.ins[0].op == BRR_OP_UNKNOWN && o.ins[0].hwop == 0x1F && !o.ins[0].flags &&
              o.ins[1].op == BRR_OP_UNKNOWN && o.ins[1].flags == BRR_INS_SCALAR,
          "reached unknown");
    brr_prog_free(&o);

    /* BRB and CLB test TRANSFORM_BRANCH_BITS and ignore CC */
    for (uint32_t op = 0x11; op <= 0x12; op++) {
        memset(store, 0, sizeof store);
        at(store, 0, "sop", op, "ctest", 1, "cond", EQ, "bbit", 5, "bif", 1, TGT(2), DONE);
        at(store, 1, "end", 1, DONE);
        at(store, 2, "end", 1, DONE);
        CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && o.nslots == 3 &&
                  o.ins[0].op == (op == 0x11 ? BRR_OP_JUMP : BRR_OP_CALL) && o.ins[0].branch_bit == 5 &&
                  o.ins[0].branch_if == 1 && o.ins[0].pred.cond == BRR_COND_TR &&
                  (o.flags & BRR_PF_BRANCH_BITS) && !(o.flags & BRR_PF_CC),
              "branch-bit op %x", op);
        brr_prog_free(&o);
    }

    /* 0x08 jumps through A: the walk is incomplete */
    memset(store, 0, sizeof store);
    at(store, 0, "sop", 8, "asel", 1, "aswz", 2, DONE);
    at(store, 1, "end", 1, DONE);
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && o.nins == 2 && o.ins[0].op == BRR_OP_JUMP_A &&
              o.ins[0].target == BRR_NONE && o.ins[0].nsrc == 1 && o.ins[0].src[0].file == BRR_FILE_ADDR &&
              o.ins[0].src[0].index == 1 && o.ins[0].src[0].acomp == 2 &&
              (o.flags & (BRR_PF_INDIRECT | BRR_PF_ADDR | BRR_PF_FLOW)) ==
                  (BRR_PF_INDIRECT | BRR_PF_ADDR | BRR_PF_FLOW),
          "JUMP_A A1.z");
    brr_prog_free(&o);

    /* 544 unconditional jumps in a ring end the walk */
    memset(store, 0, sizeof store);
    for (uint32_t s = 0; s < BRR_VP_SLOTS; s++)
        at(store, s, "sop", 9, TGT((s + 1) % BRR_VP_SLOTS), DONE);
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && o.nslots == BRR_VP_SLOTS && o.nins == BRR_VP_SLOTS &&
              !(o.flags & BRR_PF_NO_END),
          "ring of 544 jumps");
    for (uint32_t i = 0; i < o.nins; i++)
        CHECK(o.ins[i].op == BRR_OP_JUMP && o.ins[i].target == (i + 1) % BRR_VP_SLOTS, "ring jump %u", i);
    brr_prog_free(&o);

    /* vp_target_bit9: d0b23 is target bit 9 */
    memset(store, 0, sizeof store);
    at(store, 0, "sop", 9, TGT(532), DONE);
    at(store, 532, "end", 1, DONE);
    at(store, 20, "end", 1, DONE);
    const brr_policy nobit9 = flipped(FIELD(vp_target_bit9));
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && o.nslots == 2 && o.slot_of[1] == 532 &&
              (o.ambiguous & BRR_AMB(vp_target_bit9)),
          "bit 9: 532");
    CHECK(dec(&a, store, 0, &nobit9) == BRR_DECODE_OK && a.nslots == 2 && a.slot_of[1] == 20 &&
              (a.ambiguous & BRR_AMB(vp_target_bit9)),
          "no bit 9: 20");
    brr_prog_free(&o);
    brr_prog_free(&a);
    at(store, 0, "sop", 9, TGT(612), DONE);
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_BAD_TARGET, "612");
    CHECK(dec(&o, store, 0, &nobit9) == BRR_DECODE_OK && o.slot_of[1] == 100, "100 without bit 9");
    brr_prog_free(&o);
    at(store, 0, "sop", 9, TGT(20), DONE);
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && !(o.ambiguous & BRR_AMB(vp_target_bit9)), "bit 9 clear");
    brr_prog_free(&o);

    /* vp_end_branch: a taken branch in an END slot */
    memset(store, 0, sizeof store);
    at(store, 0, "sop", 9, TGT(5), "end", 1, DONE);
    at(store, 5, "vop", 1, "vtmp", 1, "vmask", 0xF, "end", 1, DONE);
    const brr_policy endbr = flipped(FIELD(vp_end_branch));
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && o.nslots == 1 && o.nins == 1 && o.ins[0].op == BRR_OP_END &&
              (o.ambiguous & BRR_AMB(vp_end_branch)),
          "END ends the program");
    CHECK(dec(&a, store, 0, &endbr) == BRR_DECODE_OK && a.nslots == 2 && a.nins == 4 &&
              a.ins[0].op == BRR_OP_JUMP && a.ins[0].target == 2 && a.ins[1].op == BRR_OP_END,
          "the branch continues");
    brr_prog_free(&o);
    brr_prog_free(&a);

    /* vp_branch_test: flow ops test COND with D0.13 clear */
    memset(store, 0, sizeof store);
    at(store, 0, "sop", 9, "cond", EQ, TGT(2), DONE);
    at(store, 1, "end", 1, DONE);
    at(store, 2, "end", 1, DONE);
    const brr_policy notest = flipped(FIELD(vp_branch_test));
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && o.nslots == 3 && o.ins[0].pred.cond == EQ &&
              (o.ambiguous & BRR_AMB(vp_branch_test)),
          "BRI EQ test 0: two successors");
    CHECK(dec(&a, store, 0, &notest) == BRR_DECODE_OK && a.nslots == 2 && a.ins[0].pred.cond == BRR_COND_TR,
          "unconditional: one");
    brr_prog_free(&o);
    brr_prog_free(&a);
    at(store, 0, "sop", 9, TGT(2), DONE);
    CHECK(dec(&o, store, 0, NULL) == BRR_DECODE_OK && !o.ambiguous, "BRI TR: no ambiguity");
    brr_prog_free(&o);
}

/* Decodes under the default and with field f flipped: the field's ambiguity bit is set and the IR differs. */
static void pol_pair(const uint32_t* store, uint32_t start, uint32_t f, brr_prog* d, brr_prog* a)
{
    const brr_policy q = flipped(f);
    CHECK(dec(d, store, start, NULL) == BRR_DECODE_OK && (d->ambiguous & (1u << f)), "%s: bit set (amb %x)",
          brr_policy_name(f), d->ambiguous);
    CHECK(dec(a, store, start, &q) == BRR_DECODE_OK && ir_differs(d, a), "%s: the other choice differs",
          brr_policy_name(f));
}

static void pol_clear(const uint32_t* store, uint32_t start, uint32_t f)
{
    brr_prog o;
    CHECK(dec(&o, store, start, NULL) == BRR_DECODE_OK && !(o.ambiguous & (1u << f)), "%s: control leaves it clear",
          brr_policy_name(f));
    brr_prog_free(&o);
}

static void test_policies(void)
{
    static uint32_t store[STORE];
    const brr_policy* p = &brr_policy_default;
    brr_prog d, a;
    CHECK(p->vp_cc_rule == BRR_VPCC_RPCS3 && p->vp_test_scalar == 1 && p->vp_fl_drops == 0 &&
              p->vp_branch_test == 1 && p->vp_any_lane == 1 && p->vp_target_bit9 == 1 && p->vp_target_rel == 0 &&
              p->vp_snapshot == 0 && p->vp_end_branch == 0 && p->vp_sca_mov_rep == 1 && p->vp_vec_dual == 1 &&
              p->vp_vec_mask0_all == 0 && p->vp_txl_lod_w == 0 && p->vp_txl_out == 0 && p->vp_arl_d024 == 0,
          "VP defaults pinned");

    /* a plain program depends on nothing */
    memset(store, 0, sizeof store);
    at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0xF, "end", 1, DONE);
    CHECK(dec(&d, store, 0, NULL) == BRR_DECODE_OK && !d.ambiguous && !d.flags, "control program");
    brr_prog_free(&d);
    for (uint32_t f = VP_FIRST; f <= VP_LAST; f++)
        pol_clear(store, 0, f);

    /* vp_cc_rule (a): CC-only MOVC with bits 14+29 under both rules */
    at(store, 0, "vop", 1, "vmask", 0xF, "d0b14", 1, "d0b29", 1, "end", 1, DONE);
    {
        const brr_policy q = flipped(FIELD(vp_cc_rule));
        CHECK(dec(&d, store, 0, NULL) == BRR_DECODE_OK && d.ins[0].dst.cc == 1 && !d.ambiguous, "(a) default CC");
        CHECK(dec(&a, store, 0, &q) == BRR_DECODE_OK && a.ins[0].dst.cc == 1 && !a.ambiguous, "(a) ENVY CC");
        brr_prog_free(&d);
        brr_prog_free(&a);
    }
    /* (b) no temp, the scalar unit owns o[1], no bits: CC by default only */
    at(store, 0, "vop", 1, "vmask", 0xF, "vres", 0, "dst", 1, "ccsel", 1, "end", 1, DONE);
    pol_pair(store, 0, FIELD(vp_cc_rule), &d, &a);
    CHECK(d.nins == 2 && d.ins[0].dst.cc == 2 && d.ins[0].dst.out == 0xFF && d.ins[0].dst.file == BRR_FILE_NONE &&
              (d.flags & BRR_PF_CC) && a.nins == 1,
          "(b) CC1 by default, nothing under ENVY");
    brr_prog_free(&d);
    brr_prog_free(&a);
    /* (c) MOVC R0 with bits 14+29 */
    at(store, 0, "vop", 1, "vtmp", 0, "vmask", 0xF, "d0b14", 1, "d0b29", 1, "end", 1, DONE);
    pol_pair(store, 0, FIELD(vp_cc_rule), &d, &a);
    CHECK(d.ins[0].dst.cc == 0 && a.ins[0].dst.cc == 1, "(c) no CC by default, CC under ENVY");
    brr_prog_free(&d);
    brr_prog_free(&a);
    /* (d) scalar RCPC R0 with bit 14 only */
    at(store, 0, "sop", 2, "stmp", 0, "smask", 0xF, "d0b14", 1, "end", 1, DONE);
    pol_pair(store, 0, FIELD(vp_cc_rule), &d, &a);
    CHECK(d.ins[0].dst.cc == 0 && a.ins[0].dst.cc == 1, "(d) scalar CC under ENVY only");
    brr_prog_free(&d);
    brr_prog_free(&a);

    /* vp_test_scalar */
    at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0xF, "sop", 2, "stmp", 2, "smask", 0xF, "ctest", 1, "cond", GT,
       "ccswz", SW(0, 0, 0, 0), "end", 1, DONE);
    pol_pair(store, 0, FIELD(vp_test_scalar), &d, &a);
    CHECK(d.nins == 3 && d.ins[1].pred.cond == GT && d.ins[1].pred.swz == 0 && a.ins[1].pred.cond == BRR_COND_TR &&
              d.ins[0].pred.cond == GT && a.ins[0].pred.cond == GT,
          "scalar predicated by default only, vector always");
    brr_prog_free(&d);
    brr_prog_free(&a);
    at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0xF, "sop", 2, "stmp", 2, "smask", 0xF, "cond", GT, "end", 1, DONE);
    pol_clear(store, 0, FIELD(vp_test_scalar));

    /* vp_fl_drops */
    at(store, 0, "vop", 1, "vtmp", 0, "vmask", 0xF, "cond", FL, "end", 1, DONE);
    pol_pair(store, 0, FIELD(vp_fl_drops), &d, &a);
    CHECK(d.nins == 2 && d.ins[0].op == BRR_OP_MOV && d.ins[0].pred.cond == BRR_COND_TR && a.nins == 1,
          "FL with test 0 writes by default");
    brr_prog_free(&d);
    brr_prog_free(&a);
    memset(store, 0, sizeof store);
    put(store, 0, k_hw[3].w);
    store[7] = 1;
    pol_clear(store, 0, FIELD(vp_fl_drops));

    /* vp_any_lane */
    memset(store, 0, sizeof store);
    at(store, 0, "sop", 9, "ctest", 1, "cond", GT, "ccswz", SW(3, 2, 1, 0), TGT(2), DONE);
    at(store, 1, "end", 1, DONE);
    at(store, 2, "end", 1, DONE);
    pol_pair(store, 0, FIELD(vp_any_lane), &d, &a);
    CHECK(d.ins[0].pred.swz == IRS(3, 2, 1, 0) && a.ins[0].pred.swz == IRS(3, 3, 3, 3), "GT.wzyx folds to .wwww");
    brr_prog_free(&d);
    brr_prog_free(&a);
    at(store, 0, "sop", 9, "ctest", 1, "cond", GT, "ccswz", SW(0, 0, 0, 0), TGT(2), DONE);
    pol_clear(store, 0, FIELD(vp_any_lane));

    /* vp_target_rel */
    memset(store, 0, sizeof store);
    at(store, 100, "sop", 9, TGT(105), DONE);
    at(store, 105, "end", 1, DONE);
    at(store, 205, "end", 1, DONE);
    pol_pair(store, 100, FIELD(vp_target_rel), &d, &a);
    CHECK(d.nslots == 2 && d.slot_of[1] == 105 && a.nslots == 2 && a.slot_of[1] == 205, "105 absolute, 205 relative");
    brr_prog_free(&d);
    brr_prog_free(&a);
    at(store, 0, "sop", 9, TGT(105), DONE);
    pol_clear(store, 0, FIELD(vp_target_rel));

    /* vp_snapshot: the scalar op reads the vector op's temp */
    memset(store, 0, sizeof store);
    at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0xF, "sop", 2, "stmp", 2, "smask", 0xF, "src2", TMP(1, SW(0, 0, 0, 0)),
       "end", 1, DONE);
    {
        const brr_policy q = flipped(FIELD(vp_snapshot));
        CHECK(dec(&d, store, 0, NULL) == BRR_DECODE_OK && d.nins == 3 &&
                  d.ins[0].flags == BRR_INS_PAIR && (d.ambiguous & BRR_AMB(vp_snapshot)),
              "vp_snapshot: PAIR, AMB set");
        CHECK(dec(&a, store, 0, &q) == BRR_DECODE_OK && a.ins[0].flags == (BRR_INS_PAIR | BRR_INS_SNAPSHOT),
              "vp_snapshot: SNAPSHOT under the alternative");
        brr_prog_free(&d);
        brr_prog_free(&a);
    }
    at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0xF, "sop", 2, "stmp", 2, "smask", 0xF, "src2", TMP(2, SW(0, 0, 0, 0)),
       "end", 1, DONE);
    pol_clear(store, 0, FIELD(vp_snapshot));
    at(store, 0, "vop", 1, "vtmp", 1, "vmask", MY, "sop", 2, "stmp", 2, "smask", 0xF, "src2", TMP(1, SW(0, 0, 0, 0)),
       "end", 1, DONE);
    pol_clear(store, 0, FIELD(vp_snapshot)); /* reads R1.x, the vector op writes R1.y only */

    /* vp_snapshot with a flow op: the vector op writes the CC0 a co-issued BRI tests, or the A1.z JUMP_A reads */
    memset(store, 0, sizeof store);
    at(store, 1, "end", 1, DONE);
    at(store, 2, "end", 1, DONE);
    for (int k = 0; k < 2; k++) {
        const brr_policy q = flipped(FIELD(vp_snapshot));
        if (k)
            at(store, 0, "vop", 0x0D, "vtmp", 1, "vmask", MZ, "sop", 8, "asel", 1, "aswz", 2, DONE);
        else
            at(store, 0, "vop", 1, "vmask", 0xF, "d0b14", 1, "sop", 9, "ctest", 1, "cond", GT, TGT(2), DONE);
        CHECK(dec(&d, store, 0, NULL) == BRR_DECODE_OK && d.nins >= 3 &&
                  d.ins[0].op == (k ? BRR_OP_ARL : BRR_OP_MOV) && d.ins[1].op == (k ? BRR_OP_JUMP_A : BRR_OP_JUMP) &&
                  d.ins[0].flags == BRR_INS_PAIR && (d.ambiguous & BRR_AMB(vp_snapshot)),
              "vp_snapshot %s: PAIR, AMB set (amb %x)", k ? "ARL + JUMP_A" : "MOVC0 + BRI", d.ambiguous);
        CHECK(dec(&a, store, 0, &q) == BRR_DECODE_OK && a.nins >= 1 &&
                  a.ins[0].flags == (BRR_INS_PAIR | BRR_INS_SNAPSHOT),
              "vp_snapshot %s: SNAPSHOT under the alternative", k ? "ARL + JUMP_A" : "MOVC0 + BRI");
        brr_prog_free(&d);
        brr_prog_free(&a);
    }
    at(store, 0, "vop", 0x0D, "vtmp", 1, "vmask", MZ, "sop", 8, "asel", 1, "aswz", 0, DONE);
    pol_clear(store, 0, FIELD(vp_snapshot)); /* JUMP_A reads A1.x, ARL writes A1.z only */
    at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0xF, "sop", 9, "ctest", 1, "cond", GT, TGT(2), DONE);
    pol_clear(store, 0, FIELD(vp_snapshot)); /* the vector op writes R1, not CC */

    /* vp_end_branch control: a branch in a slot without END */
    memset(store, 0, sizeof store);
    at(store, 0, "sop", 9, TGT(5), DONE);
    at(store, 5, "end", 1, DONE);
    pol_clear(store, 0, FIELD(vp_end_branch));

    /* vp_sca_mov_rep */
    at(store, 0, "sop", 1, "stmp", 0, "smask", 0xF, "src2", TMP(4, XYZW), "end", 1, DONE);
    pol_pair(store, 0, FIELD(vp_sca_mov_rep), &d, &a);
    CHECK(d.ins[0].src[0].swz == 0 && a.ins[0].src[0].swz == 0xE4, "SCA MOV R4.xyzw replicates x by default");
    brr_prog_free(&d);
    brr_prog_free(&a);
    at(store, 0, "sop", 2, "stmp", 0, "smask", 0xF, "src2", TMP(4, XYZW), "end", 1, DONE);
    pol_clear(store, 0, FIELD(vp_sca_mov_rep));

    /* vp_vec_dual */
    at(store, 0, "vop", 1, "vtmp", 1, "vres", 1, "dst", 1, "vmask", 0xF, "end", 1, DONE);
    pol_pair(store, 0, FIELD(vp_vec_dual), &d, &a);
    CHECK(d.ins[0].dst.file == BRR_FILE_TEMP && d.ins[0].dst.index == 1 && d.ins[0].dst.out == 1 &&
              a.ins[0].dst.file == BRR_FILE_NONE && a.ins[0].dst.out == 1,
          "R1+o[1] by default, o[1] only otherwise");
    brr_prog_free(&d);
    brr_prog_free(&a);
    memset(store, 0, sizeof store);
    put(store, 0, k_hw[4].w);
    store[7] |= 1;
    pol_clear(store, 0, FIELD(vp_vec_dual));
    pol_clear(store, 0, FIELD(vp_txl_out));

    /* vp_vec_mask0_all */
    memset(store, 0, sizeof store);
    at(store, 0, "vop", 1, "vtmp", 1, "vmask", 0, "end", 1, DONE);
    pol_pair(store, 0, FIELD(vp_vec_mask0_all), &d, &a);
    CHECK(d.nins == 1 && a.nins == 2 && a.ins[0].dst.index == 1 && a.ins[0].dst.mask == 0xF,
          "mask 0 writes nothing by default, R1.xyzw otherwise");
    brr_prog_free(&d);
    brr_prog_free(&a);
    put(store, 0, k_hw[2].w);
    store[3] |= 1;
    pol_clear(store, 0, FIELD(vp_vec_mask0_all));
    {
        const brr_policy q = flipped(FIELD(vp_vec_mask0_all));
        CHECK(dec(&a, store, 0, &q) == BRR_DECODE_OK && a.nins == 1, "SCA MOV #0 writes nothing under both");
        brr_prog_free(&a);
    }

    /* vp_txl_lod_w: the hardware TXL word */
    memset(store, 0, sizeof store);
    put(store, 0, k_hw[4].w);
    store[3] |= 1;
    pol_pair(store, 0, FIELD(vp_txl_lod_w), &d, &a);
    CHECK(d.ins[0].src[1].file == BRR_FILE_ZERO && a.ins[0].src[1].file == BRR_FILE_TEMP &&
              a.ins[0].src[1].index == 2 && a.ins[0].src[1].swz == IRS(3, 3, 3, 3),
          "LOD zero by default, R2.wwww otherwise");
    brr_prog_free(&d);
    brr_prog_free(&a);

    /* vp_txl_out: TXL with no temp */
    at(store, 0, "vop", 0x19, "vres", 1, "dst", 1, "vmask", 0xF, "src0", TMP(2, XYZW), "src1", TMP(0, XYZW), "end", 1,
       DONE);
    pol_pair(store, 0, FIELD(vp_txl_out), &d, &a);
    CHECK(d.nins == 1 && a.nins == 2 && a.ins[0].op == BRR_OP_TEX && a.ins[0].dst.out == 1 &&
              a.ins[0].dst.file == BRR_FILE_NONE,
          "no IR by default, o[1] otherwise");
    brr_prog_free(&d);
    brr_prog_free(&a);

    /* vp_arl_d024 */
    at(store, 0, "vop", 0x0D, "vtmp", 1, "asel", 0, "vmask", MX, "end", 1, DONE);
    pol_pair(store, 0, FIELD(vp_arl_d024), &d, &a);
    CHECK(d.ins[0].op == BRR_OP_ARL && d.ins[0].dst.file == BRR_FILE_ADDR && d.ins[0].dst.index == 1 &&
              a.ins[0].dst.index == 0 && (d.flags & BRR_PF_ADDR) && !(d.flags & BRR_PF_INVALID),
          "ARL A1 by default, A0 otherwise");
    brr_prog_free(&d);
    brr_prog_free(&a);
    at(store, 0, "vop", 0x0D, "vtmp", 5, "vmask", MX, "end", 1, DONE);
    CHECK(dec(&d, store, 0, NULL) == BRR_DECODE_OK && (d.flags & BRR_PF_INVALID), "ARL A5 INVALID");
    brr_prog_free(&d);
    at(store, 0, "vop", 0x0D, "vtmp", 0, "asel", 0, "vmask", MX, "end", 1, DONE);
    pol_clear(store, 0, FIELD(vp_arl_d024));
}

/* The VP canon body: rebased to the lowest reached slot, targets moved out of the words. */
static void test_vp_identity(void)
{
    static uint32_t store[STORE];
    brr_prog o[4];
    for (int k = 0; k < 2; k++) {
        const uint32_t b = k ? 300 : 0;
        memset(store, 0, sizeof store);
        at(store, b + 0, "vop", 1, "vtmp", 1, "vmask", 0xF, DONE);
        at(store, b + 1, "sop", 9, "ctest", 1, "cond", GT, TGT(b + 3), DONE);
        at(store, b + 2, "vop", 1, "vtmp", 2, "vmask", 0xF, "end", 1, DONE);
        at(store, b + 3, "end", 1, DONE);
        CHECK(dec(&o[k], store, b, NULL) == BRR_DECODE_OK, "identity program at %u", b);
        if (k) {
            CHECK(dec(&o[2], store, b + 1, NULL) == BRR_DECODE_OK, "second entry");
            at(store, 5, "vop", 1, "vtmp", 9, DONE); /* unreached */
            CHECK(dec(&o[3], store, b, NULL) == BRR_DECODE_OK, "unreached slot changed");
        }
    }
    CHECK(o[0].id == o[1].id && o[0].ncanon == o[1].ncanon && !memcmp(o[0].canon, o[1].canon, o[0].ncanon * 4),
          "slot 0 and slot 300 give one id");
    CHECK(o[2].id != o[1].id, "another start into the same code gives another id");
    CHECK(o[3].id == o[1].id, "an unreached slot does not count");
    for (int k = 0; k < 4; k++)
        brr_prog_free(&o[k]);

    /* the same reached slots with another target */
    for (int k = 0; k < 2; k++) {
        memset(store, 0, sizeof store);
        at(store, 1, "sop", 9, "ctest", 1, "cond", GT, TGT(k ? 2 : 3), DONE);
        at(store, 3, "end", 1, DONE);
        CHECK(dec(&o[k], store, 0, NULL) == BRR_DECODE_OK && o[k].nslots == 4, "target %d", k ? 2 : 3);
    }
    CHECK(o[0].id != o[1].id, "another target gives another id");
    brr_prog_free(&o[0]);
    brr_prog_free(&o[1]);

    /* moved across slot 512, where the target needs bit 9 */
    for (int k = 0; k < 2; k++) {
        const uint32_t b = k ? 520 : 0;
        memset(store, 0, sizeof store);
        at(store, b, "sop", 9, TGT(b + 10), DONE);
        at(store, b + 10, "end", 1, DONE);
        CHECK(dec(&o[k], store, b, NULL) == BRR_DECODE_OK, "program at %u", b);
    }
    CHECK(o[0].id == o[1].id, "a target past 511 rebases too");
    brr_prog_free(&o[0]);
    brr_prog_free(&o[1]);

    /* ADD reads src2, whose swizzle, negate and abs bits hold the co-issued BRI's target: moved, it reads another
     * operand, so it is another program */
    for (int k = 0; k < 2; k++) {
        const uint32_t b = k ? 300 : 0;
        memset(store, 0, sizeof store);
        at(store, b, "vop", 3, "vtmp", 1, "vmask", 0xF, "src0", TMP(1, XYZW), "src2", TMP(2, XYZW), "sop", 9,
           TGT(b + 3), DONE);
        at(store, b + 3, "end", 1, DONE);
        CHECK(dec(&o[k], store, b, NULL) == BRR_DECODE_OK && o[k].nins == 3 && o[k].ins[0].op == BRR_OP_ADD,
              "ADD + BRI at %u", b);
    }
    CHECK(o[0].nins == 3 && o[1].nins == 3 && o[0].ins[0].src[1].swz != o[1].ins[0].src[1].swz,
          "the ADD's src2 moves with the target");
    CHECK(o[0].id != o[1].id, "an ADD that reads the target bits gives another id when moved");
    brr_prog_free(&o[0]);
    brr_prog_free(&o[1]);

    /* The same words entered at another slot: the absolute target lands elsewhere in the program, so the rebased
     * target must reach the canon even when the words keep it for the ADD's src2 */
    memset(store, 0, sizeof store);
    for (uint32_t k = 0; k < 2; k++) {
        const uint32_t b = k * 3;
        at(store, b, "vop", 3, "vtmp", 1, "vmask", 0xF, "src0", TMP(1, XYZW), "src2", TMP(2, XYZW), "sop", 9,
           "cond", 4, TGT(5), DONE);
        for (uint32_t i = 1; i < 10; i++)
            at(store, b + i, "vop", 1, "vtmp", i, "vmask", 0xF, "src0", TMP(1, XYZW), DONE);
        at(store, b + 10, "end", 1, DONE);
        CHECK(dec(&o[k], store, b, NULL) == BRR_DECODE_OK && o[k].nslots == 11, "ADD + BRI GT entered at %u", b);
        memset(store, 0, sizeof store);
    }
    CHECK(o[0].id != o[1].id, "one target, two landing places, two ids");
    brr_prog_free(&o[0]);
    brr_prog_free(&o[1]);
}

static void random_slot(uint32_t w[4])
{
    for (int k = 0; k < 4; k++)
        w[k] = test_rand();
    enc_vp(w, "end", test_rand() % 8 == 0);
    if (test_rand() & 1) /* targets past 543 end the decode, so keep most of them low */
        enc_vp(w, "d0b23", 0);
}

static void decode_both(const uint32_t* store, uint32_t start)
{
    const brr_policy q = flipped(VP_FIRST + test_rand() % (VP_LAST - VP_FIRST + 1));
    for (int k = 0; k < 2; k++) {
        brr_prog o, o2;
        const int r = dec(&o, store, start, k ? &q : NULL);
        CHECK(r == BRR_DECODE_OK || r == BRR_DECODE_BAD_START || r == BRR_DECODE_BAD_TARGET, "return code %d", r);
        if (r == BRR_DECODE_OK && test_rand() % 16 == 0) {
            CHECK(brr_vp_decode(&o2, store, start, k ? &q : &brr_policy_default) == BRR_DECODE_OK &&
                      o2.id == o.id && o2.ncanon == o.ncanon && !memcmp(o2.canon, o.canon, o.ncanon * 4) &&
                      !ir_differs(&o, &o2),
                  "decoding twice gives the same program");
            brr_prog_free(&o2);
        }
        brr_prog_free(&o);
    }
}

/* Random stores and starts, then single-bit and single-word mutations of the hardware words, each under the default
 * and under one random flipped field, all through the contract checker. */
static void test_random(void)
{
    static uint32_t store[STORE];
    for (int it = 0; it < 4000; it++) {
        for (uint32_t s = 0; s < BRR_VP_SLOTS; s++)
            random_slot(store + 4 * s);
        decode_both(store, test_rand() % (BRR_VP_SLOTS + 16));
    }
    for (uint32_t i = 0; i < 7; i++) {
        for (uint32_t m = 0; m < 128 + 4 * 16; m++) {
            uint32_t w[4];
            memcpy(w, k_hw[i].w, 16);
            if (m < 128)
                w[m / 32] ^= 1u << (m % 32);
            else
                w[(m - 128) / 16] = test_rand();
            memset(store, 0, sizeof store);
            put(store, 10, w);
            store[4 * 11 + 3] = 1;
            decode_both(store, 10);
        }
    }
}

/* The words tests/scenes.c uploads for the ucode_dump and ucode_target captures, decoded to what their replay
 * ctests expect. */
static void test_scene_words(void)
{
    static uint32_t store[STORE];
    static const uint32_t rcp[4] = {0x001f9c6c, 0x1000000d, 0x8486c343, 0x623e0004}, end[4] = {0, 0, 0, 1};
    brr_prog o, a;
    char text[2048];
    memset(store, 0, sizeof store);
    put(store, 10, rcp);
    put(store, 11, end);
    put(store, 300, rcp);
    put(store, 301, end);
    CHECK(dec(&o, store, 10, NULL) == BRR_DECODE_OK && o.nins == 2 && o.ins[0].op == BRR_OP_RCP &&
              o.ins[1].op == BRR_OP_END,
          "ucode_dump VP decodes");
    brr_prog_text(&o, BRR_TEXT_ASM, text, sizeof text);
    CHECK(strstr(text, "sca RCP R0.xyzw+o[1], R4.xxxx") != NULL, "ucode_dump VP text:\n%s", text);
    CHECK(dec(&a, store, 300, NULL) == BRR_DECODE_OK && a.id == o.id, "the same VP at slot 300 has the same id");
    brr_prog_free(&o);
    brr_prog_free(&a);

    /* ucode_target: BRI at slot 0 to 700 = 512 + 23 * 8 + 4 */
    static const uint32_t bri[4] = {0x00801C00, 0x48000000, 23, 4u << 29};
    uint32_t w[4];
    enc(w, "sop", 9, "cond", TR, TGT(700), DONE);
    CHECK(!memcmp(w, bri, sizeof w), "ucode_target BRI words %08x %08x %08x %08x", w[0], w[1], w[2], w[3]);
    CHECK(dec_one(&o, store, bri, NULL) == BRR_DECODE_BAD_TARGET, "ucode_target BRI -> 700 is BAD_TARGET");
    CHECK(dec(&o, store, 0x3FF, NULL) == BRR_DECODE_BAD_START, "ucode_start: start 0x3FF is BAD_START");
}

void test_vertex(void)
{
    test_fields_partition();
    test_fields_round_trip();
    test_hw_vertex_words();
    test_vp_operands();
    test_vp_flow();
    test_policies();
    test_vp_identity();
    test_random();
    test_scene_words();
}
