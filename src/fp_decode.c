/* SPDX-License-Identifier: MPL-2.0 */
/* The fragment program decoder: RSX fragment microcode, as the GPU fetches it from guest memory, to the IR of
 * program.h. Field positions are facts from Mesa's nvfx_shader.h, cgcomp and RPCS3's RSXFragmentProgram.h; no Mesa,
 * cgcomp or RPCS3 code is copied. */
#include "program.h"

#include <stdlib.h>
#include <string.h>

enum fpf {
    FPF_END, FPF_DREG, FPF_DHALF, FPF_SETCC, FPF_MASK, FPF_INPUT, FPF_TEX, FPF_BX2, FPF_PREC, FPF_OP, FPF_NODST,
    FPF_SAT, FPF_S0, FPF_COND, FPF_CCSWZ, FPF_ABS0, FPF_W1B30, FPF_W1B31, FPF_S1, FPF_W2B18, FPF_P0, FPF_P1, FPF_P2,
    FPF_SCALE, FPF_OPHI, FPF_S2, FPF_W3B18, FPF_DISP, FPF_IIN, FPF_PERSP, FPF_COUNT
};

/* The one place for FP field positions: each of a slot's 128 bits in exactly one field. A source operand (s0-s2) is
 * type 0-1, index 2-7, H 8, swizzle 9-16 (IR order), negate 17; flow ops reuse W2 and W3 as offsets and loop fields. */
const brr_field brr_fp_fields[] = {
    {"end", 0, 0, 1},    {"dreg", 0, 1, 6},   {"dhalf", 0, 7, 1},  {"setcc", 0, 8, 1},  {"mask", 0, 9, 4},
    {"input", 0, 13, 4}, {"tex", 0, 17, 4},   {"bx2", 0, 21, 1},   {"prec", 0, 22, 2},  {"op", 0, 24, 6},
    {"nodst", 0, 30, 1}, {"sat", 0, 31, 1},   {"s0", 1, 0, 18},    {"cond", 1, 18, 3},  {"ccswz", 1, 21, 8},
    {"abs0", 1, 29, 1},  {"w1b30", 1, 30, 1}, {"w1b31", 1, 31, 1}, {"s1", 2, 0, 18},    {"w2b18", 2, 18, 1},
    {"p0", 2, 19, 3},    {"p1", 2, 22, 3},    {"p2", 2, 25, 3},    {"scale", 2, 28, 3}, {"ophi", 2, 31, 1},
    {"s2", 3, 0, 18},    {"w3b18", 3, 18, 1}, {"disp", 3, 19, 11}, {"iin", 3, 30, 1},   {"persp", 3, 31, 1},
};
const uint32_t brr_fp_nfields = FPF_COUNT;
_Static_assert(sizeof brr_fp_fields / sizeof brr_fp_fields[0] == FPF_COUNT, "one row per enum fpf");

static uint32_t fpf(const uint32_t w[4], enum fpf f)
{
    const brr_field* d = &brr_fp_fields[f];
    return (w[d->word] >> d->shift) & ((1u << d->width) - 1u);
}

/* Two big-endian halves, low half first, for instruction and constant words alike. */
static void fp_load(const uint8_t* b, uint32_t w[4])
{
    for (int k = 0; k < 4; k++, b += 4)
        w[k] = (uint32_t)b[2] << 24 | (uint32_t)b[3] << 16 | (uint32_t)b[0] << 8 | b[1];
}

enum { FO_DOUBT = 1, FO_SKIP = 2 }; /* FO_SKIP: no IR instruction, the words stay */
typedef struct fp_op { uint8_t op, kind, reads, rep, flags; } fp_op;

/* Index (W2.31 << 6) | W0 24-29. reads/rep: bit s = hardware source s; rep spreads lane x to all four. A zero row is
 * an opcode of unknown meaning. TXB/TXL read their bias or LOD source per fp_lod_src1 (fp_reads). */
static const fp_op k_fp_ops[128] = {
    [0x00] = {BRR_OP_NOP, 0, 0, 0, FO_SKIP},
    [0x01] = {BRR_OP_MOV, 0, 1, 0, 0},
    [0x02] = {BRR_OP_MUL, 0, 3, 0, 0},
    [0x03] = {BRR_OP_ADD, 0, 3, 0, 0},
    [0x04] = {BRR_OP_MAD, 0, 7, 0, 0},
    [0x05] = {BRR_OP_DP3, 0, 3, 0, 0},
    [0x06] = {BRR_OP_DP4, 0, 3, 0, 0},
    [0x07] = {BRR_OP_DST, 0, 3, 0, 0},
    [0x08] = {BRR_OP_MIN, 0, 3, 0, 0},
    [0x09] = {BRR_OP_MAX, 0, 3, 0, 0},
    [0x0A] = {BRR_OP_SLT, 0, 3, 0, 0},
    [0x0B] = {BRR_OP_SGE, 0, 3, 0, 0},
    [0x0C] = {BRR_OP_SLE, 0, 3, 0, 0},
    [0x0D] = {BRR_OP_SGT, 0, 3, 0, 0},
    [0x0E] = {BRR_OP_SNE, 0, 3, 0, 0},
    [0x0F] = {BRR_OP_SEQ, 0, 3, 0, 0},
    [0x10] = {BRR_OP_FRC, 0, 1, 0, 0},
    [0x11] = {BRR_OP_FLR, 0, 1, 0, 0},
    [0x12] = {BRR_OP_KIL, 0, 0, 0, 0},
    [0x13] = {BRR_OP_PK4, 0, 1, 0, 0},
    [0x14] = {BRR_OP_UP4, 0, 1, 1, 0},
    [0x15] = {BRR_OP_DDX, 0, 1, 0, 0},
    [0x16] = {BRR_OP_DDY, 0, 1, 0, 0},
    [0x17] = {BRR_OP_TEX, BRR_TEX_PLAIN, 1, 0, 0},
    [0x18] = {BRR_OP_TEX, BRR_TEX_PROJ, 1, 0, 0},
    [0x19] = {BRR_OP_TEX, BRR_TEX_GRAD, 7, 0, 0},
    [0x1A] = {BRR_OP_RCP, 0, 1, 1, 0},
    [0x1B] = {BRR_OP_RSQ, 0, 1, 1, 0},
    [0x1C] = {BRR_OP_EX2, 0, 1, 1, 0},
    [0x1D] = {BRR_OP_LG2, 0, 1, 1, 0},
    [0x1E] = {BRR_OP_LIT, 0, 1, 0, FO_DOUBT},
    [0x1F] = {BRR_OP_LRP, 0, 7, 0, FO_DOUBT},
    [0x20] = {BRR_OP_STR, 0, 0, 0, 0},
    [0x21] = {BRR_OP_SFL, 0, 0, 0, 0},
    [0x22] = {BRR_OP_COS, 0, 1, 1, 0},
    [0x23] = {BRR_OP_SIN, 0, 1, 1, 0},
    [0x24] = {BRR_OP_PK2, 0, 1, 0, 0},
    [0x25] = {BRR_OP_UP2, 0, 1, 1, 0},
    [0x26] = {BRR_OP_POW, 0, 3, 3, FO_DOUBT},
    [0x27] = {BRR_OP_PKB, 0, 1, 0, 0},
    [0x28] = {BRR_OP_UPB, 0, 1, 1, 0},
    [0x29] = {BRR_OP_PK16, 0, 1, 0, 0},
    [0x2A] = {BRR_OP_UP16, 0, 1, 1, 0},
    [0x2B] = {BRR_OP_BEM, 0, 7, 0, FO_DOUBT},
    [0x2C] = {BRR_OP_PKG, 0, 1, 0, 0},
    [0x2D] = {BRR_OP_UPG, 0, 1, 1, 0},
    [0x2E] = {BRR_OP_DP2A, 0, 7, 4, 0},
    [0x2F] = {BRR_OP_TEX, BRR_TEX_LOD, 1, 0, 0},
    [0x31] = {BRR_OP_TEX, BRR_TEX_BIAS, 1, 0, 0},
    [0x33] = {BRR_OP_TEX, BRR_TEX_BEM, 7, 0, FO_DOUBT},
    [0x34] = {BRR_OP_TEX, BRR_TEX_BEM_PROJ, 7, 0, FO_DOUBT},
    [0x36] = {BRR_OP_REFL, 0, 3, 0, FO_DOUBT},
    [0x38] = {BRR_OP_DP2, 0, 3, 0, 0},
    [0x39] = {BRR_OP_NRM, 0, 1, 0, 0},
    [0x3A] = {BRR_OP_DIV, 0, 3, 2, 0},
    [0x3B] = {BRR_OP_DIVSQ, 0, 3, 2, 0},
    [0x3C] = {BRR_OP_LIF, 0, 1, 0, 0},
    [0x3D] = {BRR_OP_FENCT, 0, 0, 0, FO_SKIP},
    [0x3E] = {BRR_OP_FENCB, 0, 0, 0, FO_SKIP},
    [0x40] = {BRR_OP_BRK, 0, 0, 0, 0},
    [0x41] = {BRR_OP_CALL, 0, 0, 0, 0},
    [0x42] = {BRR_OP_IF, 0, 0, 0, 0},
    [0x43] = {BRR_OP_LOOP, 0, 0, 0, 0},
    [0x44] = {BRR_OP_REP, 0, 0, 0, 0},
    [0x45] = {BRR_OP_RET, 0, 0, 0, 0},
};

static uint32_t fp_op7(const uint32_t w[4])
{
    return fpf(w, FPF_OPHI) << 6 | fpf(w, FPF_OP);
}

/* Hardware sources the op reads. */
static uint32_t fp_reads(const brr_policy* p, const uint32_t w[4])
{
    const fp_op* e = &k_fp_ops[fp_op7(w)];
    const int lod = e->op == BRR_OP_TEX && (e->kind == BRR_TEX_BIAS || e->kind == BRR_TEX_LOD);
    return e->reads | (lod && p->fp_lod_src1 ? 2u : 0u);
}

/* The only place that decides instruction boundaries: whether the slot after this instruction is an inline constant. */
static uint32_t fp_takes_slot(const brr_policy* p, uint32_t rule, const uint32_t w[4])
{
    const uint32_t t =
        ((fpf(w, FPF_S0) & 3) == 2) | ((fpf(w, FPF_S1) & 3) == 2) << 1 | ((fpf(w, FPF_S2) & 3) == 2) << 2;
    const uint32_t op7 = fp_op7(w), flow = op7 >> 6;
    switch (rule) {
    case BRR_SLOT_TYPE2_ALU_NOFENCE: return !flow && op7 != 0x3D && op7 != 0x3E && t;
    case BRR_SLOT_READ: return (t & fp_reads(p, w)) != 0;
    case BRR_SLOT_TYPE2_ANY: return t != 0;
    default: return !flow && t;
    }
}

/* One linear walk under `rule`: bit i of data is set when slot i is an inline constant. It reads no byte at or past
 * size. */
static int fp_walk(const brr_policy* p, uint32_t rule, const uint8_t* mem, uint32_t size, uint32_t max, uint8_t* data,
                   uint32_t* nslots)
{
    memset(data, 0, BRR_FP_SLOTS_LIMIT / 8);
    for (uint32_t i = 0;;) {
        uint32_t w[4];
        if (i >= max) return BRR_DECODE_TOO_LONG;
        if ((i + 1) * 16 > size) return BRR_DECODE_NEED_MORE; /* i < max <= 16384, so no wrap */
        fp_load(mem + i * 16, w);
        const uint32_t d = fp_takes_slot(p, rule, w);
        if (d) {
            if (i + 1 >= max) return BRR_DECODE_TOO_LONG;
            if ((i + 2) * 16 > size) return BRR_DECODE_NEED_MORE;
            data[(i + 1) >> 3] |= (uint8_t)(1u << ((i + 1) & 7));
        }
        i += 1 + d;
        if (fpf(w, FPF_END)) {
            *nslots = i;
            return BRR_DECODE_OK;
        }
    }
}

/* The walk under p->fp_data_slot, then the other rules over the same bytes, for slot_rules. */
static int fp_scan(const brr_policy* p, const uint8_t* mem, uint32_t size, uint8_t* data, uint32_t* nslots,
                   uint8_t* rules)
{
    const uint32_t max = p->fp_max_slots < 1 ? 1 : p->fp_max_slots > BRR_FP_SLOTS_LIMIT ? BRR_FP_SLOTS_LIMIT
                                                                                         : p->fp_max_slots;
    const uint32_t rule = p->fp_data_slot < BRR_SLOT_RULES ? p->fp_data_slot : BRR_SLOT_TYPE2_ALU;
    const int r = fp_walk(p, rule, mem, size, max, data, nslots);
    if (r) return r;
    *rules = 0;
    for (uint32_t k = 0; k < BRR_SLOT_RULES; k++) {
        uint8_t other[BRR_FP_SLOTS_LIMIT / 8];
        uint32_t n = 0;
        if (k != rule && (fp_walk(p, k, mem, size, max, other, &n) || n != *nslots || memcmp(other, data, (n + 7) / 8)))
            *rules |= (uint8_t)(1u << k);
    }
    return BRR_DECODE_OK;
}

typedef struct fp_ctx {
    const brr_policy* p;
    brr_prog* o;
    const uint8_t* data; /* scan bitmap */
    uint16_t* map;       /* slot -> first IR index emitted at or after it, nslots + 1 entries */
    uint32_t base;       /* slot that dword offset 0 names */
    uint32_t nins, flags, amb;
} fp_ctx;

static int fp_is_data(const fp_ctx* c, uint32_t s)
{
    return s < c->o->nslots && (c->data[s >> 3] >> (s & 7) & 1);
}

/* A dword offset to the slot it names. Unaligned, not forward or past the program is BAD_TARGET; an offset onto an
 * inline constant moves on to the next instruction, as Mesa's REP end offset does when the last body instruction has
 * a constant (nvfx_fragprog.c). */
static int fp_offset_to_slot(fp_ctx* c, uint32_t d, uint32_t at, uint32_t* slot)
{
    if (d & 3) return BRR_DECODE_BAD_TARGET;
    uint64_t s = (uint64_t)(d >> 2) + c->base;
    if (s <= at || s > c->o->nslots) return BRR_DECODE_BAD_TARGET;
    if (fp_is_data(c, (uint32_t)s)) {
        s++;
        c->flags |= BRR_PF_DOUBTFUL;
    }
    *slot = (uint32_t)s;
    return BRR_DECODE_OK;
}

static uint8_t fp_rep(uint32_t lane)
{
    return (uint8_t)((lane & 3) * 0x55);
}

/* One source operand, under fp_cc_select (abs bits) and fp_src_prec. k is the ordinal of the instruction's constant. */
static void fp_src(const brr_policy* p, const uint32_t w[4], int i, uint16_t k, brr_src* s, uint32_t* flags,
                   uint32_t* amb)
{
    static const uint8_t f_src[3] = {FPF_S0, FPF_S1, FPF_S2}, f_prec[3] = {FPF_P0, FPF_P1, FPF_P2};
    static const uint8_t f_abs[3] = {FPF_ABS0, FPF_W2B18, FPF_W3B18}, f_old_abs[3] = {FPF_ABS0, FPF_W1B30, FPF_W1B31};
    const uint32_t v = fpf(w, f_src[i]), abs = fpf(w, f_abs[i]), old_abs = fpf(w, f_old_abs[i]);
    const uint32_t three = fpf(w, f_prec[i]), one = fpf(w, FPF_P0) & 3;
    memset(s, 0, sizeof *s);
    s->swz = (uint8_t)(v >> 9);
    s->mods = (uint8_t)((v >> 17 & 1 ? BRR_SRC_NEG : 0) | ((p->fp_cc_select ? abs : old_abs) ? BRR_SRC_ABS : 0));
    s->prec = (uint8_t)(p->fp_src_prec ? one : three);
    if (abs != old_abs) *amb |= BRR_AMB(fp_cc_select);
    if (three != one) *amb |= BRR_AMB(fp_src_prec);
    if (s->prec > 4) *flags |= BRR_PF_DOUBTFUL; /* 4 is saturate; 5-7 have no known meaning */
    switch (v & 3) {
    case 0:
        s->file = v >> 8 & 1 ? BRR_FILE_HALF : BRR_FILE_TEMP;
        s->index = (uint16_t)(v >> 2 & 0x3F);
        break;
    case 1: {
        const uint32_t in = fpf(w, FPF_INPUT);
        s->file = BRR_FILE_INPUT;
        s->index = (uint16_t)in;
        if (fpf(w, FPF_IIN)) { /* f[TEX0 + disp + aL], W0 INPUT unused (RPCS3's FragmentProgramDecompiler) */
            s->index = 4;
            s->mods |= BRR_SRC_INDEXED | (fpf(w, FPF_PERSP) ? BRR_SRC_PERSP : 0);
            s->disp = (uint16_t)fpf(w, FPF_DISP);
            break;
        }
        if (in == 15) *flags |= BRR_PF_INVALID;
        if (fpf(w, FPF_PERSP) && in >= 4 && in <= 13) s->mods |= BRR_SRC_PERSP; /* TEX0-TEX9 only */
        break;
    }
    case 2:
        if (k == BRR_NONE) { /* the slot after it was not data when the bytes were walked: they changed since */
            *flags |= BRR_PF_INVALID;
            break;
        }
        s->file = BRR_FILE_CONST;
        s->index = k;
        break;
    default:
        *flags |= BRR_PF_INVALID; /* type 3: file stays NONE */
        break;
    }
}

/* The destination under fp_mask0_all and fp_cc_select. 0 when nothing at all is written. */
static int fp_dest(fp_ctx* c, const uint32_t w[4], brr_dst* d)
{
    const uint32_t raw = fpf(w, FPF_MASK), nodst = fpf(w, FPF_NODST), setcc = fpf(w, FPF_SETCC);
    if (!raw && (!nodst || setcc)) c->amb |= BRR_AMB(fp_mask0_all);
    d->mask = (uint8_t)(raw ? raw : c->p->fp_mask0_all ? 0xF : 0);
    if (!d->mask || (nodst && !setcc)) return 0;
    d->file = nodst ? BRR_FILE_NONE : fpf(w, FPF_DHALF) ? BRR_FILE_HALF : BRR_FILE_TEMP;
    d->index = (uint8_t)(nodst ? 0 : fpf(w, FPF_DREG));
    d->prec = (uint8_t)fpf(w, FPF_PREC);
    d->sat = (uint8_t)fpf(w, FPF_SAT);
    d->scale = (uint8_t)fpf(w, FPF_SCALE);
    if (d->scale == 4) c->flags |= BRR_PF_DOUBTFUL;
    if (setcc) {
        d->cc = (uint8_t)(c->p->fp_cc_select ? 1 + fpf(w, FPF_W1B30) : 1);
        if (fpf(w, FPF_W1B30)) c->amb |= BRR_AMB(fp_cc_select);
    }
    return 1;
}

/* The condition. Flow ops and KIL test their lanes together, so without fp_any_lane the first lane is repeated. */
static void fp_pred(fp_ctx* c, const uint32_t w[4], int any_lane, brr_pred* r)
{
    r->cond = (uint8_t)fpf(w, FPF_COND);
    r->swz = (uint8_t)fpf(w, FPF_CCSWZ);
    r->cc = (uint8_t)(c->p->fp_cc_select ? fpf(w, FPF_W1B31) : 0);
    const int tests = r->cond != BRR_COND_FL && r->cond != BRR_COND_TR;
    if (tests && fpf(w, FPF_W1B31)) c->amb |= BRR_AMB(fp_cc_select);
    if (!any_lane) return;
    const uint8_t first = fp_rep(r->swz);
    if (tests && first != r->swz) c->amb |= BRR_AMB(fp_any_lane);
    if (!c->p->fp_any_lane) r->swz = first;
}

/* src[1] of TXB/TXL: src1.x or src0.w, per fp_lod_src1. */
static void fp_tex_operands(fp_ctx* c, const uint32_t w[4], uint16_t k, brr_ins* in)
{
    uint32_t f = 0, a = 0;
    const int one = c->p->fp_lod_src1 != 0;
    brr_src s1, s0w = in->src[0];
    fp_src(c->p, w, 1, k, &s1, one ? &c->flags : &f, one ? &c->amb : &a);
    s1.swz = fp_rep(s1.swz);
    s0w.swz = fp_rep(s0w.swz >> 6);
    if (memcmp(&s1, &s0w, sizeof s1)) c->amb |= BRR_AMB(fp_lod_src1);
    in->src[1] = one ? s1 : s0w;
    in->nsrc = 2;
}

/* An ALU, texture or KIL slot. 0 when it writes nothing, so it gives no IR instruction. */
static int fp_alu(fp_ctx* c, const uint32_t w[4], uint16_t k, brr_ins* in)
{
    const fp_op* e = &k_fp_ops[in->hwop];
    if (e->op == BRR_OP_NOP) {
        in->op = BRR_OP_UNKNOWN;
        return 1;
    }
    in->op = e->op;
    if (fpf(w, FPF_COND) == BRR_COND_FL) return 0; /* exec 000: no write, no CC, no kill (RPCS3) */
    if (e->op != BRR_OP_KIL && !fp_dest(c, w, &in->dst)) return 0;
    fp_pred(c, w, e->op == BRR_OP_KIL, &in->pred);
    for (int i = 0; i < 3; i++)
        if (e->reads >> i & 1) {
            fp_src(c->p, w, i, k, &in->src[i], &c->flags, &c->amb);
            if (e->rep >> i & 1) in->src[i].swz = fp_rep(in->src[i].swz);
            in->nsrc = (uint8_t)(i + 1);
        }
    if (e->op == BRR_OP_TEX) {
        in->tex_kind = e->kind;
        in->tex_unit = (uint8_t)fpf(w, FPF_TEX);
        in->tex_bx2 = (uint8_t)fpf(w, FPF_BX2);
        if (e->kind == BRR_TEX_BIAS || e->kind == BRR_TEX_LOD) fp_tex_operands(c, w, k, in);
    }
    if (e->flags & FO_DOUBT) c->flags |= BRR_PF_DOUBTFUL;
    return 1;
}

/* LOOP/REP fields; the increment exists on LOOP only. */
static void fp_flow_fields(fp_ctx* c, const uint32_t w[4], brr_ins* in)
{
    in->count = (uint8_t)(w[2] >> 2);
    in->init = (uint8_t)(w[2] >> 10);
    if (in->op != BRR_OP_LOOP) return;
    const uint32_t incr = w[2] >> 19 & 0xFF;
    in->incr = (int16_t)(c->p->fp_loop_signed && incr > 127 ? (int)incr - 256 : (int)incr);
    if (incr > 127) c->amb |= BRR_AMB(fp_loop_signed);
}

enum { FPB_THEN, FPB_ELSE, FPB_LOOP };
typedef struct fp_block { uint16_t ir, els, end, else_ir; uint8_t kind; } fp_block;

static brr_ins* fp_new(fp_ctx* c, uint32_t op, uint32_t slot)
{
    brr_ins* in = &c->o->ins[c->nins++];
    memset(in, 0, sizeof *in);
    in->op = (uint16_t)op;
    in->slot = (uint16_t)slot;
    in->branch_bit = 0xFF;
    in->target = in->end = BRR_NONE;
    in->dst.out = 0xFF;
    in->pred.cond = BRR_COND_TR;
    in->pred.swz = 0xE4;
    return in;
}

/* The block stack: markers for blocks ending at s, innermost first, then ELSE when the top IF's else part starts. */
static void fp_close(fp_ctx* c, fp_block* st, uint32_t* depth, uint32_t s)
{
    brr_ins* ins = c->o->ins;
    while (*depth) {
        fp_block* t = &st[*depth - 1];
        if ((uint32_t)(t->kind == FPB_THEN ? t->els : t->end) != s) return;
        const uint16_t idx = (uint16_t)c->nins;
        if (t->kind == FPB_THEN && t->els != t->end) {
            fp_new(c, BRR_OP_ELSE, ins[t->ir].slot);
            ins[t->ir].target = idx;
            t->else_ir = idx;
            t->kind = FPB_ELSE;
            return;
        }
        fp_new(c, t->kind == FPB_LOOP ? BRR_OP_ENDLOOP : BRR_OP_ENDIF, ins[t->ir].slot);
        if (t->kind == FPB_LOOP) ins[idx].target = t->ir;
        ins[t->kind == FPB_ELSE ? t->else_ir : t->ir].target = idx;
        ins[t->ir].end = (uint16_t)(idx + 1);
        (*depth)--;
    }
}

/* A flow slot. Structured, it pushes or checks blocks and returns FP_UNSTRUCTURED on any nesting violation;
 * unstructured, targets and ends hold slots until fp_emit maps them. */
enum { FP_UNSTRUCTURED = 2 };
static int fp_flow(fp_ctx* c, const uint32_t w[4], uint32_t s, int structured, fp_block* st, uint32_t* depth)
{
    const uint32_t op7 = fp_op7(w);
    const fp_op* e = &k_fp_ops[op7];
    brr_ins* in = fp_new(c, e->op == BRR_OP_NOP ? BRR_OP_UNKNOWN : e->op, s);
    in->hwop = (uint8_t)op7;
    if (e->op == BRR_OP_NOP) return BRR_DECODE_OK;
    fp_pred(c, w, 1, &in->pred);
    if (e->op == BRR_OP_BRK) {
        if (!structured) return BRR_DECODE_OK;
        uint32_t d = *depth;
        while (d && st[d - 1].kind != FPB_LOOP) d--;
        if (!d) return FP_UNSTRUCTURED;
        in->target = st[d - 1].ir; /* its LOOP for now; fp_emit swaps in the ENDLOOP */
        return BRR_DECODE_OK;
    }
    if (e->op != BRR_OP_IF && e->op != BRR_OP_LOOP && e->op != BRR_OP_REP) return BRR_DECODE_OK;
    uint32_t els = 0, end = 0;
    if (w[3] >> 31) c->flags |= BRR_PF_DOUBTFUL; /* RPCS3 reads all 32 bits of the end offset */
    int r = fp_offset_to_slot(c, w[3] & 0x7FFFFFFFu, s, &end);
    if (!r && e->op == BRR_OP_IF) r = fp_offset_to_slot(c, w[2] & 0x7FFFFFFFu, s, &els);
    if (r) return r;
    if (e->op != BRR_OP_IF) {
        fp_flow_fields(c, w, in);
        els = end;
    }
    if (!structured) { /* a slot of nslots maps to nins: the program end, which no instruction holds */
        in->target = (uint16_t)els;
        in->end = (uint16_t)end;
        return BRR_DECODE_OK;
    }
    const fp_block* t = *depth ? &st[*depth - 1] : NULL;
    const uint32_t region = !t ? c->o->nslots : t->kind == FPB_THEN ? t->els : t->end;
    if (els > end || end > region || *depth == BRR_FP_MAX_DEPTH) return FP_UNSTRUCTURED;
    st[(*depth)++] = (fp_block){(uint16_t)(c->nins - 1), (uint16_t)els, (uint16_t)end, 0,
                                (uint8_t)(e->op == BRR_OP_IF ? FPB_THEN : FPB_LOOP)};
    return BRR_DECODE_OK;
}

/* Every slot in order into the IR, with block markers when structured. */
static int fp_emit(fp_ctx* c, int structured)
{
    brr_prog* o = c->o;
    fp_block st[BRR_FP_MAX_DEPTH];
    uint32_t depth = 0;
    uint16_t k = 0;
    c->nins = c->flags = c->amb = 0;
    for (uint32_t s = 0;; s++) {
        c->map[s] = (uint16_t)c->nins;
        if (fp_is_data(c, s)) continue;
        if (structured) fp_close(c, st, &depth, s);
        if (s == o->nslots) break;
        const uint32_t* w = o->words[s];
        const uint32_t op7 = fp_op7(w);
        const uint16_t kk = (uint16_t)(fp_is_data(c, s + 1) ? k++ : BRR_NONE);
        if (op7 >> 6) {
            const int r = fp_flow(c, w, s, structured, st, &depth);
            if (r) return r;
        } else if (op7 && !(k_fp_ops[op7].flags & FO_SKIP)) {
            brr_ins* in = fp_new(c, BRR_OP_NOP, s);
            in->hwop = (uint8_t)op7;
            if (!fp_alu(c, w, kk, in)) c->nins--;
        }
    }
    for (uint32_t i = 0; i < c->nins; i++) {
        brr_ins* in = &o->ins[i];
        if (structured && in->op == BRR_OP_BRK) in->target = o->ins[in->target].target;
        if (!structured && in->end != BRR_NONE) {
            in->target = c->map[in->target];
            in->end = c->map[in->end];
        }
    }
    return BRR_DECODE_OK;
}

/* Program flags and resource tables, read back from the finished IR. */
static void fp_tables(brr_prog* o)
{
    for (uint32_t i = 0; i < o->nins; i++) {
        const brr_ins* in = &o->ins[i];
        if (in->op >= BRR_OP_IF && in->op <= BRR_OP_RET) o->flags |= BRR_PF_FLOW;
        if (in->op == BRR_OP_UNKNOWN || in->op == BRR_OP_CALL) o->flags |= BRR_PF_UNKNOWN;
        if (in->op == BRR_OP_KIL) o->flags |= BRR_PF_KIL;
        if (in->op == BRR_OP_DDX || in->op == BRR_OP_DDY) o->flags |= BRR_PF_DERIV;
        if (in->dst.cc || (in->pred.cond != BRR_COND_TR && in->pred.cond != BRR_COND_FL)) o->flags |= BRR_PF_CC;
        if (in->dst.file == BRR_FILE_TEMP) o->temps |= 1ull << in->dst.index;
        if (in->dst.file == BRR_FILE_HALF) o->halves |= 1ull << in->dst.index;
        if (in->op == BRR_OP_TEX) {
            o->tex_units |= (uint16_t)(1u << in->tex_unit);
            o->tex_kinds[in->tex_unit] |= (uint8_t)(1u << in->tex_kind);
        }
        for (int j = 0; j < in->nsrc; j++) {
            const brr_src* s = &in->src[j];
            if (s->file == BRR_FILE_TEMP) o->temps |= 1ull << s->index;
            if (s->file == BRR_FILE_HALF) o->halves |= 1ull << s->index;
            if (s->file != BRR_FILE_INPUT || s->index > 14) continue;
            o->inputs |= (uint16_t)(1u << s->index);
            if (s->mods & BRR_SRC_PERSP)
                o->input_persp |= (uint16_t)(s->mods & BRR_SRC_INDEXED ? 0x3FF0u : 1u << s->index); /* TEX0-9 */
            if (s->mods & BRR_SRC_INDEXED) o->flags |= BRR_PF_LOOP_INDEX;
        }
    }
    if (o->flags & BRR_PF_LOOP_INDEX) o->inputs = 0x7FFF;
}

int brr_fp_decode(brr_prog* out, const uint8_t* mem, uint32_t size, const brr_policy* p)
{
    uint8_t data[BRR_FP_SLOTS_LIMIT / 8];
    uint32_t nslots = 0, ninstr = 0, nblocks = 0, lead = 0;
    uint8_t rules = 0;
    memset(out, 0, sizeof *out);
    int r = fp_scan(p, mem, size, data, &nslots, &rules);
    if (r) return r;
    for (uint32_t s = 0; s < nslots; s++)
        ninstr += !(data[s >> 3] >> (s & 7) & 1);
    /* Sized from the slot map alone and the bytes read once more, into words, which is all the rest reads: guest
     * memory may change under the decoder, and a block count taken from another read could undercount. At most one
     * instruction a slot, plus ELSE and ENDIF or ENDLOOP for each block. */
    r = brr_prog_alloc(out, BRR_FRAGMENT, 3 * ninstr, nslots, nslots - ninstr, BRR_CANON_HEADER + 1 + 5 * ninstr);
    if (r) return r;
    uint16_t* map = malloc(((size_t)nslots + 1) * sizeof *map);
    if (!map) {
        brr_prog_free(out);
        return BRR_DECODE_NO_MEMORY;
    }
    /* Canon body: nslots, then each instruction slot's index and words; inline constants are uniforms games patch. */
    uint32_t* canon = out->canon + BRR_CANON_HEADER;
    *canon++ = nslots;
    for (uint32_t s = 0, k = 0; s < nslots; s++) {
        const uint32_t* w = out->words[s];
        fp_load(mem + s * 16, out->words[s]);
        if (s == lead && !fpf(w, FPF_OP) && !fpf(w, FPF_END)) lead++; /* RPCS3's start finder steps raw slots */
        out->is_data[s] = data[s >> 3] >> (s & 7) & 1;
        if (out->is_data[s]) {
            out->const_offset[k++] = s * 16;
            continue;
        }
        nblocks += fp_op7(w) == 0x42 || fp_op7(w) == 0x43 || fp_op7(w) == 0x44;
        *canon++ = s;
        memcpy(canon, out->words[s], 16);
        canon += 4;
    }
    fp_ctx c = {p, out, data, map, p->fp_branch_base == BRR_BASE_FIRST_OP ? lead : 0, 0, 0, 0};
    uint32_t unstructured = 0;
    r = fp_emit(&c, 1);
    if (r == FP_UNSTRUCTURED) {
        unstructured = BRR_PF_UNSTRUCTURED;
        r = fp_emit(&c, 0);
    }
    free(map);
    if (r) {
        brr_prog_free(out);
        return r;
    }
    out->nins = c.nins;
    out->flags = c.flags | unstructured;
    out->ambiguous = c.amb | (rules ? BRR_AMB(fp_data_slot) : 0) | (lead && nblocks ? BRR_AMB(fp_branch_base) : 0);
    out->slot_rules = rules;
    out->size = nslots * 16;
    fp_tables(out);
    brr_prog_finish(out);
    return BRR_DECODE_OK;
}
