/* SPDX-License-Identifier: MPL-2.0 */
/* The defaults for every unsettled program fact, and what the vertex and fragment decoders share: one allocation per
 * program, the identity hash and the error phrases. */
#include "program.h"

#include <stdlib.h>
#include <string.h>

/* The one place each default lives, beside the sources it follows and the readings it sets aside. Each field is
 * coded in the decoder of its stage and pinned by tests/program_*.c. */
const brr_policy brr_policy_default = {
    .fp_data_slot = BRR_SLOT_TYPE2_ALU,  /* RPCS3 ProgramStateCache.cpp, FPToCFG.cpp (NOP case,
                                            verified on real hardware), cgcomp compilerfp.cpp;
                                            alternatives NOFENCE, READ, TYPE2_ANY */
    .fp_branch_base = BRR_BASE_START,    /* Mesa nvfx_fragprog.c and cgcomp count from slot 0; RPCS3's start finder
                                            skips leading NOPs */
    .fp_cc_select = 1,                   /* current Mesa, cgcomp, RPCS3 RSXFragmentProgram.h; old Mesa put abs at
                                            W1.30/31 */
    .fp_src_prec = 0,                    /* RPCS3 RSXFragmentProgram.h three fields; Mesa nvfx_shader.h one */
    .fp_mask0_all = 0,                   /* RPCS3 interpreter, and the VP scalar hardware case; RPCS3 decompiler and
                                            ps3recomp write xyzw */
    .fp_lod_src1 = 1,                    /* RPCS3 GLSLCommon.cpp, ps3recomp; Mesa nvfx_fragprog.c src0.w */
    .fp_any_lane = 1,                    /* RPCS3 FragmentProgramDecompiler.cpp; ps3recomp the first lane */
    .fp_loop_signed = 1,                 /* RPCS3 FragmentProgramDecompiler.cpp; ps3recomp unsigned */
    .fp_max_slots = 8192,                /* Mesa nv30_screen.c 4096-instruction cap, each with a constant slot */
    .vp_cc_rule = BRR_VPCC_RPCS3,        /* RPCS3 VertexProgramDecompiler.cpp; envytools isa.rst read as the
                                            alternative */
    .vp_test_scalar = 1,                 /* RPCS3 decompiler, ps3recomp; RPCS3 interpreter does not */
    .vp_fl_drops = 0,                    /* RPCS3 interpreter, ps3recomp; RPCS3 decompiler drops */
    .vp_branch_test = 1,                 /* RPCS3 GetCond; ps3recomp saw only branches with test 0 and a real cond */
    .vp_any_lane = 1,                    /* NV_vertex_program2, RPCS3; ps3recomp the first lane */
    .vp_target_bit9 = 1,                 /* RPCS3 RSXVertexProgram.h, 544 slots need 10 bits; Mesa, cgcomp 9 */
    .vp_target_rel = 0,                  /* Mesa nv30_vertprog.c and cgcomp patch absolute slots, RPCS3 */
    .vp_snapshot = 0,                    /* RPCS3 and ps3recomp run vector then scalar; envytools reads before
                                            writes */
    .vp_end_branch = 0,                  /* RPCS3 interpreter; NV_vertex_program2 continues */
    .vp_sca_mov_rep = 1,                 /* RPCS3 interpreter, and RCP does on the RSX; RPCS3's decompiler and
                                            ps3recomp keep the swizzle, and no PS3 result for MOV is known */
    .vp_vec_dual = 1,                    /* RPCS3 decompiler and interpreter; inferred only, Mesa never encodes it */
    .vp_vec_mask0_all = 0,               /* inferred from the scalar hardware case (RPCS3 #19778); RPCS3 GetMask xyzw */
    .vp_txl_lod_w = 0,                   /* RPCS3 GLSLCommon.cpp LOD 0; NV_vertex_program3 src0.w */
    .vp_txl_out = 0,                     /* the only hardware TXL case wrote no o[] (RPCS3 #19778); RPCS3 writes it */
    .vp_arl_d024 = 0,                    /* Mesa nvfx_vertprog.c, RPCS3; ps3recomp D0.24 */
};

static const char* const k_policy_names[] = {
    "fp_data_slot", "fp_branch_base", "fp_cc_select", "fp_src_prec", "fp_mask0_all", "fp_lod_src1",
    "fp_any_lane", "fp_loop_signed", "fp_max_slots", "vp_cc_rule", "vp_test_scalar", "vp_fl_drops",
    "vp_branch_test", "vp_any_lane", "vp_target_bit9", "vp_target_rel", "vp_snapshot", "vp_end_branch",
    "vp_sca_mov_rep", "vp_vec_dual", "vp_vec_mask0_all", "vp_txl_lod_w", "vp_txl_out", "vp_arl_d024",
};
_Static_assert(sizeof k_policy_names / sizeof k_policy_names[0] == sizeof(brr_policy) / sizeof(uint16_t),
               "a name for every policy field, in field order");

const char* brr_policy_name(uint32_t bit)
{
    return bit < sizeof k_policy_names / sizeof k_policy_names[0] ? k_policy_names[bit] : NULL;
}

const brr_field* brr_prog_fields(int stage, uint32_t* n)
{
    *n = stage == BRR_VERTEX ? brr_vp_nfields : brr_fp_nfields;
    return stage == BRR_VERTEX ? brr_vp_fields : brr_fp_fields;
}

/* Blocks in order of alignment, so one calloc serves them all; words is the base that brr_prog_free frees. */
int brr_prog_alloc(brr_prog* p, int stage, uint32_t nins, uint32_t nslots, uint32_t nconst, uint32_t ncanon)
{
    memset(p, 0, sizeof *p);
    const int vp = stage == BRR_VERTEX;
    const size_t words = (size_t)nslots * sizeof(uint32_t[4]);
    const size_t canon = (size_t)ncanon * sizeof(uint32_t);
    const size_t offs = vp ? 0 : (size_t)nconst * sizeof(uint32_t);
    const size_t ins = (size_t)nins * sizeof(brr_ins);
    const size_t map = vp ? (size_t)nslots * sizeof(uint16_t) : (size_t)nslots;
    uint8_t* b = calloc(1, words + canon + offs + ins + map + 1);
    if (!b)
        return BRR_DECODE_NO_MEMORY;
    p->stage = (uint8_t)stage;
    p->words = (uint32_t(*)[4])b;
    p->canon = (uint32_t*)(b + words);
    p->ncanon = ncanon;
    p->const_offset = vp ? NULL : (uint32_t*)(b + words + canon);
    p->ins = (brr_ins*)(b + words + canon + offs);
    if (vp)
        p->slot_of = (uint16_t*)(b + words + canon + offs + ins);
    else
        p->is_data = b + words + canon + offs + ins;
    p->nslots = nslots;
    p->nins = nins;
    p->nconst = (uint16_t)nconst;
    return BRR_DECODE_OK;
}

void brr_prog_finish(brr_prog* p)
{
    p->canon[0] = 0x50525242u; /* 'BRRP' */
    p->canon[1] = p->stage;
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < p->ncanon; i++)
        for (int b = 0; b < 32; b += 8) {
            h ^= (p->canon[i] >> b) & 0xFFu;
            h *= 0x100000001b3ull;
        }
    p->id = h;
}

void brr_prog_free(brr_prog* p)
{
    free(p->words);
    memset(p, 0, sizeof *p);
}

const char* brr_prog_error(int code)
{
    switch (code) {
    case BRR_DECODE_OK: return "no error";
    case BRR_DECODE_NEED_MORE: return "a fragment program runs past the bytes given";
    case BRR_DECODE_TOO_LONG: return "a fragment program has no END within its slot limit";
    case BRR_DECODE_BAD_START: return "a vertex program starts past slot 543";
    case BRR_DECODE_BAD_TARGET: return "a branch or block target lies outside the program";
    case BRR_DECODE_NO_MEMORY: return "out of memory";
    default: return "unknown decode error";
    }
}
