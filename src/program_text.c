/* SPDX-License-Identifier: MPL-2.0 */
/* brr_prog_text: a decoded program as assembly read from the IR (BRR_TEXT_ASM) or as the raw fields of every slot
 * (BRR_TEXT_FIELDS), for tests and the shader dump. Bounded like snprintf, with no allocation and no state. */
#include "program.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct text {
    char* buf;
    size_t cap, len;
} text;

/* Appends into whatever room is left and counts the rest, so the caller learns the full length. */
static void put(text* t, const char* fmt, ...)
{
    const int room = t->len < t->cap;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(room ? t->buf + t->len : NULL, room ? t->cap - t->len : 0, fmt, ap);
    va_end(ap);
    if (n > 0)
        t->len += (size_t)n;
}

static const char* const k_ops[] = {
    "NOP", "MOV", "MUL", "ADD", "MAD", "DP2", "DP2A", "DP3", "DPH", "DP4", "DST", "MIN", "MAX", "SLT", "SGE", "SLE",
    "SGT", "SNE", "SEQ", "SFL", "STR", "FRC", "FLR", "SSG", "RCP", "RCC", "RSQ", "EX2", "LG2", "EXP", "LOG", "LIT",
    "LIF", "SIN", "COS", "POW", "LRP", "DIV", "DIVSQ", "NRM", "REFL", "DDX", "DDY", "PK4", "UP4", "PK2", "UP2",
    "PKB", "UPB", "PK16", "UP16", "PKG", "UPG", "BEM", "ARL", "FENCT", "FENCB", "KIL", "TEX", "IF", "ELSE", "ENDIF",
    "LOOP", "REP", "ENDLOOP", "BRK", "JUMP", "JUMP_A", "CALL", "RET", "END", "UNKNOWN",
};
_Static_assert(sizeof k_ops / sizeof k_ops[0] == BRR_OP_COUNT, "a name for every op");

static const char* const k_flags[] = {
    "FLOW", "GOTO", "INDIRECT", "UNKNOWN", "DOUBTFUL", "INVALID", "KIL", "DERIV", "BRANCH_BITS", "ADDR",
    "LOOP_INDEX", "CC", "CONST_INDEXED", "NO_END", "UNSTRUCTURED",
};
static const char* const k_rules[] = {"TYPE2_ALU", "TYPE2_ALU_NOFENCE", "READ", "TYPE2_ANY"};
static const char* const k_kinds[] = {"plain", "proj", "bias", "lod", "grad", "bem", "bem_proj"};
static const char* const k_inputs[] = {"WPOS", "COL0", "COL1", "FOGC", "TEX0", "TEX1", "TEX2", "TEX3",
                                       "TEX4", "TEX5", "TEX6", "TEX7", "TEX8", "TEX9", "FACING"};
static const char* const k_conds[] = {"FL", "LT", "EQ", "LE", "GT", "NE", "GE", "TR"};
static const char* const k_scales[] = {"", " x2", " x4", " x8", " scale4", " /2", " /4", " /8"};
static const char k_lane[] = "xyzw";

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* "A|B|C" after `sep` for the set bits, "-" for none; a bit with no name prints as ?n. */
static void put_names(text* t, uint32_t bits, const char* const* names, uint32_t n, const char* sep)
{
    if (!bits)
        put(t, "%s-", sep);
    for (uint32_t b = 0; b < 32; b++)
        if (bits >> b & 1u) {
            if (b < n)
                put(t, "%s%s", sep, names[b]);
            else
                put(t, "%s?%u", sep, (unsigned)b);
            sep = "|";
        }
}

static void put_swz(text* t, uint8_t swz)
{
    put(t, ".%c%c%c%c", k_lane[swz & 3], k_lane[swz >> 2 & 3], k_lane[swz >> 4 & 3], k_lane[swz >> 6 & 3]);
}

static void put_mask(text* t, uint8_t mask)
{
    put(t, ".");
    for (int i = 0; i < 4; i++)
        if (mask >> i & 1)
            put(t, "%c", k_lane[i]);
}

static void put_input(text* t, char file, uint32_t index)
{
    if (index < COUNT(k_inputs))
        put(t, "%c[%s", file, k_inputs[index]);
    else
        put(t, "%c[%u", file, (unsigned)index);
}

static void put_pred(text* t, const brr_pred* pr)
{
    if (pr->cond == BRR_COND_TR)
        return;
    put(t, " (%s%s", pr->cond < COUNT(k_conds) ? k_conds[pr->cond] : "?", pr->cc ? "1" : "");
    put_swz(t, pr->swz);
    put(t, ")");
}

static void put_target(text* t, uint16_t target)
{
    if (target == BRR_NONE)
        put(t, " -> ?");
    else
        put(t, " -> @%u", (unsigned)target);
}

/* bare_zero: a texture LOD of 0 prints as plain "zero", having no constant behind it. */
static void put_src(text* t, int vp, const brr_src* s, int bare_zero)
{
    if (s->file == BRR_FILE_NONE || (s->file == BRR_FILE_ZERO && bare_zero)) {
        put(t, s->file == BRR_FILE_NONE ? "-" : "zero");
        return;
    }
    if (s->file == BRR_FILE_ADDR) {
        put(t, "A%u.%c", (unsigned)s->index, k_lane[s->acomp & 3]);
        return;
    }
    const int indexed = s->mods & BRR_SRC_INDEXED;
    put(t, "%s%s", s->mods & BRR_SRC_NEG ? "-" : "", s->mods & BRR_SRC_ABS ? "|" : "");
    switch (s->file) {
    case BRR_FILE_TEMP: put(t, "R%u", (unsigned)s->index); break;
    case BRR_FILE_HALF: put(t, "H%u", (unsigned)s->index); break;
    case BRR_FILE_INPUT:
        if (vp && indexed)
            put(t, "v[A%u.%c+%u]", (unsigned)s->areg, k_lane[s->acomp & 3], (unsigned)s->index);
        else if (vp)
            put(t, "v[%u]", (unsigned)s->index);
        else {
            put_input(t, s->mods & BRR_SRC_PERSP ? 'g' : 'f', s->index);
            if (indexed)
                put(t, "+aL+0x%x", (unsigned)s->disp);
            put(t, "]");
        }
        break;
    case BRR_FILE_CONST:
        if (!vp)
            put(t, "k%u", (unsigned)s->index);
        else if (indexed)
            put(t, "c[A%u.%c+%u]", (unsigned)s->areg, k_lane[s->acomp & 3], (unsigned)s->index);
        else
            put(t, "c[%u]", (unsigned)s->index);
        break;
    case BRR_FILE_ZERO: put(t, "zero(c[%u])", (unsigned)s->index); break;
    default: put(t, "?%u", (unsigned)s->file); break;
    }
    put_swz(t, s->swz);
    if (s->mods & BRR_SRC_ABS)
        put(t, "|");
    if (s->prec)
        put(t, ":p%u", (unsigned)s->prec);
}

static void put_dst(text* t, int vp, const brr_dst* d)
{
    const int out = vp && d->out != 0xFF;
    const char* reg = d->file == BRR_FILE_TEMP   ? "R"
                      : d->file == BRR_FILE_HALF ? "H"
                      : d->file == BRR_FILE_ADDR ? "A"
                                                 : NULL;
    if (reg) {
        put(t, "%s%u", reg, (unsigned)d->index);
        put_mask(t, d->mask);
        if (out)
            put(t, "+o[%u]", (unsigned)d->out);
    } else if (out) {
        put(t, "o[%u]", (unsigned)d->out);
        put_mask(t, d->mask);
    } else
        put(t, "-");
}

static void put_flow(text* t, int vp, const brr_ins* in)
{
    const unsigned op = in->op;
    put(t, "%s", k_ops[op]);
    if ((op == BRR_OP_JUMP || op == BRR_OP_CALL) && in->branch_bit != 0xFF)
        put(t, " bit%u==%u", (unsigned)in->branch_bit, (unsigned)in->branch_if);
    else if (op == BRR_OP_IF || op == BRR_OP_LOOP || op == BRR_OP_REP || op == BRR_OP_BRK || op == BRR_OP_JUMP ||
             op == BRR_OP_JUMP_A || op == BRR_OP_CALL || op == BRR_OP_RET)
        put_pred(t, &in->pred);
    if (op == BRR_OP_LOOP)
        put(t, " %u,%u,%+d", (unsigned)in->count, (unsigned)in->init, (int)in->incr);
    else if (op == BRR_OP_REP)
        put(t, " %u", (unsigned)in->count);
    else if (op == BRR_OP_JUMP_A) {
        put(t, " ");
        put_src(t, vp, &in->src[0], 0);
    }
    if (op == BRR_OP_IF || op == BRR_OP_ELSE || op == BRR_OP_LOOP || op == BRR_OP_REP || op == BRR_OP_ENDLOOP ||
        op == BRR_OP_BRK || op == BRR_OP_JUMP || op == BRR_OP_CALL)
        put_target(t, in->target);
}

static void put_ins(text* t, int vp, const brr_ins* in)
{
    const unsigned op = in->op;
    if (op >= BRR_OP_COUNT) {
        put(t, "op%u", op);
        return;
    }
    if (op == BRR_OP_UNKNOWN) {
        put(t, "UNKNOWN ?%c%02x", !vp ? 'f' : in->flags & BRR_INS_SCALAR ? 's' : 'v', (unsigned)in->hwop);
        return;
    }
    if (op >= BRR_OP_IF) {
        put_flow(t, vp, in);
        return;
    }
    if (op == BRR_OP_KIL) {
        put(t, "KIL");
        put_pred(t, &in->pred);
        return;
    }
    if (vp)
        put(t, "%s%s", in->flags & BRR_INS_SCALAR ? "sca " : "vec ", in->flags & BRR_INS_SNAPSHOT ? "| " : "");
    put(t, "%s", k_ops[op]);
    if (!vp && op != BRR_OP_TEX)
        put(t, "%c", "RHXQ"[in->dst.prec & 3]);
    if (in->dst.cc == 1 || in->dst.cc == 2)
        put(t, "C%u", (unsigned)in->dst.cc - 1);
    put(t, "%s%s ", in->dst.sat ? "_SAT" : "", in->dst.scale < COUNT(k_scales) ? k_scales[in->dst.scale] : " scale?");
    put_dst(t, vp, &in->dst);
    put_pred(t, &in->pred);
    if (op != BRR_OP_TEX) {
        for (unsigned i = 0; i < in->nsrc && i < 3; i++) {
            put(t, ", ");
            put_src(t, vp, &in->src[i], 0);
        }
        return;
    }
    put(t, ", ");
    put_src(t, vp, &in->src[0], 0);
    put(t, ", %s[%u]", vp ? "vtex" : "tex", (unsigned)in->tex_unit);
    if (in->tex_kind != BRR_TEX_PLAIN)
        put(t, " %s", in->tex_kind < COUNT(k_kinds) ? k_kinds[in->tex_kind] : "?");
    if (in->tex_kind == BRR_TEX_BIAS || in->tex_kind == BRR_TEX_LOD || in->tex_kind == BRR_TEX_GRAD) {
        put(t, " ");
        put_src(t, vp, &in->src[1], 1);
    }
    if (in->tex_kind == BRR_TEX_GRAD) {
        put(t, ", ");
        put_src(t, vp, &in->src[2], 0);
    }
    if (in->tex_bx2)
        put(t, " bx2");
}

/* %.9g gives back the exact float; a NaN or infinity keeps its payload as hex instead. */
static void put_float(text* t, uint32_t w)
{
    if ((w >> 23 & 0xFFu) == 0xFFu) {
        put(t, "%s:%08x", w & 0x7FFFFFu ? "nan" : "inf", (unsigned)w);
        return;
    }
    float f;
    memcpy(&f, &w, sizeof f);
    put(t, "%.9g", (double)f);
}

static void put_data(text* t, const brr_prog* p, uint32_t d)
{
    const uint32_t* w = p->words[d];
    put(t, "     data %u  (", (unsigned)d);
    for (int k = 0; k < 4; k++) {
        put(t, k ? ", " : "");
        put_float(t, w[k]);
    }
    put(t, ")  ; %08x %08x %08x %08x\n", (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3]);
}

static void put_header(text* t, const brr_prog* p, int vp)
{
    const unsigned long long id = p->id;
    if (vp)
        put(t, "vp start %u slots %u ins %u id %016llx\n", (unsigned)p->start, (unsigned)p->nslots, (unsigned)p->nins,
            id);
    else
        put(t, "fp slots %u size %u ins %u id %016llx\n", (unsigned)p->nslots, (unsigned)p->size, (unsigned)p->nins,
            id);
    put(t, "flags");
    put_names(t, p->flags, k_flags, COUNT(k_flags), " ");
    put(t, "\nambiguous");
    const char* sep = " ";
    if (!p->ambiguous)
        put(t, " -");
    for (uint32_t b = 0; b < 32; b++)
        if (p->ambiguous >> b & 1u) {
            const char* name = brr_policy_name(b);
            if (name)
                put(t, "%s%s", sep, name);
            else
                put(t, "%s?%u", sep, (unsigned)b);
            sep = "|";
        }
    if (!vp) {
        put(t, "\nslot rules");
        put_names(t, p->slot_rules, k_rules, COUNT(k_rules), " ");
    }
    put(t, "\nin");
    if (!p->inputs)
        put(t, " -");
    for (int pass = 0; pass < 2; pass++) {
        const uint32_t bits = pass ? p->input_persp : p->inputs;
        if (pass && bits)
            put(t, " persp");
        for (uint32_t b = 0; b < 16; b++)
            if (bits >> b & 1u) {
                if (vp)
                    put(t, " v[%u]", (unsigned)b);
                else {
                    put(t, " ");
                    put_input(t, 'f', b);
                    put(t, "]");
                }
            }
    }
    if (vp) {
        put(t, "\nout");
        int any = 0;
        for (uint32_t n = 0; n < 16; n++)
            if (p->out_lanes[n]) {
                put(t, " o[%u]", (unsigned)n);
                put_mask(t, p->out_lanes[n]);
                any = 1;
            }
        if (!any)
            put(t, " -");
    }
    put(t, "\ntex");
    if (!p->tex_units)
        put(t, " -");
    for (uint32_t u = 0; u < 16; u++)
        if (p->tex_units >> u & 1u) {
            put(t, " %u:", (unsigned)u);
            put_names(t, p->tex_kinds[u], k_kinds, COUNT(k_kinds), "");
        }
    put(t, "\nconst");
    if (vp) {
        int any = 0;
        for (uint32_t n = 0; n < 512;) {
            if (!(p->vp_consts[n >> 6] >> (n & 63) & 1u)) {
                n++;
                continue;
            }
            uint32_t m = n;
            while (m + 1 < 512 && (p->vp_consts[(m + 1) >> 6] >> ((m + 1) & 63) & 1u))
                m++;
            put(t, m > n ? " c[%u-%u]" : " c[%u]", (unsigned)n, (unsigned)m);
            n = m + 1;
            any = 1;
        }
        if (!any)
            put(t, " -");
    } else {
        if (!p->nconst || !p->const_offset)
            put(t, " -");
        for (uint32_t k = 0; k < p->nconst && p->const_offset; k++)
            put(t, " k%u@0x%04x", (unsigned)k, (unsigned)p->const_offset[k]);
    }
    put(t, "\n");
}

/* Data slots [*next, end) that are data, and *next moved to end. */
static void put_data_to(text* t, const brr_prog* p, uint32_t* next, uint32_t end)
{
    for (; p->is_data && *next < end && *next < p->nslots; (*next)++)
        if (p->is_data[*next])
            put_data(t, p, *next);
}

static void put_asm(text* t, const brr_prog* p, int vp)
{
    put_header(t, p, vp);
    uint32_t next = 0; /* data slots below this one are printed */
    for (uint32_t i = 0; i < p->nins; i++) {
        const brr_ins* in = &p->ins[i];
        /* A block marker owns no slot: it only borrows its block's, which would print that slot twice. */
        const int marker = in->op == BRR_OP_ELSE || in->op == BRR_OP_ENDIF || in->op == BRR_OP_ENDLOOP;
        const int has = !marker && in->slot < p->nslots && p->words;
        if (!marker)
            put_data_to(t, p, &next, in->slot);
        const char label = in->flags & BRR_INS_LABEL ? '@' : ' ';
        if (marker)
            put(t, "%4u %c%-4s ", (unsigned)i, label, "-");
        else
            put(t, "%4u %c%-4u ", (unsigned)i, label,
                (unsigned)(vp && p->slot_of && in->slot < p->nslots ? p->slot_of[in->slot] : in->slot));
        put_ins(t, vp, in);
        if (has) {
            const uint32_t* w = p->words[in->slot];
            put(t, "  ; %08x %08x %08x %08x\n", (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3]);
        } else
            put(t, "  ; -\n");
        if (!marker)
            put_data_to(t, p, &next, (uint32_t)in->slot + 2u); /* the constant slot that follows this one */
    }
    put_data_to(t, p, &next, p->nslots);
}

static void put_at(text* t, const char* name, uint16_t v)
{
    if (v == BRR_NONE)
        put(t, " =%s=?", name);
    else
        put(t, " =%s=@%u", name, (unsigned)v);
}

/* What the IR made of a slot, beside its raw fields; the leading '=' keeps a field parser off it. */
static void put_overlays(text* t, int vp, const brr_ins* in)
{
    const unsigned op = in->op;
    if (vp) {
        if (op == BRR_OP_TEX)
            put(t, " =txu=%u", (unsigned)in->tex_unit);
        if (op == BRR_OP_JUMP || op == BRR_OP_CALL)
            put_at(t, "tgt", in->target);
        if ((op == BRR_OP_JUMP || op == BRR_OP_CALL) && in->branch_bit != 0xFF)
            put(t, " =bbit=%u =bif=%u", (unsigned)in->branch_bit, (unsigned)in->branch_if);
    } else if (op == BRR_OP_IF) {
        put_at(t, "else", in->target);
        put_at(t, "fend", in->end);
    } else if (op == BRR_OP_LOOP || op == BRR_OP_REP) {
        put_at(t, "fend", in->end);
        put(t, " =count=%u =init=%u =incr=%d", (unsigned)in->count, (unsigned)in->init, (int)in->incr);
    }
}

static void put_fields(text* t, const brr_prog* p, int vp)
{
    uint32_t nf;
    const brr_field* f = brr_prog_fields(vp ? BRR_VERTEX : BRR_FRAGMENT, &nf);
    uint32_t j = 0; /* IR instructions come in slot order */
    for (uint32_t i = 0; i < p->nslots && p->words; i++) {
        const uint32_t* w = p->words[i];
        if (!vp && p->is_data && p->is_data[i]) {
            put(t, "%u: data c0=0x%x c1=0x%x c2=0x%x c3=0x%x\n", (unsigned)i, (unsigned)w[0], (unsigned)w[1],
                (unsigned)w[2], (unsigned)w[3]);
            continue;
        }
        put(t, "%u:", vp && p->slot_of ? (unsigned)p->slot_of[i] : (unsigned)i);
        for (uint32_t k = 0; k < nf; k++) {
            const brr_field* e = &f[k];
            const char* name = e->name ? e->name : "?";
            if (e->word > 3 || !e->width || e->shift + e->width > 32)
                put(t, " %s=?", name);
            else
                put(t, " %s=0x%x", name, (unsigned)(w[e->word] >> e->shift & (0xFFFFFFFFu >> (32 - e->width))));
        }
        for (; j < p->nins && p->ins[j].slot < i; j++)
            ;
        for (; j < p->nins && p->ins[j].slot == i; j++)
            put_overlays(t, vp, &p->ins[j]);
        put(t, "\n");
    }
}

size_t brr_prog_text(const brr_prog* p, int mode, char* buf, size_t cap)
{
    text t = {buf, buf ? cap : 0, 0};
    if (t.cap)
        buf[0] = '\0';
    if (!p)
        return 0;
    const int vp = p->stage == BRR_VERTEX;
    if (mode == BRR_TEXT_ASM)
        put_asm(&t, p, vp);
    else if (mode == BRR_TEXT_FIELDS)
        put_fields(&t, p, vp);
    return t.len;
}
