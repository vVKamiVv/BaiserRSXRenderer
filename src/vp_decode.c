/* SPDX-License-Identifier: MPL-2.0 */
/* The vertex program decoder: a walk over the 544-slot transform store from VP_START_FROM_ID, then the reached slots in
 * slot order as IR, with every brr_policy fact applied. A pure function of (store, start, policy). */
#include "program.h"

#include <string.h>

enum vpf {
    VPF_ASWZ, VPF_CCSWZ, VPF_COND, VPF_CTEST, VPF_D0B14, VPF_VTMP, VPF_ABS0, VPF_ABS1, VPF_D0B23, VPF_ASEL, VPF_CCSEL,
    VPF_SAT, VPF_IIN, VPF_D0B28, VPF_D0B29, VPF_VRES, VPF_D0B31,
    VPF_S0H, VPF_INPUT, VPF_CIDX, VPF_VOP, VPF_SOP,
    VPF_S2H, VPF_S1, VPF_S0L,
    VPF_END, VPF_CIN, VPF_DST, VPF_STMP, VPF_VMASK, VPF_SMASK, VPF_S2L,
    VPF_COUNT
};

/* The one place for VP field positions, word 0 = D0 .. 3 = D3: Mesa nv40_vertprog.h's fields, which match envytools
 * xf/isa.rst's Curie column (Curie bit n = D(3 - n/32) bit n%32) and RPCS3 RSXVertexProgram.h. */
const brr_field brr_vp_fields[] = {
    {"aswz", 0, 0, 2},   {"ccswz", 0, 2, 8},  {"cond", 0, 10, 3},  {"ctest", 0, 13, 1}, {"d0b14", 0, 14, 1},
    {"vtmp", 0, 15, 6},  {"abs0", 0, 21, 1},  {"abs1", 0, 22, 1},  {"d0b23", 0, 23, 1}, {"asel", 0, 24, 1},
    {"ccsel", 0, 25, 1}, {"sat", 0, 26, 1},   {"iin", 0, 27, 1},   {"d0b28", 0, 28, 1}, {"d0b29", 0, 29, 1},
    {"vres", 0, 30, 1},  {"d0b31", 0, 31, 1}, {"s0h", 1, 0, 8},    {"input", 1, 8, 4},  {"cidx", 1, 12, 10},
    {"vop", 1, 22, 5},   {"sop", 1, 27, 5},   {"s2h", 2, 0, 6},    {"s1", 2, 6, 17},    {"s0l", 2, 23, 9},
    {"end", 3, 0, 1},    {"cin", 3, 1, 1},    {"dst", 3, 2, 5},    {"stmp", 3, 7, 6},   {"vmask", 3, 13, 4},
    {"smask", 3, 17, 4}, {"s2l", 3, 21, 11},
};
const uint32_t brr_vp_nfields = sizeof brr_vp_fields / sizeof brr_vp_fields[0];
_Static_assert(sizeof brr_vp_fields / sizeof brr_vp_fields[0] == VPF_COUNT, "one row per enum vpf, in order");

static uint32_t vpf(const uint32_t* w, enum vpf f)
{
    const brr_field* d = &brr_vp_fields[f];
    return (w[d->word] >> d->shift) & ((1u << d->width) - 1u);
}

static void vpf_set(uint32_t* w, enum vpf f, uint32_t v)
{
    const brr_field* d = &brr_vp_fields[f];
    const uint32_t m = ((1u << d->width) - 1u) << d->shift;
    w[d->word] = (w[d->word] & ~m) | ((v << d->shift) & m);
}

/* The hardware keeps X in the top two bits of a swizzle and in the top bit of a mask; the IR keeps it lowest. */
static uint8_t vp_swz(uint32_t r)
{
    return (uint8_t)((r >> 6 & 3) | (r >> 4 & 3) << 2 | (r >> 2 & 3) << 4 | (r & 3) << 6);
}

static uint8_t vp_mask(uint32_t f)
{
    return (uint8_t)((f >> 3 & 1) | (f >> 2 & 1) << 1 | (f >> 1 & 1) << 2 | (f & 1) << 3);
}

static uint8_t lane_rep(uint8_t swz, int lane)
{
    return (uint8_t)(((swz >> (2 * lane)) & 3) * 0x55);
}

/* Kinds at and past VK_RET are flow ops, at and past VK_JUMP they carry an immediate target. */
enum { VK_ALU, VK_REP, VK_UNK, VK_RET, VK_JUMP_A, VK_JUMP, VK_CALL, VK_BJUMP, VK_BCALL };
typedef struct vp_opdef {
    uint8_t op;
    uint8_t reads; /* bit s: hardware source s */
    uint8_t kind;  /* VK_REP: the first swizzled lane is spread to all four (RPCS3 issue #19778 SCA RCP, EXP, LOG) */
} vp_opdef;
#define VU {BRR_OP_UNKNOWN, 0, VK_UNK}

/* Opcodes of envytools isa.rst, Mesa nvfx_shader.h and RPCS3 RSXVertexProgram.h; sources as Mesa nvfx_vertprog.c and
 * RPCS3 VertexProgramDecompiler.cpp read them: ADD reads src0 and src2, TXL src0 only (its unit sits in src1's
 * register bits). */
static const vp_opdef k_vp_vec[32] = {
    {BRR_OP_NOP, 0, VK_ALU}, {BRR_OP_MOV, 1, VK_ALU}, {BRR_OP_MUL, 3, VK_ALU}, {BRR_OP_ADD, 5, VK_ALU},
    {BRR_OP_MAD, 7, VK_ALU}, {BRR_OP_DP3, 3, VK_ALU}, {BRR_OP_DPH, 3, VK_ALU}, {BRR_OP_DP4, 3, VK_ALU},
    {BRR_OP_DST, 3, VK_ALU}, {BRR_OP_MIN, 3, VK_ALU}, {BRR_OP_MAX, 3, VK_ALU}, {BRR_OP_SLT, 3, VK_ALU},
    {BRR_OP_SGE, 3, VK_ALU}, {BRR_OP_ARL, 1, VK_ALU}, {BRR_OP_FRC, 1, VK_ALU}, {BRR_OP_FLR, 1, VK_ALU},
    {BRR_OP_SEQ, 3, VK_ALU}, {BRR_OP_SFL, 0, VK_ALU}, {BRR_OP_SGT, 3, VK_ALU}, {BRR_OP_SLE, 3, VK_ALU},
    {BRR_OP_SNE, 3, VK_ALU}, {BRR_OP_STR, 0, VK_ALU}, {BRR_OP_SSG, 1, VK_ALU}, VU /* ARR */, VU /* ARA */,
    {BRR_OP_TEX, 1, VK_ALU}, VU, VU, VU, VU, VU, VU,
};

/* Scalar ALU ops read src2. 0x08 jumps through A, 0x0A and 0x0B call an immediate target (RPCS3 decompiler; Mesa emits
 * CAL as 0x0B), 0x11 and 0x12 test TRANSFORM_BRANCH_BITS (RPCS3 BRB/CLB). LIT keeps a vector source. */
static const vp_opdef k_vp_sca[32] = {
    {BRR_OP_NOP, 0, VK_ALU},  {BRR_OP_MOV, 4, VK_ALU},    {BRR_OP_RCP, 4, VK_REP},   {BRR_OP_RCC, 4, VK_REP},
    {BRR_OP_RSQ, 4, VK_REP},  {BRR_OP_EXP, 4, VK_REP},    {BRR_OP_LOG, 4, VK_REP},   {BRR_OP_LIT, 4, VK_ALU},
    {BRR_OP_JUMP_A, 0, VK_JUMP_A}, {BRR_OP_JUMP, 0, VK_JUMP}, {BRR_OP_CALL, 0, VK_CALL}, {BRR_OP_CALL, 0, VK_CALL},
    {BRR_OP_RET, 0, VK_RET},  {BRR_OP_LG2, 4, VK_REP},    {BRR_OP_EX2, 4, VK_REP},   {BRR_OP_SIN, 4, VK_REP},
    {BRR_OP_COS, 4, VK_REP},  {BRR_OP_JUMP, 0, VK_BJUMP}, {BRR_OP_CALL, 0, VK_BCALL}, VU /* PUSHA */, VU /* POPA */,
    VU, VU, VU, VU, VU, VU, VU, VU, VU, VU, VU,
};

static void ins_init(brr_ins* in, uint32_t op, uint32_t hwop, uint32_t flags)
{
    memset(in, 0, sizeof *in);
    in->op = (uint16_t)op;
    in->hwop = (uint8_t)hwop;
    in->flags = (uint8_t)flags;
    in->target = in->end = BRR_NONE;
    in->dst.out = 0xFF;
    in->pred.cond = BRR_COND_TR;
    in->pred.swz = 0xE4;
}

static brr_src vp_src(const uint32_t* w, uint32_t k, uint32_t* pf)
{
    const uint32_t raw = k == 0 ? vpf(w, VPF_S0H) << 9 | vpf(w, VPF_S0L)
                         : k == 1 ? vpf(w, VPF_S1) : vpf(w, VPF_S2H) << 11 | vpf(w, VPF_S2L);
    brr_src s;
    memset(&s, 0, sizeof s);
    s.swz = vp_swz(raw >> 8 & 0xFF);
    s.mods = (uint8_t)((raw >> 16 & 1) | vpf(w, (enum vpf)(VPF_ABS0 + k)) << 1); /* abs0, abs1, d0b23 */
    switch (raw & 3) {
    case 0: /* Mesa and cgcomp fill unread sources with type 2, so only a read type 0 is refused */
        *pf |= BRR_PF_INVALID;
        memset(&s, 0, sizeof s);
        break;
    case 1:
        s.file = BRR_FILE_TEMP;
        s.index = (uint16_t)(raw >> 2 & 0x3F);
        break;
    case 2:
        s.file = BRR_FILE_INPUT;
        s.index = (uint16_t)vpf(w, VPF_INPUT);
        if (vpf(w, VPF_IIN))
            s.mods |= BRR_SRC_INDEXED;
        break;
    default:
        s.file = BRR_FILE_CONST;
        s.index = (uint16_t)vpf(w, VPF_CIDX);
        if (vpf(w, VPF_CIN))
            s.mods |= BRR_SRC_INDEXED;
        else if (s.index >= BRR_VP_CONST_DIRECT)
            s.file = BRR_FILE_ZERO;
        break;
    }
    if (s.mods & BRR_SRC_INDEXED) {
        s.areg = (uint8_t)vpf(w, VPF_ASEL);
        s.acomp = (uint8_t)vpf(w, VPF_ASWZ);
    }
    return s;
}

/* unit: 0 vector, 1 scalar, 2 flow. A cond of FL means the unit writes nothing (or the branch is never taken). */
static brr_pred vp_pred(const uint32_t* w, const brr_policy* p, int unit)
{
    brr_pred r = {BRR_COND_TR, 0xE4, 0};
    const uint32_t test = vpf(w, VPF_CTEST), cond = vpf(w, VPF_COND);
    const int on = unit == 0 ? (int)test : unit == 1 ? test && p->vp_test_scalar : test || p->vp_branch_test;
    if (unit < 2 && !test && cond == BRR_COND_FL && p->vp_fl_drops)
        r.cond = BRR_COND_FL;
    if (on && cond != BRR_COND_TR) {
        r.cond = (uint8_t)cond;
        r.swz = vp_swz(vpf(w, VPF_CCSWZ));
        r.cc = (uint8_t)vpf(w, VPF_CCSEL);
        if (unit == 2 && !p->vp_any_lane)
            r.swz = lane_rep(r.swz, 0);
    }
    return r;
}

static uint8_t vp_cc(const uint32_t* w, const brr_policy* p, int vec, int temp, int owns)
{
    const uint32_t b14 = vpf(w, VPF_D0B14), b29 = vpf(w, VPF_D0B29);
    int on;
    if (p->vp_cc_rule == BRR_VPCC_ENVY)
        on = b14 && b29 == (uint32_t)vec;
    else /* with no temp, an o[] the other unit owns is written to CC instead (RPCS3 VertexProgramDecompiler.cpp) */
        on = !temp && (vpf(w, VPF_DST) == 0x1F ? b14 || b29 : !owns);
    return on ? (uint8_t)(1 + vpf(w, VPF_CCSEL)) : 0;
}

/* One unit's temp, o[], A and CC writes. Returns 0 when it writes nothing. */
static int vp_dests(const uint32_t* w, const brr_policy* p, int vec, uint32_t op, brr_dst* d)
{
    const uint32_t t = vpf(w, vec ? VPF_VTMP : VPF_STMP), o = vpf(w, VPF_DST);
    const int temp = t != 0x3F, owns = o != 0x1F && vpf(w, VPF_VRES) == (uint32_t)vec;
    uint8_t m = vp_mask(vpf(w, vec ? VPF_VMASK : VPF_SMASK));
    if (!m && vec && p->vp_vec_mask0_all) /* scalar mask 0 writes nothing on hardware (RPCS3 issue #19778 SCA MOV #0) */
        m = 0xF;
    d->sat = (uint8_t)vpf(w, VPF_SAT);
    d->mask = m;
    if (op == BRR_OP_ARL) {
        d->file = BRR_FILE_ADDR;
        d->index = (uint8_t)(p->vp_arl_d024 ? vpf(w, VPF_ASEL) : t);
        return m != 0;
    }
    int keep = temp, out = owns;
    if (op == BRR_OP_TEX) /* with a temp, TXL never writes o[] (RPCS3 issue #19778 VEC TXL) */
        out = !temp && owns && p->vp_txl_out;
    else if (vec && temp && owns)
        keep = p->vp_vec_dual;
    d->cc = vp_cc(w, p, vec, temp, owns);
    if (keep) {
        d->file = BRR_FILE_TEMP;
        d->index = (uint8_t)t;
    }
    if (out)
        d->out = (uint8_t)o;
    return m && (keep || out || d->cc);
}

static int vp_alu(const uint32_t* w, const brr_policy* p, int vec, const vp_opdef* d, uint32_t hwop, brr_ins* in,
                  uint32_t* pf)
{
    ins_init(in, d->op, hwop, vec ? 0 : BRR_INS_SCALAR);
    in->pred = vp_pred(w, p, !vec);
    if (in->pred.cond == BRR_COND_FL || !vp_dests(w, p, vec, d->op, &in->dst))
        return 0;
    for (uint32_t k = 0; k < 3; k++)
        if (d->reads >> k & 1)
            in->src[in->nsrc++] = vp_src(w, k, pf);
    if (d->kind == VK_REP || (!vec && d->op == BRR_OP_MOV && p->vp_sca_mov_rep))
        in->src[0].swz = lane_rep(in->src[0].swz, 0);
    if (d->op == BRR_OP_TEX) {
        const uint32_t reg = vpf(w, VPF_S1) >> 2 & 0x3F; /* D2 bits 8-13: the unit, then bits no source explains */
        in->tex_kind = BRR_TEX_LOD;
        in->tex_unit = (uint8_t)(reg & 3);
        if (reg >> 2)
            *pf |= BRR_PF_DOUBTFUL;
        in->src[1] = in->src[0];
        if (p->vp_txl_lod_w) {
            in->src[1].swz = lane_rep(in->src[0].swz, 3);
        } else {
            memset(&in->src[1], 0, sizeof in->src[1]);
            in->src[1].file = BRR_FILE_ZERO;
            in->src[1].swz = 0xE4;
        }
        in->nsrc = 2;
    }
    return 1;
}

static uint32_t vp_target(const uint32_t* w, const brr_policy* p, uint32_t start)
{
    const uint32_t t = (p->vp_target_bit9 ? vpf(w, VPF_D0B23) << 9 : 0) | vpf(w, VPF_S2H) << 3 | vpf(w, VPF_S2L) >> 8;
    return p->vp_target_rel ? t + start : t;
}

/* The target is left as a store slot; brr_vp_decode turns it into an IR index. */
static int vp_flow(const uint32_t* w, const brr_policy* p, uint32_t start, const vp_opdef* d, uint32_t hwop,
                   brr_ins* in)
{
    ins_init(in, d->op, hwop, BRR_INS_SCALAR);
    in->branch_bit = 0xFF;
    if (d->kind == VK_BJUMP || d->kind == VK_BCALL) { /* a flow op has no scalar destination, so D3 is free */
        in->branch_bit = (uint8_t)(vpf(w, VPF_S2L) >> 2 & 0x1F);
        in->branch_if = (uint8_t)(vpf(w, VPF_S2L) >> 7 & 1);
    } else {
        in->pred = vp_pred(w, p, 2);
        if (in->pred.cond == BRR_COND_FL)
            return 0;
    }
    if (d->kind == VK_JUMP_A) {
        in->nsrc = 1;
        in->src[0].file = BRR_FILE_ADDR;
        in->src[0].swz = 0xE4;
        in->src[0].index = in->src[0].areg = (uint8_t)vpf(w, VPF_ASEL);
        in->src[0].acomp = (uint8_t)vpf(w, VPF_ASWZ);
    } else if (d->kind >= VK_JUMP) {
        in->target = (uint16_t)vp_target(w, p, start);
    }
    return 1;
}

/* One slot as 0-3 instructions: vector, scalar or flow, END. out[] is scratch past the returned count. */
static uint32_t vp_slot(const uint32_t* w, const brr_policy* p, uint32_t start, brr_ins out[3], uint32_t* pf)
{
    const uint32_t vop = vpf(w, VPF_VOP), sop = vpf(w, VPF_SOP), end = vpf(w, VPF_END);
    const vp_opdef *v = &k_vp_vec[vop], *s = &k_vp_sca[sop];
    uint32_t n = 0;
    if (vpf(w, VPF_D0B28) || vpf(w, VPF_D0B31))
        *pf |= BRR_PF_DOUBTFUL;
    if (v->kind == VK_UNK)
        ins_init(&out[n++], BRR_OP_UNKNOWN, vop, 0);
    else if (v->op != BRR_OP_NOP)
        n += (uint32_t)vp_alu(w, p, 1, v, vop, &out[n], pf);
    const uint32_t nv = n;
    int paired = 0;
    if (s->kind == VK_UNK)
        ins_init(&out[n++], BRR_OP_UNKNOWN, sop, BRR_INS_SCALAR);
    else if (s->kind >= VK_RET) /* a flow op reads the CC or A the vector op writes, as a scalar ALU op reads temps */
        paired = (!end || p->vp_end_branch) && vp_flow(w, p, start, s, sop, &out[n]);
    else
        paired = s->op != BRR_OP_NOP && vp_alu(w, p, 0, s, sop, &out[n], pf);
    n += (uint32_t)paired;
    if (paired && nv && v->kind != VK_UNK)
        out[0].flags |= (uint8_t)(BRR_INS_PAIR | (p->vp_snapshot ? BRR_INS_SNAPSHOT : 0));
    if (end)
        ins_init(&out[n++], BRR_OP_END, 0, 0);
    return n;
}

static uint32_t vp_successors(const brr_ins* b, uint32_t n, uint32_t* target)
{
    uint32_t fall = 1;
    *target = BRR_NONE;
    for (uint32_t i = 0; i < n; i++) {
        const brr_ins* in = &b[i];
        if (in->op == BRR_OP_JUMP || in->op == BRR_OP_CALL) {
            *target = in->target;
            if (in->op == BRR_OP_JUMP && in->branch_bit == 0xFF && in->pred.cond == BRR_COND_TR)
                fall = 0;
        } else if ((in->op == BRR_OP_RET && in->pred.cond == BRR_COND_TR) || in->op == BRR_OP_END) {
            fall = 0; /* under vp_end_branch an END slot keeps only its taken target */
        }
    }
    return fall;
}

static uint8_t lanes_of(uint8_t swz)
{
    uint8_t m = 0;
    for (int i = 0; i < 4; i++)
        m |= (uint8_t)(1u << ((swz >> (2 * i)) & 3));
    return m;
}

/* Whether the scalar or flow op of a pair reads what the vector op writes, so vp_snapshot changes what it sees. */
static int vp_hazard(const brr_ins* v, const brr_ins* s)
{
    for (uint32_t i = 0; i < s->nsrc; i++) {
        const brr_src* r = &s->src[i];
        if (r->file == BRR_FILE_TEMP && v->dst.file == BRR_FILE_TEMP && r->index == v->dst.index &&
            (lanes_of(r->swz) & v->dst.mask))
            return 1;
        if ((r->mods & BRR_SRC_INDEXED || r->file == BRR_FILE_ADDR) && v->dst.file == BRR_FILE_ADDR &&
            r->areg == v->dst.index && (v->dst.mask >> r->acomp & 1))
            return 1;
    }
    return s->pred.cond != BRR_COND_TR && v->dst.cc == s->pred.cc + 1 && (lanes_of(s->pred.swz) & v->dst.mask);
}

/* Each VP policy field's ambiguity bit for one slot: decode it again with the field flipped and compare. A slot's
 * instructions decide its successors, so an unchanged slot never changes the walk either. */
static uint32_t vp_amb(const uint32_t* w, const brr_policy* p, uint32_t start, const brr_ins* b, uint32_t n)
{
    uint32_t amb = 0;
    for (uint32_t f = offsetof(brr_policy, vp_cc_rule) / 2; f < sizeof(brr_policy) / 2; f++) {
        if (f == offsetof(brr_policy, vp_snapshot) / 2)
            continue;
        brr_policy q = *p;
        uint16_t v;
        memcpy(&v, (char*)&q + 2 * f, 2);
        v = (uint16_t)!v;
        memcpy((char*)&q + 2 * f, &v, 2);
        brr_ins alt[3];
        uint32_t pf = 0;
        if (vp_slot(w, &q, start, alt, &pf) != n || memcmp(alt, b, n * sizeof *b))
            amb |= 1u << f;
    }
    if (n >= 2 && (b[0].flags & BRR_INS_PAIR) && vp_hazard(&b[0], &b[1]))
        amb |= BRR_AMB(vp_snapshot);
    return amb;
}

/* Flags and resource tables, read back from the finished IR. */
static uint32_t vp_tables(brr_prog* o)
{
    uint32_t pf = 0;
    for (uint32_t i = 0; i < o->nins; i++) {
        const brr_ins* in = &o->ins[i];
        if (in->op == BRR_OP_JUMP || in->op == BRR_OP_CALL)
            pf |= BRR_PF_FLOW | BRR_PF_GOTO | (in->branch_bit != 0xFF ? BRR_PF_BRANCH_BITS : 0u);
        else if (in->op == BRR_OP_RET)
            pf |= BRR_PF_FLOW;
        else if (in->op == BRR_OP_JUMP_A)
            pf |= BRR_PF_FLOW | BRR_PF_INDIRECT | BRR_PF_ADDR;
        else if (in->op == BRR_OP_UNKNOWN)
            pf |= BRR_PF_UNKNOWN;
        else if (in->op == BRR_OP_TEX) {
            o->tex_units |= (uint16_t)(1u << in->tex_unit);
            o->tex_kinds[in->tex_unit] |= (uint8_t)(1u << in->tex_kind);
        }
        if (in->pred.cond != BRR_COND_TR || in->dst.cc)
            pf |= BRR_PF_CC;
        if (in->dst.file == BRR_FILE_TEMP)
            o->temps |= 1ull << in->dst.index;
        if (in->dst.file == BRR_FILE_ADDR)
            pf |= BRR_PF_ADDR | (in->dst.index > 1 ? BRR_PF_INVALID : 0u);
        if (in->dst.out != 0xFF) {
            if (in->dst.out < 16)
                o->out_lanes[in->dst.out] |= in->dst.mask;
            else
                pf |= BRR_PF_INVALID;
        }
        for (uint32_t k = 0; k < in->nsrc; k++) {
            const brr_src* s = &in->src[k];
            const int ix = (s->mods & BRR_SRC_INDEXED) != 0;
            if (ix)
                pf |= BRR_PF_ADDR;
            if (s->file == BRR_FILE_TEMP)
                o->temps |= 1ull << s->index;
            else if (s->file == BRR_FILE_INPUT)
                o->inputs |= ix ? 0xFFFFu : (uint16_t)(1u << s->index);
            else if (s->file == BRR_FILE_CONST && ix)
                pf |= BRR_PF_CONST_INDEXED;
            else if (s->file == BRR_FILE_CONST)
                o->vp_consts[s->index >> 6] |= 1ull << (s->index & 63);
        }
    }
    return pf;
}

/* The canon body: rebased to the lowest reached slot, with each immediate target rebased into the slot's header
 * word and cleared from the words, so a program loaded elsewhere with its targets moved hashes the same. When the
 * slot's vector op reads src2, whose swizzle, negate and abs bits hold the target, the words keep it as well. */
static void vp_canon(brr_prog* o, const brr_policy* p, uint32_t start)
{
    const uint32_t base = (o->flags & BRR_PF_INDIRECT) ? 0 : o->slot_of[0];
    uint32_t* c = o->canon + BRR_CANON_HEADER;
    *c++ = start - base;
    *c++ = o->nslots;
    for (uint32_t k = 0; k < o->nslots; k++) {
        uint32_t d[4], rel = o->slot_of[k] - base;
        memcpy(d, o->words[k], sizeof d);
        const uint32_t kind = k_vp_sca[vpf(d, VPF_SOP)].kind;
        if (kind >= VK_RET)
            rel |= 1u << 31;
        if (kind >= VK_JUMP)
            rel |= ((vp_target(d, p, start) - base) & 0x3FF) << 16;
        if (kind >= VK_JUMP && !(k_vp_vec[vpf(d, VPF_VOP)].reads & 4)) {
            vpf_set(d, VPF_S2H, 0);
            vpf_set(d, VPF_S2L, vpf(d, VPF_S2L) & 0xFF);
            if (p->vp_target_bit9)
                vpf_set(d, VPF_D0B23, 0);
        }
        *c++ = rel;
        memcpy(c, d, sizeof d);
        c += 4;
    }
}

/* The emit disagrees with the walk. Both read one private copy of the store, so this needs vp_slot to stop being a
 * pure function of its slot; the program is then refused, never written past its allocation. */
static int vp_changed(brr_prog* out)
{
    brr_prog_free(out);
    return BRR_DECODE_BAD_TARGET;
}

int brr_vp_decode(brr_prog* out, const uint32_t* caller_store, uint32_t start, const brr_policy* p)
{
    memset(out, 0, sizeof *out);
    if (start >= BRR_VP_SLOTS)
        return BRR_DECODE_BAD_START;
    /* One read: the walk and the emit each decode every slot, and must see the same words. */
    uint32_t store[BRR_VP_SLOTS * 4];
    memcpy(store, caller_store, sizeof store);

    /* Slots are marked as they are pushed, so each is decoded once and the stack never holds more than 544. */
    uint64_t seen[(BRR_VP_SLOTS + 63) / 64] = {0};
    uint16_t stack[BRR_VP_SLOTS];
    uint32_t sp = 0, nslots = 0, nins = 0, no_end = 0;
    brr_ins b[3];
    seen[start >> 6] |= 1ull << (start & 63);
    stack[sp++] = (uint16_t)start;
    while (sp) {
        const uint32_t s = stack[--sp];
        uint32_t pf = 0, t;
        const uint32_t n = vp_slot(store + 4 * s, p, start, b, &pf);
        const uint32_t fall = vp_successors(b, n, &t);
        nslots++;
        nins += n;
        if (t != BRR_NONE) {
            if (t >= BRR_VP_SLOTS)
                return BRR_DECODE_BAD_TARGET;
            if (!(seen[t >> 6] >> (t & 63) & 1)) {
                seen[t >> 6] |= 1ull << (t & 63);
                stack[sp++] = (uint16_t)t;
            }
        }
        if (fall && s + 1 == BRR_VP_SLOTS) {
            no_end = 1;
        } else if (fall && !(seen[(s + 1) >> 6] >> ((s + 1) & 63) & 1)) {
            seen[(s + 1) >> 6] |= 1ull << ((s + 1) & 63);
            stack[sp++] = (uint16_t)(s + 1);
        }
    }

    const int r = brr_prog_alloc(out, BRR_VERTEX, nins + no_end, nslots, 0, BRR_CANON_HEADER + 2 + 5 * nslots);
    if (r)
        return r;
    out->start = (uint16_t)start;

    uint16_t first[BRR_VP_SLOTS];
    uint32_t pf = no_end ? BRR_PF_NO_END : 0, amb = 0, i = 0, k = 0;
    for (uint32_t s = 0; s < BRR_VP_SLOTS; s++) {
        if (!(seen[s >> 6] >> (s & 63) & 1))
            continue;
        const uint32_t* w = store + 4 * s;
        memcpy(out->words[k], w, sizeof out->words[k]);
        out->slot_of[k] = (uint16_t)s;
        first[s] = (uint16_t)i;
        const uint32_t n = vp_slot(w, p, start, b, &pf);
        if (i + n + no_end > out->nins)
            return vp_changed(out);
        amb |= vp_amb(w, p, start, b, n);
        for (uint32_t j = 0; j < n; j++, i++) {
            out->ins[i] = b[j];
            out->ins[i].slot = (uint16_t)k;
        }
        k++;
    }
    if (no_end) { /* slot 543 falls through: the store ends there */
        ins_init(&out->ins[i], BRR_OP_END, 0, 0);
        out->ins[i++].slot = (uint16_t)(k - 1);
    }

    if (i != out->nins)
        return vp_changed(out);

    /* A slot that emits nothing falls through to a reached slot, so first[] always names an instruction; a call's
     * return site is the instruction after it for the same reason. */
    for (uint32_t j = 0; j < out->nins; j++) {
        brr_ins* in = &out->ins[j];
        if (in->op != BRR_OP_JUMP && in->op != BRR_OP_CALL)
            continue;
        const uint32_t t = in->target;
        if (t >= BRR_VP_SLOTS || !(seen[t >> 6] >> (t & 63) & 1) || first[t] >= out->nins ||
            (in->op == BRR_OP_CALL && j + 1 == out->nins))
            return vp_changed(out);
        in->target = first[t];
        out->ins[in->target].flags |= BRR_INS_LABEL;
        if (in->op == BRR_OP_CALL)
            out->ins[j + 1].flags |= BRR_INS_LABEL;
    }
    if (first[start] >= out->nins)
        return vp_changed(out);
    out->entry = first[start];
    out->flags = pf | vp_tables(out);
    out->ambiguous = amb;
    vp_canon(out, p, start);
    brr_prog_finish(out);
    return BRR_DECODE_OK;
}
