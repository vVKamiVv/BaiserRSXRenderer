/* SPDX-License-Identifier: MPL-2.0 */
/* The HLSL emitter. Each instruction becomes one value (its operation, then scale, saturate and precision) and the
 * writes of that value under the predicate; DXC removes what nothing reads.
 *
 * Every value is `precise`, so the same instructions give the same position in every shader. The helpers say so too:
 * DXC carries it into the functions a value calls for DXIL, but not for SPIR-V. A not-equal is written !(x == y): DXC
 * compiles x != y to a compare that fails for NaN on SPIR-V and passes on DXIL. */
#include "hlsl.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The one place each default lives, beside the sources it follows and the readings it sets aside. */
const brr_hlsl_policy brr_hlsl_policy_default = {
    .fp_alias = 1,      /* RPCS3 RegisterDependencyPass.cpp; its interpreter and ps3recomp keep two files */
    .fp16_trunc = 1,    /* RPCS3 FragmentProgramDecompiler.cpp clamp16; ps3recomp clamps to +-65504 */
    .fp_fx_steps = 1,   /* NV_fragment_program: fx12 is s1.10, and out-of-range values go to the nearest one; RPCS3
                           and ps3recomp only clamp */
    .fp_sat_first = 1,  /* RPCS3 FragmentProgramDecompiler.cpp; ps3recomp takes the abs first */
    .fp_cc_clamped = 1, /* RPCS3's decompiler and interpreter both test the saturated value; for a write to CC alone
                           its decompiler takes it before saturate */
    .fp_loop_init = 1,  /* Mesa nvfx_shader.h and cgcomp encode a start and a step; RPCS3 counts from 0 by 1 */
    .fp_nrm_z = 1,      /* RPCS3's decompiler and interpreter; ps3recomp 1.0 */
    .vp_mul_zero = 1,   /* NV_vertex_program, and a game's UI depends on it (ps3recomp rsx_vp_decompiler.c); RPCS3 and
                           NV_vertex_program2 are IEEE */
    .vp_arl_trunc = 0,  /* NV_vertex_program and _program2 floor, as does ps3recomp; RPCS3 truncates */
};

typedef struct em {
    char* s;
    size_t len, cap;
    int oom;
    const brr_prog* p;
    const brr_hlsl_key* key;
    const brr_hlsl_policy* pol;
    uint64_t r, h;                   /* TEMP and HALF registers the program or its outputs use */
    uint16_t loop[BRR_FP_MAX_DEPTH]; /* IR index of each open LOOP; REP has no aL, so it is not here */
    uint32_t nloop;
    uint32_t counted; /* the instructions of this straight run before this one are in `steps` */
} em;

static void put(em* e, const char* fmt, ...)
{
    while (!e->oom) {
        va_list ap;
        va_start(ap, fmt);
        const int n = vsnprintf(e->s ? e->s + e->len : NULL, e->cap - e->len, fmt, ap);
        va_end(ap);
        if (n >= 0 && (size_t)n < e->cap - e->len) {
            e->len += (size_t)n;
            return;
        }
        const size_t cap = n < 0 ? 0 : e->cap * 2 + (size_t)n + 4096;
        char* s = cap ? realloc(e->s, cap) : NULL;
        if (!s) {
            e->oom = 1;
            return;
        }
        e->s = s;
        e->cap = cap;
    }
}

/* ---- the fixed text ---- */

static const char k_varyings[] =
    "struct V {\n  float4 pos : SV_Position;\n"
#define VARYING(n) "  [[vk::location(" #n ")]] float4 t" #n " : TEXCOORD" #n ";\n"
    VARYING(0) VARYING(1) VARYING(2) VARYING(3) VARYING(4) VARYING(5) VARYING(6) VARYING(7) VARYING(8) VARYING(9)
    VARYING(10) VARYING(11) VARYING(12) VARYING(13) VARYING(14);
/* Vulkan leaves a point's size undefined unless the vertex shader writes it (SDL_gpu.h); Direct3D 12's points are one
 * pixel. */
static const char k_point_size[] = "#ifdef __spirv__\n  [[vk::builtin(\"PointSize\")]] float size : PSIZE;\n#endif\n";
/* t0-t14 are COL0, COL1, BFC0, BFC1, FOGC and TEX0-TEX9. This is the o[] each one comes from (RPCS3
 * GLVertexProgram.cpp, which reads TEX9 from o[6]). */
static const uint8_t k_vary_out[15] = {1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 6};

/* sat uses min and max, which drop a NaN on both targets; saturate() leaves a NaN undefined on SPIR-V. */
static const char k_common[] =
    "precise float4 T(bool4 b) { return select(b, (float4)1.0, (float4)0.0); }\n"
    "precise float4 sat(float4 x) { return min(max(x, 0.0), 1.0); }\n"
    "precise float4 sum2(float4 p) { return (p.x + p.y).xxxx; }\n"
    "precise float4 sum3(float4 p) { return (p.x + p.y + p.z).xxxx; }\n"
    "precise float4 sum4(float4 p) { return (p.x + p.y + p.z + p.w).xxxx; }\n"
    "precise float4 dist(float4 p, float4 a, float4 b) { return float4(1.0, p.y, a.z, b.w); }\n"
    "precise float4 lit4(float4 s) {\n"
    "  precise const float w = clamp(s.w, -127.99609375, 127.99609375);\n"
    "  precise const float z = w == 0.0 ? 1.0 : exp2(w * log2(max(s.y, 0.0)));\n"
    "  return float4(1.0, max(s.x, 0.0), s.x > 0.0 ? z : 0.0, 1.0);\n}\n";

static const char k_vertex[] =
    "[[vk::binding(0, 1)]] cbuffer State : register(b0, space1) {\n"
    "  float4 pos_scale; float4 pos_offset; uint branch_bits;\n};\n"
    "static int4 A0 = 0, A1 = 0;\n"
    "precise float4 rcc(float4 x) {\n"
    "  const uint4 u = asuint(1.0 / x);\n"
    "  precise const float4 r = asfloat((u & 0x80000000u) | clamp(u & 0x7fffffffu, 0x1f800000u, 0x5f800000u));\n"
    "  return select(isnan(x), x, r);\n}\n"
    "precise float4 exp4(float4 s) {\n"
    "  precise const float t = s.x, f = floor(t);\n"
    "  return float4(exp2(f), isinf(t) ? 0.0 : t - f, exp2(t), 1.0);\n}\n"
    "precise float4 log4(float4 s) {\n"
    "  const uint m = asuint(s.x) & 0x7fffffffu;\n"
    "  precise const float v = asfloat(m < 0x00800000u ? 0xff800000u : m);\n"
    "  if (m < 0x00800000u || m >= 0x7f800000u) return float4(v, 1.0, v, 1.0);\n"
    "  return float4(float(int(m >> 23) - 127), asfloat((m & 0x7fffffu) | 0x3f800000u), log2(v), 1.0);\n}\n";

/* Under fp16_trunc f32tof16 meets only values that are halves already, so how it rounds does not matter. */
static const char k_fragment[] =
    "[[vk::binding(0, 3)]] cbuffer State : register(b0, space3) { float4 wpos; float4 fog; };\n"
    "static precise float rw = 0.0;\n" /* 1 / clip w */
    "precise float2 halves(float x) { const uint u = asuint(x); return f16tof32(uint2(u & 0xffffu, u >> 16)); }\n"
    "precise float lo(float r, float h) { return asfloat((asuint(r) & 0xffff0000u) | f32tof16(h)); }\n"
    "precise float hi(float r, float h) { return asfloat((asuint(r) & 0xffffu) | f32tof16(h) << 16); }\n"
    "precise float4 proj(float4 s) { return float4(s.xyz / s.w, s.w); }\n"
    "precise float4 bem(float4 a, float4 b, float4 c) { return a.xyxy + b.xxxx * c.xzxz + b.yyyy * c.ywyw; }\n"
    "precise float4 divsq(float4 a, float4 b) { return select(a == 0.0, (float4)0.0, a / sqrt(abs(b))); }\n"
    "precise float4 lif(float4 s) { return float4(1.0, s.y, s.y > 0.0 ? exp2(s.w) : 0.0, 1.0); }\n"
    "precise float4 refl(float4 a, float4 b) { return a - 2.0 * dot(b, a) * b; }\n"
    "precise float4 bits(uint u) { return asfloat(u).xxxx; }\n"
    "precise float4 pk8(uint4 b) { return bits(b.x | b.y << 8 | b.z << 16 | b.w << 24); }\n"
    "uint4 up8(float4 s) { return (asuint(s.x) >> uint4(0, 8, 16, 24)) & 255u; }\n"
    "precise float4 pk4(float4 s) { return pk8(uint4(int4(round(clamp(s, -1.0, 1.0) * 127.0))) & 255u); }\n"
    "precise float4 up4(float4 s) { return max(float4(int4(up8(s) << 24) >> 24) / 127.0, -1.0); }\n"
    "precise float4 pkb(float4 s) { return pk8(uint4(round(sat(s) * 255.0))); }\n"
    "precise float4 upb(float4 s) { return float4(up8(s)) / 255.0; }\n"
    "precise float4 pk16(float4 s) { const uint4 u = uint4(round(sat(s) * 65535.0)); return bits(u.x | u.y << 16); }\n"
    "precise float4 up16(float4 s) { return float2(asuint(s.x) & 0xffffu, asuint(s.x) >> 16).xyxy / 65535.0; }\n"
    "precise float4 pk2(float4 s) { const float4 h = f16(s); return bits(f32tof16(h.x) | f32tof16(h.y) << 16); }\n"
    "precise float4 up2(float4 s) { return halves(s.x).xyxy; }\n"
    "precise float4 pkg(float4 s) {\n"
    "  precise const float4 c = sat(s);\n"
    "  return pkb(select(c <= 0.0031308, c * 12.92, 1.055 * pow(c, 1.0 / 2.4) - 0.055));\n}\n"
    "precise float4 upg(float4 s) {\n"
    "  precise const float4 c = upb(s);\n"
    "  return select(c <= 0.04045, c / 12.92, pow((c + 0.055) / 1.055, 2.4));\n}\n";

/* ---- operands ---- */

enum { TEXT = 160 }; /* room for one operand or condition: a name, a swizzle and every modifier */

static void swizzle(char b[6], uint8_t swz)
{
    b[0] = '.';
    for (int i = 0; i < 4; i++)
        b[1 + i] = "xyzw"[swz >> 2 * i & 3];
    b[5] = '\0';
}

static void src_text(const em* e, const brr_src* s, char b[TEXT])
{
    const int vp = e->p->stage == BRR_VERTEX, indexed = s->mods & BRR_SRC_INDEXED;
    const unsigned n = s->index;
    char v[64], sw[6];
    switch (s->file) {
    case BRR_FILE_TEMP: snprintf(v, sizeof v, "r%u", n); break;
    case BRR_FILE_HALF: snprintf(v, sizeof v, "h%u", n); break;
    case BRR_FILE_INPUT:
        if (indexed && vp)
            snprintf(v, sizeof v, "in_v[(%u + A%u.%c) & 15]", n, s->areg & 1u, "xyzw"[s->acomp & 3]);
        else if (indexed && e->nloop)
            snprintf(v, sizeof v, "in_tex(%u + aL%u)", (unsigned)s->disp, (unsigned)e->loop[e->nloop - 1]);
        else if (indexed)
            snprintf(v, sizeof v, "in_tex(%u)", (unsigned)s->disp);
        else
            snprintf(v, sizeof v, "i%u", n);
        break;
    case BRR_FILE_CONST:
        if (indexed)
            snprintf(v, sizeof v, "c_at(%u + A%u.%c)", n, s->areg & 1u, "xyzw"[s->acomp & 3]);
        else
            snprintf(v, sizeof v, "k%u[%u]", n / BRR_HLSL_CBUF, n % BRR_HLSL_CBUF);
        break;
    default: snprintf(v, sizeof v, "((float4)0.0)"); break; /* ZERO */
    }
    swizzle(sw, s->swz);
    /* COL0, COL1 and FACING ignore the precision modifier, and a half is already one (RPCS3). */
    const int plain = s->file == BRR_FILE_INPUT && !indexed && (n == 1 || n == 2 || n == 14);
    const char *in = "", *out = "";
    switch (plain ? 0 : s->prec) {
    case 1: out = s->file == BRR_FILE_HALF ? "" : "f16"; break;
    case 2: out = "fx12"; break;
    case 3: out = "fx9"; break;
    case 4: *(e->pol->fp_sat_first ? &in : &out) = "sat"; break;
    default: break;
    }
    snprintf(b, TEXT, "(%s%s(%s(%s(%s%s%s))))", s->mods & BRR_SRC_NEG ? "-" : "", out,
             s->mods & BRR_SRC_ABS ? "abs" : "", in, v, sw, s->mods & BRR_SRC_PERSP ? " * rw" : "");
}

/* The predicate as a bool4, one lane per swizzled CC lane. */
static void test_text(const brr_pred* q, char b[TEXT])
{
    char sw[6];
    const unsigned c = q->cc & 1u;
    swizzle(sw, q->swz);
    switch (q->cond & 7) {
    case 0: snprintf(b, TEXT, "((bool4)false)"); break;
    case 1: snprintf(b, TEXT, "(cc%u%s < 0.0)", c, sw); break;
    case 2: snprintf(b, TEXT, "(cc%u%s == 0.0)", c, sw); break;
    case 3: snprintf(b, TEXT, "(cc%u%s <= 0.0)", c, sw); break;
    case 4: snprintf(b, TEXT, "(cc%u%s > 0.0)", c, sw); break;
    case 5: snprintf(b, TEXT, "(!(cc%u%s == 0.0))", c, sw); break;
    case 6: snprintf(b, TEXT, "(cc%u%s >= 0.0)", c, sw); break;
    default: snprintf(b, TEXT, "((bool4)true)"); break;
    }
}

/* ---- values ---- */

/* $0-$2 are the operands; M() multiplies by the stage's rule for 0 * x. */
static const char* const k_expr[BRR_OP_COUNT] = {
    [BRR_OP_MOV] = "$0",
    [BRR_OP_MUL] = "M($0, $1)",
    [BRR_OP_ADD] = "$0 + $1",
    [BRR_OP_MAD] = "M($0, $1) + $2",
    [BRR_OP_DP2] = "sum2(M($0, $1))",
    [BRR_OP_DP2A] = "sum2(M($0, $1)) + $2",
    [BRR_OP_DP3] = "sum3(M($0, $1))",
    [BRR_OP_DPH] = "sum3(M($0, $1)) + $1.w",
    [BRR_OP_DP4] = "sum4(M($0, $1))",
    [BRR_OP_DST] = "dist(M($0, $1), $0, $1)",
    [BRR_OP_MIN] = "min($0, $1)",
    [BRR_OP_MAX] = "max($0, $1)",
    [BRR_OP_SLT] = "T($0 < $1)",
    [BRR_OP_SGE] = "T($0 >= $1)",
    [BRR_OP_SLE] = "T($0 <= $1)",
    [BRR_OP_SGT] = "T($0 > $1)",
    [BRR_OP_SNE] = "T(!($0 == $1))",
    [BRR_OP_SEQ] = "T($0 == $1)",
    [BRR_OP_SFL] = "(float4)0.0",
    [BRR_OP_STR] = "(float4)1.0",
    [BRR_OP_FRC] = "frac($0)",
    [BRR_OP_FLR] = "floor($0)",
    [BRR_OP_SSG] = "float4(sign($0))",
    [BRR_OP_RCP] = "1.0 / $0",
    [BRR_OP_RCC] = "rcc($0)",
    [BRR_OP_RSQ] = "1.0 / sqrt(abs($0))",
    [BRR_OP_EX2] = "exp2($0)",
    [BRR_OP_LG2] = "log2($0)",
    [BRR_OP_EXP] = "exp4($0)",
    [BRR_OP_LOG] = "log4($0)",
    [BRR_OP_LIT] = "lit4($0)",
    [BRR_OP_LIF] = "lif($0)",
    [BRR_OP_SIN] = "sin($0)",
    [BRR_OP_COS] = "cos($0)",
    [BRR_OP_POW] = "pow($0, $1)",
    [BRR_OP_LRP] = "$0 * $1 + (1.0 - $0) * $2",
    [BRR_OP_DIV] = "$0 / $1",
    [BRR_OP_DIVSQ] = "divsq($0, $1)",
    [BRR_OP_NRM] = "nrm($0)",
    [BRR_OP_REFL] = "refl($0, $1)",
    [BRR_OP_DDX] = "ddx($0)",
    [BRR_OP_DDY] = "ddy($0)",
    [BRR_OP_PK4] = "pk4($0)",
    [BRR_OP_UP4] = "up4($0)",
    [BRR_OP_PK2] = "pk2($0)",
    [BRR_OP_UP2] = "up2($0)",
    [BRR_OP_PKB] = "pkb($0)",
    [BRR_OP_UPB] = "upb($0)",
    [BRR_OP_PK16] = "pk16($0)",
    [BRR_OP_UP16] = "up16($0)",
    [BRR_OP_PKG] = "pkg($0)",
    [BRR_OP_UPG] = "upg($0)",
    [BRR_OP_BEM] = "bem($0, $1, $2)",
    [BRR_OP_ARL] = "$0",
};

static void put_expr(em* e, const char* t, char src[3][TEXT])
{
    while (*t) {
        if (*t == '$') {
            put(e, "%s", src[t[1] - '0']);
            t += 2;
            continue;
        }
        const size_t n = strcspn(t, "$");
        put(e, "%.*s", (int)n, t);
        t += n;
    }
}

static uint32_t sampler_slot(const brr_prog* p, uint32_t unit)
{
    uint32_t n = 0;
    for (uint32_t u = 0; u < unit; u++)
        n += p->tex_units >> u & 1u;
    return n;
}

static int is_shadow(const em* e, uint32_t unit) /* HLSL has no compare on a 3D texture */
{
    return e->p->stage == BRR_FRAGMENT && e->key->shadow >> unit & 1 && (e->key->tex_dim[unit] & 3) != BRR_DIM_3D;
}

/* Which of the two sets of w, v and p an instruction uses. A pair that reads before it writes needs both at once. One
 * set per instruction would read more simply, but DXC's time grows faster than the number of variables: 1000 fp16
 * instructions took it ten times as long. */
static unsigned set_of(const em* e, uint32_t i)
{
    return i && e->p->ins[i - 1].flags & BRR_INS_SNAPSHOT;
}

/* w = the texel. The coordinate goes to q<i> first, because several of its lanes are used. */
static void put_tex(em* e, uint32_t i, const brr_ins* in, char src[3][TEXT])
{
    static const char* const k_grad[4] = {".xy", ".xx * float2(1.0, 0.0)", ".xyz", ".xyz"};
    static const char* const k_base[] = {
        [BRR_TEX_PLAIN] = "$0", [BRR_TEX_PROJ] = "proj($0)", [BRR_TEX_BIAS] = "$0", [BRR_TEX_LOD] = "$0",
        [BRR_TEX_GRAD] = "$0", [BRR_TEX_BEM] = "bem($0, $1, $2)", [BRR_TEX_BEM_PROJ] = "proj(bem($0, $1, $2))"};
    const uint32_t unit = in->tex_unit & 15u, dim = e->key->tex_dim[unit] & 3u;
    const unsigned n = i, slot = sampler_slot(e->p, unit);
    const int lod = in->tex_kind == BRR_TEX_LOD;
    char at[32];
    if (dim == BRR_DIM_1D) /* SDL has no 1D textures: a 2D one of height 1 */
        snprintf(at, sizeof at, "float2(q%u.x, 0.5)", n);
    else
        snprintf(at, sizeof at, "q%u.%s", n, dim == BRR_DIM_2D ? "xy" : "xyz");
    put(e, "const float4 q%u = ", n);
    put_expr(e, k_base[in->tex_kind], src);
    put(e, "; w%u = ", set_of(e, i));
    if (is_shadow(e, unit)) /* 2D compares lane z, a cube lane w; a bias, gradient or explicit LOD is dropped (RPCS3) */
        put(e, "t%u.%s(s%u, %s, q%u.%c).xxxx", slot, lod ? "SampleCmpLevelZero" : "SampleCmp", slot, at, n,
            dim == BRR_DIM_CUBE ? 'w' : 'z');
    else if (lod || in->tex_kind == BRR_TEX_BIAS)
        put(e, "t%u.%s(s%u, %s, %s.x)", slot, lod ? "SampleLevel" : "SampleBias", slot, at, src[1]);
    else if (in->tex_kind == BRR_TEX_GRAD)
        put(e, "t%u.SampleGrad(s%u, %s, %s%s, %s%s)", slot, slot, at, src[1], k_grad[dim], src[2], k_grad[dim]);
    else
        put(e, "t%u.Sample(s%u, %s)", slot, slot, at);
    put(e, "%s;", in->tex_bx2 ? " * 2.0 - 1.0" : "");
}

/* A result whose lanes are all halves already, so converting it again would change nothing. */
static int half_result(const brr_ins* in)
{
    if (in->dst.scale && in->dst.scale != 4)
        return 0;
    if (in->op >= BRR_OP_SLT && in->op <= BRR_OP_STR)
        return 1;
    if (in->op != BRR_OP_MOV && in->op != BRR_OP_MIN && in->op != BRR_OP_MAX)
        return 0;
    for (uint32_t k = 0; k < in->nsrc; k++)
        if (in->src[k].file != BRR_FILE_HALF)
            return 0;
    return 1;
}

static int is_pack(uint32_t op)
{
    return op == BRR_OP_PK4 || op == BRR_OP_PK2 || op == BRR_OP_PKB || op == BRR_OP_PK16 || op == BRR_OP_PKG;
}

static int is_value(uint32_t op)
{
    return k_expr[op] || op == BRR_OP_TEX;
}

/* Reads everything the instruction reads. A value op sets w, its result; v, that result scaled and in its precision;
 * and p, its predicate. A flow op declares c<i>, whether it is taken. */
static void put_eval(em* e, uint32_t i)
{
    static const char* const k_scale[8] = {"", " * 2.0", " * 4.0", " * 8.0", "", " * 0.5", " * 0.25", " * 0.125"};
    const brr_ins* in = &e->p->ins[i];
    const unsigned n = i, s = set_of(e, i);
    char src[3][TEXT] = {{0}}, t[TEXT];
    if (!is_value(in->op)) {
        test_text(&in->pred, t);
        if (e->p->stage == BRR_VERTEX && in->branch_bit != 0xFF)
            put(e, "const bool c%u = (branch_bits >> %u & 1u) == %uu;\n", n, in->branch_bit & 31u, in->branch_if & 1u);
        else
            put(e, "const bool c%u = any%s;\n", n, t);
        return;
    }
    for (uint32_t k = 0; k < 3 && k < in->nsrc; k++)
        src_text(e, &in->src[k], src[k]);
    if (in->op == BRR_OP_TEX) {
        put_tex(e, i, in, src);
    } else {
        put(e, "w%u = ", s);
        put_expr(e, k_expr[in->op], src);
        put(e, ";");
    }
    const char *half = "", *fixed = "";
    if (!is_pack(in->op)) { /* packed bits are not a number to round */
        fixed = in->dst.prec == 2 ? "fx12" : in->dst.prec == 3 ? "fx9" : "";
        half = (in->dst.prec == 1 || in->dst.file == BRR_FILE_HALF) && !half_result(in) ? "f16" : "";
    }
    put(e, " v%u = %s(%s(%s(w%u%s)));", s, half, fixed, in->dst.sat ? "sat" : "", s,
        k_scale[in->dst.scale & 7]);
    if (in->pred.cond != BRR_COND_TR) {
        test_text(&in->pred, t);
        put(e, " p%u = %s;", s, t);
    }
    put(e, "\n");
}

/* reg.lanes = value.lanes, where the predicate passes. */
static void put_write(em* e, uint32_t i, const char* reg, uint32_t mask, const char* value)
{
    char l[5];
    int n = 0;
    for (int k = 0; k < 4; k++)
        if (mask >> k & 1u)
            l[n++] = "xyzw"[k];
    l[n] = '\0';
    if (!n)
        return;
    if (e->p->ins[i].pred.cond == BRR_COND_TR)
        put(e, "%s.%s = %s.%s; ", reg, l, value, l);
    else
        put(e, "%s.%s = select(p%u.%s, %s.%s, %s.%s); ", reg, l, set_of(e, i), l, value, l, reg, l);
}

/* R(k) and H(2k), H(2k + 1) are one register, kept as two views: after a write to one, the lanes it changed go to the
 * other. x and y of H(2k) are the low and high half of R(k).x, z and w those of R(k).y; H(2k + 1) holds R(k).zw. */
static void put_alias(em* e, uint32_t i)
{
    const brr_ins* in = &e->p->ins[i];
    const unsigned n = in->dst.index;
    if (!e->pol->fp_alias)
        return;
    for (unsigned l = 0; l < 4; l++) {
        const char lane = "xyzw"[l];
        if (!(in->dst.mask >> l & 1u))
            continue;
        if (in->dst.file == BRR_FILE_TEMP && n < 32 && e->h >> (2 * n + l / 2) & 1u)
            put(e, "h%u.%s = halves(r%u.%c); ", 2 * n + l / 2, l & 1 ? "zw" : "xy", n, lane);
        if (in->dst.file == BRR_FILE_HALF && e->r >> (n / 2) & 1u) {
            const char *f = l & 1 ? "hi" : "lo", c = "xyzw"[(n & 1) * 2 + l / 2];
            if (in->pred.cond == BRR_COND_TR)
                put(e, "r%u.%c = %s(r%u.%c, h%u.%c); ", n / 2, c, f, n / 2, c, n, lane);
            else /* a lane left alone keeps its bits, which need not be a half that converts back to them */
                put(e, "r%u.%c = select(p%u.%c, %s(r%u.%c, h%u.%c), r%u.%c); ", n / 2, c, set_of(e, i), lane, f, n / 2,
                    c, n, lane, n / 2, c);
        }
    }
}

static void put_writes(em* e, uint32_t i)
{
    const brr_dst* d = &e->p->ins[i].dst;
    char v[16], w[TEXT], reg[16];
    snprintf(v, sizeof v, "v%u", set_of(e, i));
    if (d->file == BRR_FILE_TEMP || d->file == BRR_FILE_HALF) {
        snprintf(reg, sizeof reg, "%c%u", d->file == BRR_FILE_TEMP ? 'r' : 'h', (unsigned)d->index);
        put_write(e, i, reg, d->mask, v);
        if (e->p->stage == BRR_FRAGMENT)
            put_alias(e, i);
    } else if (d->file == BRR_FILE_ADDR) { /* 10 bits, signed (NV_vertex_program2) */
        snprintf(reg, sizeof reg, "A%u", d->index & 1u);
        snprintf(w, sizeof w, "int4(clamp(%s(%s), -512.0, 511.0))", e->pol->vp_arl_trunc ? "trunc" : "floor", v);
        put_write(e, i, reg, d->mask, w);
    }
    if (d->out < 16 && e->p->stage == BRR_VERTEX) {
        snprintf(reg, sizeof reg, "o%u", (unsigned)d->out);
        put_write(e, i, reg, d->mask, v);
    }
    if (d->cc) {
        snprintf(reg, sizeof reg, "cc%u", d->cc - 1u);
        v[0] = e->p->stage == BRR_VERTEX || e->pol->fp_cc_clamped ? 'v' : 'w';
        put_write(e, i, reg, d->mask, v);
    }
    put(e, "\n");
}

/* ---- flow ---- */

static void put_steps(em* e, uint32_t end)
{
    if (end > e->counted)
        put(e, "steps += %uu;\n", (unsigned)(end - e->counted));
    e->counted = end;
}

static void put_flow(em* e, uint32_t i, int dispatch)
{
    const brr_ins* in = &e->p->ins[i];
    const unsigned n = i;
    if (in->op >= BRR_OP_IF && in->op <= BRR_OP_RET) /* before the branch, so that only what ran is counted */
        put_steps(e, i + 1);
    switch (in->op) {
    case BRR_OP_KIL: put(e, "dead = dead || c%u;\n", n); break;
    case BRR_OP_IF: put(e, "if (c%u) {\n", n); break;
    case BRR_OP_ELSE: put(e, "} else {\n"); break;
    case BRR_OP_ENDIF: put(e, "}\n"); break;
    case BRR_OP_LOOP:
    case BRR_OP_REP:
        put(e, "[loop] for (uint n%u = 0; c%u && n%u < %uu && steps < %uu; n%u++) {\n", n, n, n,
            (unsigned)in->count, BRR_HLSL_MAX_STEPS, n);
        if (in->op == BRR_OP_LOOP) {
            if (e->pol->fp_loop_init)
                put(e, "const int aL%u = %u + int(n%u) * %d;\n", n, (unsigned)in->init, n, (int)in->incr);
            else
                put(e, "const int aL%u = int(n%u);\n", n, n);
            e->loop[e->nloop++] = (uint16_t)i;
        }
        break;
    case BRR_OP_ENDLOOP:
        e->nloop -= e->p->ins[in->target].op == BRR_OP_LOOP;
        put(e, "}\n");
        break;
    case BRR_OP_BRK: put(e, "if (c%u) break;\n", n); break;
    case BRR_OP_JUMP: put(e, "if (c%u) { pc = %u; break; }\n", n, (unsigned)in->target); break;
    case BRR_OP_CALL: /* eight deep; one more ends the program (envytools isa.rst, RPCS3) */
        put(e, "if (c%u) { if (sp == 8) return; ret[sp++] = %u; pc = %u; break; }\n", n, n + 1, (unsigned)in->target);
        break;
    case BRR_OP_RET: /* outside a call it ends the program */
        if (dispatch)
            put(e, "if (c%u) { if (sp == 0) return; pc = ret[--sp]; break; }\n", n);
        else
            put(e, "if (c%u) return;\n", n);
        break;
    case BRR_OP_END: put(e, "return;\n"); break;
    default: break;
    }
}

static int is_marker(uint32_t op) /* reads nothing */
{
    return op == BRR_OP_ELSE || op == BRR_OP_ENDIF || op == BRR_OP_ENDLOOP || op == BRR_OP_END;
}

static void put_commit(em* e, uint32_t i, int dispatch)
{
    if (is_value(e->p->ins[i].op))
        put_writes(e, i);
    else
        put_flow(e, i, dispatch);
}

static int is_block(const brr_prog* p, uint32_t i)
{
    return !i || i == p->entry || p->ins[i].flags & BRR_INS_LABEL;
}

/* The program as one function over static registers. A vertex program with jumps becomes a loop around a switch, with
 * one case per jump target and return point. */
static void put_body(em* e)
{
    const brr_prog* p = e->p;
    const int dispatch = p->stage == BRR_VERTEX && p->flags & BRR_PF_GOTO;
    put(e, "void prog() {\nprecise float4 w0, v0, w1, v1; bool4 p0, p1;\n");
    if (dispatch)
        put(e, "uint pc = %u, sp = 0, ret[8] = {0, 0, 0, 0, 0, 0, 0, 0};\n"
               "[loop] while (steps < %uu) { switch (pc) {\n", (unsigned)p->entry, BRR_HLSL_MAX_STEPS);
    for (uint32_t i = 0; i < p->nins; i++) {
        const brr_ins* in = &p->ins[i];
        if (dispatch && is_block(p, i)) {
            put_steps(e, i);
            if (i)
                put(e, "pc = %u; break; }\n", (unsigned)i); /* the case before runs into this one */
            put(e, "case %u: {\n", (unsigned)i);
        }
        if (!is_marker(in->op))
            put_eval(e, i);
        if (in->flags & BRR_INS_SNAPSHOT && i + 1 < p->nins) { /* the slot's second op reads before its first writes */
            put_eval(e, i + 1);
            put_commit(e, i++, dispatch);
        }
        put_commit(e, i, dispatch);
    }
    put(e, dispatch ? "return; }\ndefault: return; } }\n}\n" : "}\n");
}

/* ---- the shader around the program ---- */

static void put_samplers(em* e, const brr_hlsl* out)
{
    static const char* const k_type[4] = {"Texture2D", "Texture2D", "Texture3D", "TextureCube"};
    const unsigned set = e->p->stage == BRR_VERTEX ? 0 : 2;
    for (unsigned n = 0; n < out->nsampler; n++) {
        const unsigned u = out->unit[n];
        const int cmp = is_shadow(e, u);
        put(e, "[[vk::combinedImageSampler]] [[vk::binding(%u, %u)]] %s<%s> t%u : register(t%u, space%u);\n", n, set,
            k_type[e->key->tex_dim[u] & 3], cmp ? "float" : "float4", n, n, set);
        put(e, "[[vk::combinedImageSampler]] [[vk::binding(%u, %u)]] %s s%u : register(s%u, space%u);\n", n, set,
            cmp ? "SamplerComparisonState" : "SamplerState", n, n, set);
    }
}

/* Constant n is k<n / BRR_HLSL_CBUF>[n % BRR_HLSL_CBUF], in uniform buffer 1 + n / BRR_HLSL_CBUF. */
static void put_constants(em* e, const brr_hlsl* out)
{
    const unsigned set = e->p->stage == BRR_VERTEX ? 1 : 3;
    const unsigned count = e->p->stage == BRR_VERTEX ? BRR_HLSL_VS_CONSTS : e->p->nconst;
    for (unsigned b = 1; b < out->nuniform; b++) {
        const unsigned left = count - (b - 1) * BRR_HLSL_CBUF;
        const unsigned size = left < BRR_HLSL_CBUF ? left : BRR_HLSL_CBUF;
        put(e, "[[vk::binding(%u, %u)]] cbuffer Constants%u : register(b%u, space%u) { float4 k%u[%u]; };\n", b, set, b,
            b, set, b - 1, size);
    }
}

static void put_registers(em* e)
{
    for (int half = 0; half < 2; half++)
        for (uint32_t i = 0; i < 64; i++)
            if ((half ? e->h : e->r) >> i & 1u)
                put(e, "static float4 %c%u = 0.0;\n", half ? 'h' : 'r', (unsigned)i);
    put(e, "static float4 cc0 = 0.0, cc1 = 0.0;\n"); /* EQ in every lane */
    if (e->p->flags & BRR_PF_FLOW)
        put(e, "static uint steps = 0;\n");
    if (e->p->flags & BRR_PF_KIL)
        put(e, "static bool dead = false;\n");
}

/* Whether some operand is in `file` and has every one of `mods`. */
static int reads_file(const brr_prog* p, uint32_t file, uint32_t mods)
{
    for (uint32_t i = 0; i < p->nins; i++)
        for (uint32_t k = 0; k < p->ins[i].nsrc; k++)
            if (p->ins[i].src[k].file == file && (p->ins[i].src[k].mods & mods) == mods)
                return 1;
    return 0;
}

static void put_vertex(em* e, brr_hlsl* out)
{
    const brr_prog* p = e->p;
    const int indexed = reads_file(p, BRR_FILE_INPUT, BRR_SRC_INDEXED); /* then every bit of inputs is set */
    put_samplers(e, out);
    put_constants(e, out);
    if (p->flags & BRR_PF_CONST_INDEXED)
        put(e, "float4 c_at(int n) { const uint u = uint(n); return u & 256u ? k1[u & 255u] : k0[u & 255u]; }\n");
    put(e, e->pol->vp_mul_zero
               ? "precise float4 M(float4 a, float4 b) { return select(or(a == 0.0, b == 0.0), (float4)0.0, a * b); }\n"
               : "precise float4 M(float4 a, float4 b) { return a * b; }\n");
    put(e, "%s%s", k_common, k_vertex);
    put_registers(e);
    for (uint32_t i = 0; i < 16; i++)
        put(e, "static float4 o%u = float4(0.0, 0.0, 0.0, 1.0);\n", (unsigned)i);
    for (uint32_t i = 0; i < 16; i++)
        if (p->inputs >> i & 1u)
            put(e, "static precise float4 i%u;\n", (unsigned)i);
    if (indexed)
        put(e, "static float4 in_v[16];\n");
    put_body(e);
    put(e, "V main(");
    const char* sep = "";
    for (uint32_t i = 0; i < 16; i++)
        if (p->inputs >> i & 1u) {
            put(e, "%s[[vk::location(%u)]] float4 a%u : TEXCOORD%u", sep, (unsigned)i, (unsigned)i, (unsigned)i);
            sep = ", ";
        }
    put(e, ") {\n");
    for (uint32_t i = 0; i < 16; i++) {
        if (p->inputs >> i & 1u)
            put(e, "i%u = a%u;\n", (unsigned)i, (unsigned)i);
        if (indexed)
            put(e, "in_v[%u] = i%u;\n", (unsigned)i, (unsigned)i);
    }
    put(e, "prog();\nV v;\n"
           "precise const float4 pos = float4(o0.xyz * pos_scale.xyz + o0.w * pos_offset.xyz, o0.w);\nv.pos = pos;\n");
    for (uint32_t i = 0; i < 15; i++) {
        uint32_t o = k_vary_out[i];
        if ((o == 3 || o == 4) && !p->out_lanes[o]) /* no back colour: the front one serves both sides (RPCS3) */
            o -= 2;
        put(e, "v.t%u = o%u;\n", (unsigned)i, (unsigned)o);
    }
    put(e, "#ifdef __spirv__\nv.size = 1.0;\n#endif\nreturn v;\n}\n");
}

/* FOGC = (the fog coordinate, the fog factor, 0, 0), with the constants RPCS3 uses; no other source gives them. */
static void put_fog(em* e)
{
    const uint32_t m = e->key->fog_mode;
    const int abs = m == BRR_FOG_EXP_ABS || m == BRR_FOG_EXP2_ABS || m == BRR_FOG_LINEAR_ABS;
    const char* f = "c - 1.0";
    if (m == BRR_FOG_EXP || m == BRR_FOG_EXP_ABS)
        f = "exp(11.084 * (c - 1.5))";
    else if (m == BRR_FOG_EXP2 || m == BRR_FOG_EXP2_ABS)
        f = "exp(-(4.709 * (c - 1.5)) * (4.709 * (c - 1.5)))";
    put(e, "precise const float c = fog.y * %s(v.t4.x) + fog.x;\ni3 = float4(v.t4.x, sat(%s).x, 0.0, 0.0);\n",
        abs ? "abs" : "", f);
}

static void put_inputs(em* e, int indexed)
{
    const uint32_t in = e->p->inputs;
    put(e, "rw = 1.0 / v.pos.w;\n"); /* clip w on both targets: SPIR-V is compiled with -fvk-use-dx-position-w */
    if (in & 1)
        put(e, "i0 = float4(v.pos.xy * wpos.xy + wpos.zw, v.pos.z, rw);\n");
    for (unsigned c = 0; c < 2; c++) /* a colour is clamped when it is read (RPCS3 hardware note) */
        if (in >> (1 + c) & 1u && e->key->two_side)
            put(e, "i%u = sat(front ? v.t%u : v.t%u);\n", 1 + c, c, 2 + c);
        else if (in >> (1 + c) & 1u)
            put(e, "i%u = sat(v.t%u);\n", 1 + c, c);
    if (in >> 3 & 1u)
        put_fog(e);
    for (unsigned t = 0; t < 10; t++) {
        if (in >> (4 + t) & 1u && e->key->texcoord_2d >> t & 1)
            put(e, "i%u = float4(v.t%u.xy, 0.0, v.pos.w);\n", 4 + t, 5 + t);
        else if (in >> (4 + t) & 1u)
            put(e, "i%u = v.t%u;\n", 4 + t, 5 + t);
        if (indexed)
            put(e, "in_t[%u] = i%u;\n", t, 4 + t);
    }
    if (in >> 14 & 1u)
        put(e, "i14 = front ? 1.0 : -1.0;\n");
}

/* Colour output i is R0, R2, R3, R4, or with 16-bit outputs the first half of each: H0, H4, H6, H8. */
static uint32_t color_reg(uint32_t i, int wide)
{
    const uint32_t r = i ? i + 1 : 0;
    return wide ? r : 2 * r;
}

static void put_fragment(em* e, brr_hlsl* out)
{
    const brr_prog* p = e->p;
    const int indexed = reads_file(p, BRR_FILE_INPUT, BRR_SRC_INDEXED); /* then the TEX bits of inputs are set */
    const int wide = e->key->control & 0x40, depth = e->key->control & 0x0E;
    const uint32_t ncolor = e->key->ncolor > 4 ? 4 : e->key->ncolor;
    for (uint32_t i = 0; i < ncolor; i++)
        *(wide ? &e->r : &e->h) |= 1ull << color_reg(i, wide);
    if (depth)
        e->r |= 2;
    put_samplers(e, out);
    put_constants(e, out);
    put(e, e->pol->fp16_trunc
               ? "precise float4 f16(float4 x) {\n"
                 "  const uint4 u = asuint(x), m = u & 0x7fffffffu, s = u & 0x80000000u;\n"
                 "  float4 r = asfloat(u & 0xffffe000u);\n"
                 "  r = select(m < 0x38800000u, asfloat(s | asuint(floor(abs(x) * 16777216.0) / 16777216.0)), r);\n"
                 "  r = select(m >= 0x47800000u, asfloat(s | 0x7f800000u), r);\n"
                 "  return select(m > 0x7f800000u, x, r);\n}\n"
               : "precise float4 f16(float4 x) { return select(isnan(x), x, clamp(x, -65504.0, 65504.0)); }\n");
    /* A NaN becomes 0 in fixed point (NV_fragment_program). */
    put(e, e->pol->fp_fx_steps
               ? "precise float4 fx(float4 x, float a, float b, float n) {\n"
                 "  return round(clamp(select(isnan(x), (float4)0.0, x), a, b) * n) / n;\n}\n"
                 "precise float4 fx12(float4 x) { return fx(x, -2.0, 2.0 - 1.0 / 1024.0, 1024.0); }\n"
                 "precise float4 fx9(float4 x) { return fx(x, -1.0, 1.0, 256.0); }\n"
               : "precise float4 fx12(float4 x) { return clamp(select(isnan(x), (float4)0.0, x), -2.0, 2.0); }\n"
                 "precise float4 fx9(float4 x) { return clamp(select(isnan(x), (float4)0.0, x), -1.0, 1.0); }\n");
    put(e, "precise float4 nrm(float4 s) {\n  const float d = dot(s.xyz, s.xyz);\n"
           "  precise const float3 n = d > 0.0 ? s.xyz / sqrt(d) : s.xyz;\n  return float4(n, %s);\n}\n",
        e->pol->fp_nrm_z ? "n.z" : "1.0");
    put(e, "precise float4 M(float4 a, float4 b) { return a * b; }\n%s%s", k_common, k_fragment);
    put_registers(e);
    for (uint32_t i = 0; i < 15; i++)
        if (p->inputs >> i & 1u)
            put(e, "static precise float4 i%u;\n", (unsigned)i);
    if (indexed) /* past TEX9 it reads (0, 0, 0, 1) (RPCS3) */
        put(e, "static float4 in_t[10];\n"
               "precise float4 in_tex(int n) {\n"
               "  return uint(n) < 10u ? in_t[uint(n) %% 10u] : float4(0.0, 0.0, 0.0, 1.0);\n}\n");
    put_body(e);
    if (ncolor || depth) {
        put(e, "struct Out {\n");
        for (uint32_t i = 0; i < ncolor; i++)
            put(e, "  float4 c%u : SV_Target%u;\n", (unsigned)i, (unsigned)i);
        put(e, "%s};\n", depth ? "  float z : SV_Depth;\n" : "");
    }
    put(e, "%s main(V v, bool front : SV_IsFrontFace) {\n", ncolor || depth ? "Out" : "void");
    put_inputs(e, indexed);
    put(e, "prog();\n");
    if (p->flags & BRR_PF_KIL) /* last: SPIR-V's discard ends the pixel, but its neighbours' mip levels need it */
        put(e, "if (dead) discard;\n");
    if (ncolor || depth) {
        put(e, "Out o;\n");
        for (uint32_t i = 0; i < ncolor; i++)
            put(e, "o.c%u = %c%u;\n", (unsigned)i, wide ? 'r' : 'h', (unsigned)color_reg(i, wide));
        put(e, "%sreturn o;\n", depth ? "o.z = r1.z;\n" : "");
    }
    put(e, "}\n");
}

int brr_hlsl_layout(brr_hlsl* out, const brr_prog* p)
{
    memset(out, 0, sizeof *out);
    if (p->flags & (BRR_PF_INDIRECT | BRR_PF_UNKNOWN | BRR_PF_INVALID | BRR_PF_UNSTRUCTURED))
        return BRR_HLSL_REFUSED;
    if (p->nins > BRR_HLSL_MAX_INS || (p->stage == BRR_FRAGMENT && p->nconst > BRR_HLSL_FS_CONSTS))
        return BRR_HLSL_TOO_LONG;
    for (unsigned u = 0; u < 16; u++)
        if (p->tex_units >> u & 1u) out->unit[out->nsampler++] = (uint8_t)u;
    /* Vertex indexing can reach either bank even when there are no direct constant reads. */
    uint32_t count = p->nconst;
    if (p->stage == BRR_VERTEX) count = reads_file(p, BRR_FILE_CONST, 0) ? BRR_HLSL_VS_CONSTS : 0;
    out->nuniform = 1u + (count + BRR_HLSL_CBUF - 1u) / BRR_HLSL_CBUF;
    return BRR_HLSL_OK;
}

int brr_hlsl_emit(brr_hlsl* out, const brr_prog* p, const brr_hlsl_key* key, const brr_hlsl_policy* policy)
{
    const int result = brr_hlsl_layout(out, p);
    if (result) return result;
    em e;
    memset(&e, 0, sizeof e);
    e.p = p;
    e.key = key;
    e.pol = policy;
    e.r = p->temps;
    e.h = p->halves;
    put(&e, "%s%s};\n", k_varyings, p->stage == BRR_VERTEX ? k_point_size : "");
    if (p->stage == BRR_VERTEX)
        put_vertex(&e, out);
    else
        put_fragment(&e, out);
    if (e.oom) {
        free(e.s);
        memset(out, 0, sizeof *out);
        return BRR_HLSL_NO_MEMORY;
    }
    out->text = e.s;
    out->len = e.len;
    return BRR_HLSL_OK;
}

void brr_hlsl_free(brr_hlsl* h)
{
    free(h->text);
    memset(h, 0, sizeof *h);
}
