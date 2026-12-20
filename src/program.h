/* SPDX-License-Identifier: MPL-2.0 */
/* RSX vertex and fragment programs as an intermediate form (IR) for the HLSL emitter, the interpreter shader (which
 * runs this IR, packed) and the disk cache.
 *
 * Contract, checked by check_contract in tests/program_vp.c (every VP the tests decode) and tests/program_fp.c (the
 * random and mutated FPs):
 * - The decoders apply every unsettled hardware fact (brr_policy), so readers of the IR never look at raw bits.
 * - words[] keeps every decoded slot's 128 bits.
 * - An operand the op does not read is BRR_FILE_NONE.
 * - A destination writes lanes exactly when its mask is non-zero.
 * Pure C11: no SDL, no guest memory, no mutable static state. */
#ifndef BRR_PROGRAM_H
#define BRR_PROGRAM_H

#include <stddef.h>
#include <stdint.h>

#define BRR_VP_SLOTS        544u   /* transform program store, 4 words a slot (envytools xf/isa.rst) */
#define BRR_VP_CONST_DIRECT 468u   /* direct c[n] with n >= this reads 0 (RPCS3 hardware-test note) */
#define BRR_FP_SLOTS_LIMIT  16384u /* fp_max_slots is clamped to 1..this, so IR indices fit in uint16_t */
#define BRR_FP_MAX_DEPTH    64u    /* deeper FP block nesting is flagged BRR_PF_UNSTRUCTURED */
#define BRR_NONE            0xFFFFu

enum { BRR_VERTEX, BRR_FRAGMENT };

/* One field per unsettled fact. Defaults and their evidence live only in brr_policy_default (src/program.c); each
 * field's effect is coded in the decoder of its stage. All fields are uint16_t, so BRR_AMB numbers them and the struct
 * has no padding. */
typedef struct brr_policy {
    uint16_t fp_data_slot;     /* BRR_SLOT_*: which FP instructions are followed by a 16-byte constant slot */
    uint16_t fp_branch_base;   /* BRR_BASE_*: what IFE/LOOP/REP/CAL dword offsets count from */
    uint16_t fp_cc_select;     /* 1: W1.30/31 = CC written/read, src1/src2 abs = W2.18/W3.18; 0: abs at W1.30/31, CC0 */
    uint16_t fp_src_prec;      /* 0: three 3-bit source precision fields W2 19-21/22-24/25-27; 1: one 2-bit W2 19-20 */
    uint16_t fp_mask0_all;     /* 1: write mask 0 writes xyzw; 0: writes nothing */
    uint16_t fp_lod_src1;      /* 1: TXL LOD / TXB bias = src1.x; 0: src0.w */
    uint16_t fp_any_lane;      /* 1: flow ops and KIL pass when any swizzled CC lane passes; 0: the first lane */
    uint16_t fp_loop_signed;   /* 1: LOOP increment (W2 19-26) is signed; 0: unsigned */
    uint16_t fp_max_slots;     /* slots walked before a program with no END is refused (clamped to 1..16384) */
    uint16_t vp_cc_rule;       /* BRR_VPCC_*: what D0 bits 14 and 29 do */
    uint16_t vp_test_scalar;   /* 1: the D0.13 test predicates the scalar unit's writes too */
    uint16_t vp_fl_drops;      /* 1: COND = FL drops a slot's writes even with D0.13 clear */
    uint16_t vp_branch_test;   /* 1: flow ops test COND even with D0.13 clear; 0: then they are unconditional */
    uint16_t vp_any_lane;      /* 1: flow ops pass when any swizzled CC lane passes; 0: the first lane */
    uint16_t vp_target_bit9;   /* 1: D0.23 is branch-target bit 9 on flow ops */
    uint16_t vp_target_rel;    /* 1: branch targets count from VP_START_FROM_ID; 0: absolute store slots */
    uint16_t vp_snapshot;      /* 1: both ops of a slot read before either writes; 0: vector op first, the scalar
                                  or flow op sees its writes */
    uint16_t vp_end_branch;    /* 1: a taken branch in an END slot continues at its target; 0: END ends the program */
    uint16_t vp_sca_mov_rep;   /* 1: scalar MOV replicates its first swizzled lane, as RCP does */
    uint16_t vp_vec_dual;      /* 1: a vector op writes its temp and o[] together; 0: o[] only */
    uint16_t vp_vec_mask0_all; /* 1: vector write mask 0 writes xyzw; 0: writes nothing */
    uint16_t vp_txl_lod_w;     /* 1: TXL LOD = src0.w; 0: LOD 0 */
    uint16_t vp_txl_out;       /* 1: TXL with no temp writes o[]; 0: TXL never writes o[] */
    uint16_t vp_arl_d024;      /* 1: ARL writes A[D0.24]; 0: A[D0 15-20] */
} brr_policy;
enum { BRR_SLOT_TYPE2_ALU, BRR_SLOT_TYPE2_ALU_NOFENCE, BRR_SLOT_READ, BRR_SLOT_TYPE2_ANY, BRR_SLOT_RULES };
enum { BRR_BASE_START, BRR_BASE_FIRST_OP };
enum { BRR_VPCC_RPCS3, BRR_VPCC_ENVY };
#define BRR_AMB(field) (1u << (offsetof(brr_policy, field) / sizeof(uint16_t)))
_Static_assert(sizeof(brr_policy) % 2 == 0 && sizeof(brr_policy) / 2 <= 32, "one ambiguity bit per policy field");
extern const brr_policy brr_policy_default;
const char* brr_policy_name(uint32_t bit); /* field name of ambiguity bit `bit`, NULL past the last */

enum brr_file { BRR_FILE_NONE, BRR_FILE_TEMP, BRR_FILE_HALF, BRR_FILE_INPUT, BRR_FILE_CONST, BRR_FILE_ZERO,
                BRR_FILE_ADDR };

enum brr_op {
    BRR_OP_NOP, /* never in the IR */
    BRR_OP_MOV, BRR_OP_MUL, BRR_OP_ADD, BRR_OP_MAD, BRR_OP_DP2, BRR_OP_DP2A, BRR_OP_DP3, BRR_OP_DPH, BRR_OP_DP4,
    BRR_OP_DST, BRR_OP_MIN, BRR_OP_MAX, BRR_OP_SLT, BRR_OP_SGE, BRR_OP_SLE, BRR_OP_SGT, BRR_OP_SNE, BRR_OP_SEQ,
    BRR_OP_SFL, BRR_OP_STR, BRR_OP_FRC, BRR_OP_FLR, BRR_OP_SSG, BRR_OP_RCP, BRR_OP_RCC, BRR_OP_RSQ, BRR_OP_EX2,
    BRR_OP_LG2, BRR_OP_EXP, BRR_OP_LOG, BRR_OP_LIT, BRR_OP_LIF, BRR_OP_SIN, BRR_OP_COS, BRR_OP_POW, BRR_OP_LRP,
    BRR_OP_DIV, BRR_OP_DIVSQ, BRR_OP_NRM, BRR_OP_REFL, BRR_OP_DDX, BRR_OP_DDY, BRR_OP_PK4, BRR_OP_UP4, BRR_OP_PK2,
    BRR_OP_UP2, BRR_OP_PKB, BRR_OP_UPB, BRR_OP_PK16, BRR_OP_UP16, BRR_OP_PKG, BRR_OP_UPG, BRR_OP_BEM, BRR_OP_ARL,
    BRR_OP_FENCT, BRR_OP_FENCB, BRR_OP_KIL,
    BRR_OP_TEX,                          /* tex_kind says which */
    BRR_OP_IF, BRR_OP_ELSE, BRR_OP_ENDIF, BRR_OP_LOOP, BRR_OP_REP, BRR_OP_ENDLOOP, BRR_OP_BRK,
    BRR_OP_JUMP, BRR_OP_JUMP_A, BRR_OP_CALL, BRR_OP_RET, BRR_OP_END, /* END: VP only; an FP program ends at nins */
    BRR_OP_UNKNOWN,                      /* hwop and words[slot] say what it was */
    BRR_OP_COUNT
    /* 0x100 and up: ops later lowering passes add (is-NaN, is-Inf, scrub, clamp16, pack); decoders never make them */
};
enum brr_tex_kind { BRR_TEX_PLAIN, BRR_TEX_PROJ, BRR_TEX_BIAS, BRR_TEX_LOD, BRR_TEX_GRAD, BRR_TEX_BEM,
                    BRR_TEX_BEM_PROJ };
enum { BRR_COND_FL = 0, BRR_COND_TR = 7 }; /* bit 0 LT, bit 1 EQ, bit 2 GT */
enum { BRR_SRC_NEG = 1, BRR_SRC_ABS = 2, BRR_SRC_PERSP = 4, BRR_SRC_INDEXED = 8 };
/* PAIR: a VP vector op whose slot also holds the next instruction, a scalar ALU op or a flow op. SNAPSHOT (under
 * vp_snapshot): that op's sources, predicate and A index are read before the vector op writes. */
enum { BRR_INS_SCALAR = 1, BRR_INS_PAIR = 2, BRR_INS_SNAPSHOT = 4, BRR_INS_LABEL = 8 };
enum {
    BRR_PF_FLOW = 1u << 0,           /* jumps, calls, blocks, BRK or RET */
    BRR_PF_GOTO = 1u << 1,           /* VP jumps/calls by target: the emitter needs a pc loop or a structuring pass */
    BRR_PF_INDIRECT = 1u << 2,       /* VP 0x08: jump through A, the walk is incomplete: refuse */
    BRR_PF_UNKNOWN = 1u << 3,        /* an op of unknown meaning (BRR_OP_UNKNOWN, FP CAL): refuse */
    BRR_PF_DOUBTFUL = 1u << 4,       /* encodings no source settles */
    BRR_PF_INVALID = 1u << 5,        /* a read VP type-0 / FP type-3 source, FP f[15], FP CONST with no data slot,
                                        VP o[16-30], A index > 1 */
    BRR_PF_KIL = 1u << 6,
    BRR_PF_DERIV = 1u << 7,          /* DDX/DDY */
    BRR_PF_BRANCH_BITS = 1u << 8,    /* reads TRANSFORM_BRANCH_BITS */
    BRR_PF_ADDR = 1u << 9,           /* VP address registers */
    BRR_PF_LOOP_INDEX = 1u << 10,    /* FP input indexed through aL */
    BRR_PF_CC = 1u << 11,            /* CC read or written */
    BRR_PF_CONST_INDEXED = 1u << 12, /* VP c[n + A]: the whole constant file is needed */
    BRR_PF_NO_END = 1u << 13,        /* VP ran past slot 543 without END and ends there */
    BRR_PF_UNSTRUCTURED = 1u << 14,  /* FP blocks overlap, nest past 64, or BRK outside a loop: no markers; refuse
                                        until a structuring pass exists */
};
enum {
    BRR_DECODE_OK = 0,
    BRR_DECODE_NEED_MORE = 1,    /* FP: no END in `size` bytes, below the cap: call again with more bytes */
    BRR_DECODE_TOO_LONG = -1,    /* FP: no END within fp_max_slots */
    BRR_DECODE_BAD_START = -2,   /* VP: start >= 544 */
    BRR_DECODE_BAD_TARGET = -3,  /* VP target >= 544 (or an emit that disagrees with the walk); FP offset unaligned, not
                                    forward, or past the program */
    BRR_DECODE_NO_MEMORY = -4,
};

typedef struct brr_src {
    uint8_t file;   /* enum brr_file */
    uint8_t swz;    /* lane i reads component (swz >> 2i) & 3; identity 0xE4; replication already applied */
    uint8_t mods;   /* BRR_SRC_*; abs applies before neg */
    uint8_t prec;   /* FP source precision modifier as decoded under fp_src_prec, raw 0-7; 0 none */
    uint16_t index; /* register, input, VP constant 0-1023 (ZERO keeps the raw index), or FP constant ordinal;
                       FP indexed input: 4 (TEX0), the input read is index + disp + aL */
    uint8_t areg;   /* VP BRR_SRC_INDEXED: address register 0/1 ... */
    uint8_t acomp;  /* ... and its component 0-3 */
    uint16_t disp;  /* FP indexed input: W3 bits 19-29, raw */
} brr_src;

typedef struct brr_dst {
    uint8_t file;   /* NONE, TEMP, HALF, ADDR */
    uint8_t index;
    uint8_t mask;   /* bit 0 x .. bit 3 w; 0 when the op writes no lane at all */
    uint8_t out;    /* VP: o[out] is written too, same mask and predicate; 0xFF none */
    uint8_t prec;   /* FP W0 22-23: 0 fp32, 1 fp16, 2 fx12, 3 fx9; VP 0 */
    uint8_t sat;
    uint8_t scale;  /* FP W2 28-30 raw: 0 x1, 1 x2, 2 x4, 3 x8, 4 unknown, 5 /2, 6 /4, 7 /8 */
    uint8_t cc;     /* the result also goes to CC under mask and predicate: 0 none, 1 CC0, 2 CC1 */
} brr_dst;

typedef struct brr_pred {
    uint8_t cond;   /* BRR_COND_*; TR = unconditional. ALU writes: per lane. Flow and KIL: any lane of swz */
    uint8_t swz;    /* CC lane tested for each lane, as brr_src.swz (first-lane fold already applied) */
    uint8_t cc;     /* 0 CC0, 1 CC1 */
} brr_pred;

typedef struct brr_ins {
    uint16_t op;          /* enum brr_op */
    uint8_t hwop;         /* opcode as encoded: VP 5 bits of its unit, FP (W2.31 << 6) | W0 24-29; 0 for markers */
    uint8_t flags;        /* BRR_INS_* */
    uint8_t nsrc;         /* sources in canonical order for op */
    uint8_t tex_unit;     /* FP 0-15, VP 0-3 */
    uint8_t tex_kind;     /* enum brr_tex_kind; LOD/bias in src[1].x, gradients in src[1], src[2] */
    uint8_t tex_bx2;      /* FP W0.21 */
    uint8_t branch_bit;   /* VP BRB/CLB: bit of TRANSFORM_BRANCH_BITS; 0xFF on other VP flow ops and on every FP
                             instruction: the predicate decides; 0, unused, on VP ops that are not flow ops */
    uint8_t branch_if;    /* taken when that bit equals this */
    uint8_t count, init;  /* FP LOOP/REP W2 2-9, 10-17 raw */
    int16_t incr;         /* FP LOOP W2 19-26, sign per fp_loop_signed */
    uint16_t target;      /* IR index: VP JUMP/CALL target; IF its ELSE (or ENDIF); ELSE its ENDIF; LOOP/REP their
                             ENDLOOP; ENDLOOP its LOOP/REP; BRK the ENDLOOP it leaves. BRR_NONE: JUMP_A (src[0],
                             file ADDR, holds the target), FP CALL (BRR_PF_UNKNOWN refuses it), BRK when
                             UNSTRUCTURED, and every other op. UNSTRUCTURED: IF the first instruction of its else
                             part, LOOP/REP the same as end; either may equal nins (program end), so bound it before
                             indexing ins */
    uint16_t end;         /* FP IF/LOOP/REP: IR index just past the block (nins = program end); else BRR_NONE */
    uint16_t slot;        /* index into brr_prog.words of the slot this came from; FP ELSE, ENDIF and ENDLOOP
                             come from none and carry their block's IF, LOOP or REP slot; the END that BRR_PF_NO_END
                             adds carries slot 543's index */
    brr_dst dst;
    brr_pred pred;
    brr_src src[3];
} brr_ins;

typedef struct brr_prog {
    uint8_t stage;            /* BRR_VERTEX or BRR_FRAGMENT */
    uint8_t slot_rules;       /* FP: bit r set when BRR_SLOT rule r splits these bytes differently */
    uint32_t flags;           /* BRR_PF_* */
    uint32_t ambiguous;       /* BRR_AMB(field) bits */
    uint32_t nins;
    brr_ins* ins;
    uint16_t entry;           /* IR index where execution starts */
    uint32_t nslots;          /* VP: reached slots in slot order; FP: slots to END's, data slots included */
    uint32_t (*words)[4];     /* their words in host order (FP halves already swapped): every raw bit kept */
    uint16_t* slot_of;        /* VP: store slot of words[i]; NULL for FP */
    uint8_t* is_data;         /* FP: 1 where words[i] is an inline-constant slot; NULL for VP */
    uint16_t start;           /* VP: VP_START_FROM_ID */
    uint32_t size;            /* FP: bytes from SHADER_PROGRAM to the end of the last slot, the range to watch */
    uint16_t nconst;          /* FP: inline-constant (data) slots */
    uint32_t* const_offset;   /* FP: byte offset of constant k from SHADER_PROGRAM */
    uint64_t vp_consts[8];    /* VP: bit n = c[n] read directly, n < 468 */
    uint16_t inputs;          /* read: VP v0-v15, FP f[0]-f[14]; all when an indexed read exists */
    uint16_t input_persp;     /* FP: inputs read with W3.31; TEX0-TEX9 when an indexed one exists */
    uint8_t out_lanes[16];    /* VP: lanes of o[n] written */
    uint64_t temps, halves;   /* TEMP / HALF registers read or written */
    uint16_t tex_units;       /* units sampled */
    uint8_t tex_kinds[16];    /* per unit: 1 << brr_tex_kind for each kind used */
    uint32_t ncanon;
    uint32_t* canon;          /* identity stream, kept for an exact compare on a hash hit */
    uint64_t id;              /* FNV-1a 64 of canon as little-endian bytes */
} brr_prog;

/* The program at slot `start` of the 544-slot store (rsx->vp: 2176 host-order words). 0 or BRR_DECODE_*;
 * on error *out is left zeroed. The store is copied once on entry, so it may change during the call (a write during
 * the copy gives a mix of old and new slots, decoded consistently). */
int brr_vp_decode(brr_prog* out, const uint32_t* store, uint32_t start, const brr_policy* p);
/* The fragment program in the `size` bytes fetched from SHADER_PROGRAM (guest memory form). Reads no byte at or
 * past size. 0, BRR_DECODE_NEED_MORE (fetch more and call again) or an error; on any non-zero return *out is left
 * zeroed. */
int brr_fp_decode(brr_prog* out, const uint8_t* mem, uint32_t size, const brr_policy* p);
void brr_prog_free(brr_prog* p);
const char* brr_prog_error(int code);

enum { BRR_TEXT_ASM, BRR_TEXT_FIELDS };
/* Disassembly into buf (at most cap bytes, NUL-terminated when cap > 0); returns the full length, as snprintf. */
size_t brr_prog_text(const brr_prog* p, int mode, char* buf, size_t cap);

typedef struct brr_field { const char* name; uint8_t word, shift, width; } brr_field;
/* The partition of one slot's 128 bits for `stage`, in FIELDS order: each bit in exactly one field. */
const brr_field* brr_prog_fields(int stage, uint32_t* n);

/* Between the decoders and program.c. */
extern const brr_field brr_vp_fields[];
extern const uint32_t brr_vp_nfields;
extern const brr_field brr_fp_fields[];
extern const uint32_t brr_fp_nfields;
#define BRR_CANON_HEADER 2u /* canon[0] = 'BRRP', canon[1] = stage; the decoder writes the body from canon[2] */
/* One zero-filled allocation for ins, words, slot_of (VP) or is_data and const_offset (FP), and canon (ncanon
 * includes BRR_CANON_HEADER). Sets p->stage. 0 or BRR_DECODE_NO_MEMORY. */
int brr_prog_alloc(brr_prog* p, int stage, uint32_t nins, uint32_t nslots, uint32_t nconst, uint32_t ncanon);
void brr_prog_finish(brr_prog* p); /* writes the canon header and p->id; the decoder has written the canon body */

#endif /* BRR_PROGRAM_H */
