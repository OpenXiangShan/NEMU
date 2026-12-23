/***************************************************************************************
* Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of Sciences
*
* NEMU is licensed under Mulan PSL v2.
* You can use this software according to the terms and conditions of the Mulan PSL v2.
* You may obtain a copy of Mulan PSL v2 at:
*          http://license.coscl.org.cn/MulanPSL2
*
* THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
* EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
* MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
*
* See the Mulan PSL v2 for more details.
***************************************************************************************/

#ifndef __RVV_VCOMPUTE_FAST_H__
#define __RVV_VCOMPUTE_FAST_H__

/* Loop-unswitched portable C fast paths for unmasked (vm == 1), vstart == 0,
 * same-width (widening == 0 && narrow == 0) integer vector compare and
 * arithmetic instructions. All RVV legality/alignment checks (require_vector,
 * vector_vvv_check / vector_mvv_check) execute in arithmetic_instr() before
 * entering these helpers; any unsupported form returns false and falls back to
 * the generic element loop. */

static inline uint64_t rvv_fast_scalar(Decode *s, int opcode, int is_signed) {
  if (s->src_vmode == SRC_VX) {
    rtlreg_t v = 0;
    rtl_lr(s, &v, id_src1->reg, 4);
    return v;
  }
  /* Matches arithmetic_instr() SRC_VI sign-extension rules: signed ops and
   * unsigned compare-immediate (vmsleu.vi, vmsgtu.vi) sign-extend simm5. */
  if (is_signed || opcode == MSLEU || opcode == MSGTU) {
    return (uint64_t)(int64_t)s->isa.instr.v_opsimm.v_simm5;
  }
  return (uint64_t)s->isa.instr.v_opimm.v_imm5;
}

/* Unmasked integer compare producing a mask register (vmseq..vmsgt).
 * Accumulates mask bits into a local buffer before writing cpu.vr[vd], so
 * vd overlapping vs1/vs2 is always safe. */
static bool fast_mask_cmp(Decode *s, int vlmax, int opcode, int is_signed) {
  if (!s->vm || vstart->val != 0 || vtype->vsew > 3 || vtype->vlmul == 4) return false;
  if (opcode < MSEQ || opcode > MSGT) return false;
  const unsigned count = (unsigned)vl->val;
  if (count > (unsigned)vlmax || count > VLEN) return false;
  const unsigned vsew = vtype->vsew;
  const unsigned bytes = VLEN / 8;
  const unsigned vd = id_dest->reg, vs2 = id_src2->reg, vs1 = id_src->reg;
  const unsigned regs = (count * (1u << vsew) + bytes - 1u) / bytes;
  if (vs2 + regs > 32 || (s->src_vmode == SRC_VV && vs1 + regs > 32)) return false;

  const uint8_t *base = (const uint8_t *)&cpu.vr;
  const uint8_t *x = base + vs2 * bytes;
  const uint8_t *y = base + vs1 * bytes;
  const bool is_vv = (s->src_vmode == SRC_VV);
  const uint64_t sv = is_vv ? 0 : rvv_fast_scalar(s, opcode, is_signed);
  uint64_t res[VLEN / 64] = {0};

#define CMP_CASE(T, op, expr) \
  case op: \
    for (unsigned k = 0; k < count; k++) { \
      T au = xp[k], bu = is_vv ? yp[k] : s_u; \
      if (expr) res[k >> 6] |= (UINT64_C(1) << (k & 63u)); \
    } \
    break
#define CMP_LOOP(UT, ST) do { \
    const UT *xp = (const UT *)x, *yp = (const UT *)y; \
    const UT s_u = (UT)sv; \
    switch (opcode) { \
      CMP_CASE(UT, MSEQ,  au == bu); \
      CMP_CASE(UT, MSNE,  au != bu); \
      CMP_CASE(UT, MSLTU, au <  bu); \
      CMP_CASE(UT, MSLT,  (ST)au <  (ST)bu); \
      CMP_CASE(UT, MSLEU, au <= bu); \
      CMP_CASE(UT, MSLE,  (ST)au <= (ST)bu); \
      CMP_CASE(UT, MSGTU, au >  bu); \
      CMP_CASE(UT, MSGT,  (ST)au >  (ST)bu); \
      default: return false; \
    } \
  } while (0)
  switch (vsew) {
    case 0: CMP_LOOP(uint8_t,  int8_t);  break;
    case 1: CMP_LOOP(uint16_t, int16_t); break;
    case 2: CMP_LOOP(uint32_t, int32_t); break;
    case 3: CMP_LOOP(uint64_t, int64_t); break;
  }
#undef CMP_LOOP
#undef CMP_CASE

  for (unsigned w = 0; w < VLEN / 64; w++) {
    unsigned lo = w * 64;
    if (count <= lo) {
      if (RVV_AGNOSTIC) cpu.vr[vd]._64[w] = ~UINT64_C(0);
    } else if (count >= lo + 64) {
      cpu.vr[vd]._64[w] = res[w];
    } else {
      uint64_t keep = (~UINT64_C(0)) << (count - lo);
      cpu.vr[vd]._64[w] = res[w] | (RVV_AGNOSTIC ? keep : (cpu.vr[vd]._64[w] & keep));
    }
  }
  return true;
}

/* Unmasked same-width integer arithmetic / merge (vmv.v.*, add/sub/rsub,
 * bitwise, min/max, shifts, mul). Equal-EEW operands either do not overlap or
 * overlap identically (vd == vs1/vs2), so forward per-element updates and
 * memmove() for MERGE preserve exact element semantics. Tail-agnostic fill is
 * handled by the shared write_tail epilogue in arithmetic_instr(). */
static bool fast_samewidth_arith(Decode *s, int vlmax, int opcode, int is_signed) {
  if (!s->vm || vstart->val != 0 || vtype->vsew > 3 || vtype->vlmul == 4) return false;
  switch (opcode) {
    case MERGE: case ADD: case SUB: case RSUB: case AND: case OR: case XOR:
    case MIN: case MAX: case MINU: case MAXU: case SLL: case SRL: case SRA: case MUL:
      break;
    default:
      return false;
  }
  const unsigned count = (unsigned)vl->val;
  if (count > (unsigned)vlmax) return false;
  const unsigned vsew = vtype->vsew;
  const unsigned bytes = VLEN / 8;
  const unsigned vd = id_dest->reg, vs2 = id_src2->reg, vs1 = id_src->reg;
  const unsigned regs = (count * (1u << vsew) + bytes - 1u) / bytes;
  const bool is_vv = (s->src_vmode == SRC_VV);
  if (vd + regs > 32 || vs2 + regs > 32 || (is_vv && vs1 + regs > 32)) return false;

  uint8_t *base = (uint8_t *)&cpu.vr;
  uint8_t *dst = base + vd * bytes;
  const uint8_t *x = base + vs2 * bytes;
  const uint8_t *y = base + vs1 * bytes;
  const uint64_t sv = is_vv ? 0 : rvv_fast_scalar(s, opcode, is_signed);

  if (opcode == MERGE) {
    if (is_vv) {
      memmove(dst, y, count << vsew);
      return true;
    }
    switch (vsew) {
      case 0: memset(dst, (uint8_t)sv, count); return true;
      case 1: { uint16_t *dp = (uint16_t *)dst, v = (uint16_t)sv; for (unsigned i = 0; i < count; i++) dp[i] = v; return true; }
      case 2: { uint32_t *dp = (uint32_t *)dst, v = (uint32_t)sv; for (unsigned i = 0; i < count; i++) dp[i] = v; return true; }
      case 3: { uint64_t *dp = (uint64_t *)dst, v = sv;           for (unsigned i = 0; i < count; i++) dp[i] = v; return true; }
    }
    return false;
  }

  const unsigned sew_mask = (8u << vsew) - 1u;
  const unsigned sh_imm_mask = (s->src_vmode == SRC_VI ? 0x1fu : sew_mask) & sew_mask;
#define ARITH_T(UT, ST) do { \
    UT *dp = (UT *)dst; \
    const UT *xp = (const UT *)x, *yp = (const UT *)y; \
    const UT su = (UT)sv; \
    switch (opcode) { \
      case ADD:  for (unsigned i = 0; i < count; i++) dp[i] = (UT)(xp[i] + (is_vv ? yp[i] : su)); break; \
      case SUB:  for (unsigned i = 0; i < count; i++) dp[i] = (UT)(xp[i] - (is_vv ? yp[i] : su)); break; \
      case RSUB: for (unsigned i = 0; i < count; i++) dp[i] = (UT)((is_vv ? yp[i] : su) - xp[i]); break; \
      case AND:  for (unsigned i = 0; i < count; i++) dp[i] = (UT)(xp[i] & (is_vv ? yp[i] : su)); break; \
      case OR:   for (unsigned i = 0; i < count; i++) dp[i] = (UT)(xp[i] | (is_vv ? yp[i] : su)); break; \
      case XOR:  for (unsigned i = 0; i < count; i++) dp[i] = (UT)(xp[i] ^ (is_vv ? yp[i] : su)); break; \
      case MUL:  for (unsigned i = 0; i < count; i++) dp[i] = (UT)(xp[i] * (is_vv ? yp[i] : su)); break; \
      case MIN:  for (unsigned i = 0; i < count; i++) { ST a = (ST)xp[i], b = (ST)(is_vv ? yp[i] : su); dp[i] = (UT)(a < b ? a : b); } break; \
      case MAX:  for (unsigned i = 0; i < count; i++) { ST a = (ST)xp[i], b = (ST)(is_vv ? yp[i] : su); dp[i] = (UT)(a > b ? a : b); } break; \
      case MINU: for (unsigned i = 0; i < count; i++) { UT a = xp[i], b = is_vv ? yp[i] : su; dp[i] = a < b ? a : b; } break; \
      case MAXU: for (unsigned i = 0; i < count; i++) { UT a = xp[i], b = is_vv ? yp[i] : su; dp[i] = a > b ? a : b; } break; \
      case SLL:  for (unsigned i = 0; i < count; i++) dp[i] = (UT)(xp[i] << ((is_vv ? yp[i] : su) & sh_imm_mask)); break; \
      case SRL:  for (unsigned i = 0; i < count; i++) dp[i] = (UT)(xp[i] >> ((is_vv ? yp[i] : su) & sh_imm_mask)); break; \
      case SRA:  for (unsigned i = 0; i < count; i++) dp[i] = (UT)((ST)xp[i] >> ((is_vv ? yp[i] : su) & sh_imm_mask)); break; \
      default: return false; \
    } \
  } while (0)
  switch (vsew) {
    case 0: ARITH_T(uint8_t,  int8_t);  break;
    case 1: ARITH_T(uint16_t, int16_t); break;
    case 2: ARITH_T(uint32_t, int32_t); break;
    case 3: ARITH_T(uint64_t, int64_t); break;
  }
#undef ARITH_T
  return true;
}

static inline bool rvv_groups_overlap(unsigned a, unsigned alen, unsigned b, unsigned blen) {
  return a < b + blen && b < a + alen;
}

/* Unmasked widening vwmulsu (SEW=8 -> 16) and vwadd/vwaddu (SEW=16 -> 32)
 * dominant in quantized NNUE / vector inference kernels. */
static bool fast_widen_arith(Decode *s, int vlmax, int opcode, int is_signed) {
  const bool vv = (s->src_vmode == SRC_VV);
  const unsigned sew = vtype->vsew;
  const unsigned m = vtype->vlmul;
  if ((!vv && s->src_vmode != SRC_VX) || !s->vm || vstart->val != 0 ||
      m == 3 || m == 4 || vl->val > (unsigned)vlmax ||
      !((opcode == MULSU && sew == 0 && !is_signed) || (opcode == ADD && sew == 1))) {
    return false;
  }

  const unsigned group = m < 4 ? (1u << m) : 1u;
  const unsigned wide_group = m < 4 ? (2u * group) : 1u;
  const unsigned vd = id_dest->reg, vs1 = id_src->reg, vs2 = id_src2->reg;
  if (vd + wide_group > 32 || vs2 + group > 32 ||
      rvv_groups_overlap(vd, wide_group, vs2, group) ||
      (vv && (vs1 + group > 32 || rvv_groups_overlap(vd, wide_group, vs1, group)))) {
    return false;
  }

  const unsigned bytes = VLEN / 8;
  uint8_t *regs = (uint8_t *)&cpu.vr;
  uint8_t *dst = regs + vd * bytes;
  const uint8_t *x = regs + vs2 * bytes;
  const uint8_t *y = regs + vs1 * bytes;
  const unsigned count = (unsigned)vl->val;
  if (!vv) rtl_lr(s, &id_src->val, vs1, 4);

  if (sew == 0) {
    uint16_t *dp = (uint16_t *)dst;
    const uint8_t scalar = vv ? 0 : (uint8_t)id_src->val;
    for (unsigned i = 0; i < count; i++) {
      dp[i] = (uint16_t)((int8_t)x[i] * (vv ? y[i] : scalar));
    }
  } else {
    uint32_t *dp = (uint32_t *)dst;
    const uint16_t *xp = (const uint16_t *)x;
    const uint16_t *yp = (const uint16_t *)y;
    const uint16_t scalar = vv ? 0 : (uint16_t)id_src->val;
    if (is_signed) {
      for (unsigned i = 0; i < count; i++) {
        dp[i] = (uint32_t)((int32_t)(int16_t)xp[i] + (int32_t)(int16_t)(vv ? yp[i] : scalar));
      }
    } else {
      for (unsigned i = 0; i < count; i++) {
        dp[i] = (uint32_t)xp[i] + (uint32_t)(vv ? yp[i] : scalar);
      }
    }
  }
  return true;
}

/* Unmasked widening vwadd.wv / vwaddu.wv (SEW=16: 32-bit accumulator + 16-bit addend).
 * vd == vs2 (in-place accumulation) is safe because both have identical 32-bit lane widths. */
static bool fast_wide_add_w_e16(Decode *s, int vlmax, int is_signed) {
  const unsigned m = vtype->vlmul;
  if (!s->vm || s->src_vmode != SRC_VV || vtype->vsew != 1 ||
      m >= 3 || vstart->val != 0 || vl->val > (unsigned)vlmax) {
    return false;
  }

  const unsigned group = 1u << m;
  const unsigned bytes = VLEN / 8;
  const unsigned vd = id_dest->reg, vs2 = id_src2->reg, vs1 = id_src->reg;
  if (vd + 2 * group > 32 || vs2 + 2 * group > 32 || vs1 + group > 32 ||
      rvv_groups_overlap(vd, 2 * group, vs1, group)) {
    return false;
  }

  uint8_t *regs = (uint8_t *)&cpu.vr;
  uint32_t *dp = (uint32_t *)(regs + vd * bytes);
  const uint32_t *xp = (const uint32_t *)(regs + vs2 * bytes);
  const uint16_t *yp = (const uint16_t *)(regs + vs1 * bytes);
  const unsigned count = (unsigned)vl->val;
  if (is_signed) {
    for (unsigned i = 0; i < count; i++) {
      dp[i] = xp[i] + (uint32_t)(int32_t)(int16_t)yp[i];
    }
  } else {
    for (unsigned i = 0; i < count; i++) {
      dp[i] = xp[i] + (uint32_t)yp[i];
    }
  }
  return true;
}

#endif
