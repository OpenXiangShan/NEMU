#include <common.h>

#ifdef CONFIG_CUSTOM_EVU
#include "../../local-include/intr.h"
#include "../rvv/vfexp2.h"
#include "evu-internal.h"
#include "native-arithmetic.h"
#include "matrix-operands.h"
#include <cpu/cpu.h>
#include <rtl/fp.h>
#include <rtl/rtl.h>
#include <softfloat.h>
#include <stdint.h>
#include <string.h>

void fp_set_dirty(void);
void vp_set_dirty(void);

typedef __int128 int128_t;
typedef unsigned __int128 uint128_t;

static inline uint64_t width_mask(unsigned bits) { return bits == 64 ? UINT64_MAX : ((UINT64_C(1) << bits) - 1); }

static inline int64_t sign_extend(uint64_t value, unsigned bits) {
  if (bits == 64)
    return (int64_t)value;
  const uint64_t sign = UINT64_C(1) << (bits - 1);
  const uint64_t mask = width_mask(bits);
  value &= mask;
  return (int64_t)((value ^ sign) - sign);
}

static inline uint64_t get_element(const uint8_t *group, unsigned idx, unsigned sew) {
  const unsigned bytes = 1u << sew;
  uint64_t value = 0;
  Assert(bytes <= sizeof(value), "EVU element exceeds 64 bits");
  memcpy(&value, group + idx * bytes, bytes);
  return value;
}

static inline void set_element(uint8_t *group, unsigned idx, unsigned sew, uint64_t value) {
  const unsigned bytes = 1u << sew;
  Assert(bytes <= sizeof(value), "EVU element exceeds 64 bits");
  switch (bytes) {
  case 1:
    group[idx] = (uint8_t)value;
    break;
  case 2: {
    uint16_t tmp = (uint16_t)value;
    memcpy(group + idx * 2, &tmp, sizeof(tmp));
    break;
  }
  case 4: {
    uint32_t tmp = (uint32_t)value;
    memcpy(group + idx * 4, &tmp, sizeof(tmp));
    break;
  }
  case 8:
    memcpy(group + idx * 8, &value, sizeof(value));
    break;
  default:
    Assert(0, "invalid EVU element width");
  }
}

EvuVType evu_current_vtype(void) {
  EvuVType result;
  result.sew = (cpu.evu.vtype >> 3) & 0x7;
  result.lmul = cpu.evu.vtype & 0x7;
  result.vta = (cpu.evu.vtype >> 6) & 0x1;
  result.vma = (cpu.evu.vtype >> 7) & 0x1;
  result.vill = (cpu.evu.vtype >> 63) & 0x1;
  return result;
}

uint32_t evu_vlmax(uint32_t sew, uint32_t lmul) {
  if (sew > 3 || lmul == 4)
    return 0;
  const uint32_t elems_per_reg = EVU_VLEN_BITS / (8u << sew);
  if (lmul <= 3)
    return elems_per_reg * (1u << lmul);
  return elems_per_reg >> (8 - lmul);
}

uint8_t evu_lmul_regs(uint32_t lmul) { return lmul <= 3 ? (uint8_t)(1u << lmul) : 1; }

uint32_t evu_current_vl(uint32_t sew) {
  const EvuVType vt = evu_current_vtype();
  const uint32_t vlmax = evu_vlmax(sew, vt.lmul);
  if (!cpu.evu.configured)
    return vlmax;
  return cpu.evu.vl < vlmax ? (uint32_t)cpu.evu.vl : vlmax;
}

static unsigned source_regs(const EvuJob *job) { return evu_lmul_regs(evu_current_vtype().lmul); }

static unsigned widening_dest_regs(uint32_t lmul) {
  if (lmul > 3)
    return 1;
  return 2u * (1u << lmul);
}

static void read_group(uint8_t *dst, uint8_t reg, unsigned regs) {
  if (reg + regs > 32 || (regs > 1 && (reg % regs) != 0))
    longjmp_exception(EX_II);
  memset(dst, 0, EVU_VLEN_BYTES * regs);
  for (unsigned i = 0; i < regs; ++i)
    evu_read_register(reg + i, dst + i * EVU_VLEN_BYTES);
}

static void set_write_group(EvuJob *job, uint8_t reg, unsigned regs) {
  if (reg + regs > 32 || (regs > 1 && (reg % regs) != 0))
    longjmp_exception(EX_II);
  job->writes_vrf = true;
  job->write_reg = reg;
  job->write_regs = regs;
  job->output_bytes = regs * EVU_VLEN_BYTES;
}

static void fill_tail(uint8_t *output, uint32_t start, uint32_t vlmax, unsigned sew, bool agnostic) {
  // Tail-agnostic permits preserving the old destination. The current EVU
  // sequencers inhibit writes beyond VL, so preserve those bytes here.
  (void)output;
  (void)start;
  (void)vlmax;
  (void)sew;
  (void)agnostic;
}

static int sat_signed(__int128_t value, unsigned bits, uint64_t *result) {
  const int128_t min = -((int128_t)1 << (bits - 1));
  const int128_t max = ((int128_t)1 << (bits - 1)) - 1;
  if (value > max) {
    *result = width_mask(bits) >> 1;
    return 1;
  }
  if (value < min) {
    *result = UINT64_C(1) << (bits - 1);
    return 1;
  }
  *result = (uint64_t)(int64_t)value & width_mask(bits);
  return 0;
}

static rtlreg_t fp_binary(Decode *s, int op, int fp_type, rtlreg_t a, rtlreg_t b) {
  (void)s;
  // Pure SoftFloat operations: EVU fixed RNE never checks or changes core FS/FCSR.
#define FP_BINARY(width) do { \
    float##width##_t x = { .v = a }, y = { .v = b }; \
    switch (op) { \
    case FPCALL_ADD: return f##width##_add(x, y).v; \
    case FPCALL_SUB: return f##width##_sub(x, y).v; \
    case FPCALL_MUL: return f##width##_mul(x, y).v; \
    case FPCALL_DIV: return f##width##_div(x, y).v; \
    case FPCALL_MIN: case FPCALL_MAX: { \
      const unsigned bits = width; \
      const uint64_t magnitude = (UINT64_C(1) << (bits - 1)) - 1; \
      const uint64_t infinity = width == 16 ? 0x7c00 : 0x7f800000; \
      const bool nx = (a & magnitude) > infinity, ny = (b & magnitude) > infinity; \
      const bool less = f##width##_lt_quiet(x, y); \
      const bool equal = f##width##_eq(x, y); \
      if (nx && ny) return width == 16 ? 0x7e00 : 0x7fc00000; \
      if (nx) return b; \
      if (ny) return a; \
      if (equal) return op == FPCALL_MIN ? (a | b) : (a & b); \
      return (op == FPCALL_MIN ? less : !less) ? a : b; \
    } \
    default: Assert(0, "unsupported EVU FP operation"); \
    } \
  } while (0)
  if (fp_type == FPCALL_W16) FP_BINARY(16);
  else FP_BINARY(32);
#undef FP_BINARY
  return 0;
}

static rtlreg_t fp_macc(Decode *s, int fp_type, rtlreg_t a, rtlreg_t b, rtlreg_t acc) {
  (void)s;
  if (fp_type == FPCALL_W16) return f16_mulAdd((float16_t){a}, (float16_t){b}, (float16_t){acc}).v;
  return f32_mulAdd((float32_t){a}, (float32_t){b}, (float32_t){acc}).v;
}

static void execute_integer_ew(Decode *s, EvuJob *job, const uint8_t *vs2, const uint8_t *vs1, uint8_t *output,
                               uint32_t vl, uint32_t vlmax) {
  (void)s;
  const unsigned bits = 8u << job->sew;
  const uint64_t mask = width_mask(bits);
  for (uint32_t idx = job->vstart; idx < vl; ++idx) {
    const uint64_t a = get_element(vs2, idx, job->sew);
    const uint64_t b = get_element(vs1, idx, job->sew);
    const int64_t sa = sign_extend(a, bits);
    const int64_t sb = sign_extend(b, bits);
    uint64_t result = 0;
    switch (job->opcode) {
    case EVU_ADD:
      result = a + b;
      break;
    case EVU_SUB:
      result = a - b;
      break;
    case EVU_AND:
      result = a & b;
      break;
    case EVU_OR:
      result = a | b;
      break;
    case EVU_XOR:
      result = a ^ b;
      break;
    case EVU_MUL:
      result = a * b;
      break;
    case EVU_MAC:
      result = a * b + get_element(output, idx, job->sew);
      break;
    case EVU_SLL:
      result = a << (b & (bits - 1));
      break;
    case EVU_SRL:
      result = a >> (b & (bits - 1));
      break;
    case EVU_SRA:
      result = (uint64_t)(sa >> (b & (bits - 1)));
      break;
    case EVU_MIN:
      result = sa < sb ? a : b;
      break;
    case EVU_MAX:
      result = sa > sb ? a : b;
      break;
    case EVU_MINU:
      result = a < b ? a : b;
      break;
    case EVU_MAXU:
      result = a > b ? a : b;
      break;
    case EVU_SATADD:
      job->vxsat |= sat_signed((int128_t)sa + sb, bits, &result);
      break;
    case EVU_SATSUB:
      job->vxsat |= sat_signed((int128_t)sa - sb, bits, &result);
      break;
    default:
      Assert(0, "unexpected EVU integer operation 0x%x", job->opcode);
    }
    set_element(output, idx, job->sew, result & mask);
  }
  fill_tail(output, vl, vlmax, job->sew, evu_current_vtype().vta);
}

static void execute_widening(EvuJob *job, const uint8_t *vs2, const uint8_t *vs1, uint8_t *output, uint32_t vl,
                             uint32_t vlmax) {
  const unsigned src_bits = 8u << job->sew;
  const unsigned dst_sew = job->sew + 1;
  const unsigned dst_bits = src_bits * 2;
  for (uint32_t idx = job->vstart; idx < vl; ++idx) {
    const int64_t a = sign_extend(get_element(vs2, idx, job->sew), src_bits);
    const int64_t b = sign_extend(get_element(vs1, idx, job->sew), src_bits);
    int128_t result = 0;
    switch (job->opcode) {
    case EVU_WADD:
      result = (int128_t)a + b;
      break;
    case EVU_WSUB:
      result = (int128_t)a - b;
      break;
    case EVU_WMUL:
      result = (int128_t)a * b;
      break;
    default:
      Assert(0, "unexpected EVU widening operation 0x%x", job->opcode);
    }
    set_element(output, idx, dst_sew, (uint64_t)result & width_mask(dst_bits));
  }
  fill_tail(output, vl, vlmax, dst_sew, evu_current_vtype().vta);
}

static void execute_fp_ew(Decode *s, EvuJob *job, const uint8_t *vs2, const uint8_t *vs1, uint8_t *output, uint32_t vl,
                          uint32_t vlmax) {
  const int fp_type = job->sew == 1 ? FPCALL_W16 : FPCALL_W32;
  for (uint32_t idx = job->vstart; idx < vl; ++idx) {
    const rtlreg_t rhs = get_element(vs1, (job->aux & 0x20) ? 0 : idx, job->sew);
    const rtlreg_t lhs = get_element(vs2, idx, job->sew);
    rtlreg_t result = 0;
    switch (job->opcode) {
    case EVU_FADD:
      result = fp_binary(s, FPCALL_ADD, fp_type, lhs, rhs);
      break;
    case EVU_FSUB:
      result = fp_binary(s, FPCALL_SUB, fp_type, lhs, rhs);
      break;
    case EVU_FMUL:
      result = fp_binary(s, FPCALL_MUL, fp_type, lhs, rhs);
      break;
    case EVU_FDIV:
      result = fp_binary(s, FPCALL_DIV, fp_type, lhs, rhs);
      break;
    case EVU_FMIN:
      result = fp_binary(s, FPCALL_MIN, fp_type, lhs, rhs);
      break;
    case EVU_FMAX:
      result = fp_binary(s, FPCALL_MAX, fp_type, lhs, rhs);
      break;
    case EVU_FMACC:
      result = fp_macc(s, fp_type, lhs, rhs, get_element(output, idx, job->sew));
      break;
    default:
      Assert(0, "unexpected EVU FP operation 0x%x", job->opcode);
    }
    set_element(output, idx, job->sew, result);
  }
  fill_tail(output, vl, vlmax, job->sew, evu_current_vtype().vta);
}

static void execute_bf16(EvuJob *job, const uint8_t *vs2, const uint8_t *vs1, uint32_t vl) {
  job->uses_fp = true;
  for (unsigned i = 0; i < vl; ++i) {
    const float64_t a = bf16_to_f64((bfloat16_t){ .v = get_element(vs2, i, 1) });
    const float64_t b = bf16_to_f64((bfloat16_t){ .v = get_element(vs1, i, 1) });
    // Binary64 holds the exact BF16 product, including extreme exponents. An
    // addition that loses bits in binary64 has an addend far below half a BF16 ulp.
    const float64_t wide = job->opcode == EVU_BF16_ADD ? f64_add(a, b) : f64_mul(a, b);
    const bfloat16_t result = f64_to_bf16(wide);
    set_element(job->output, i, 1, result.v);
  }
}

static void execute_reduce(EvuJob *job, const uint8_t *vs2, const uint8_t *vs1, uint8_t *output, uint32_t vl) {
  if (vl == 0)
    return;
  const unsigned bits = 8u << job->sew;
  const uint64_t mask = width_mask(bits);
  uint64_t result = get_element(vs1, 0, job->sew);
  for (uint32_t idx = job->vstart; idx < vl; ++idx) {
    const uint64_t value = get_element(vs2, idx, job->sew);
    switch (job->opcode) {
    case EVU_REDUCE_SUM:
      result += value;
      break;
    case EVU_REDUCE_AND:
      result &= value;
      break;
    case EVU_REDUCE_OR:
      result |= value;
      break;
    case EVU_REDUCE_XOR:
      result ^= value;
      break;
    case EVU_REDUCE_MIN:
      result = sign_extend(value, bits) < sign_extend(result, bits) ? value : result;
      break;
    case EVU_REDUCE_MAX:
      result = sign_extend(value, bits) > sign_extend(result, bits) ? value : result;
      break;
    default:
      Assert(0, "unexpected EVU reduction operation 0x%x", job->opcode);
    }
  }
  set_element(output, 0, job->sew, result & mask);
}

static rtlreg_t fp_unordered_sum(Decode *s, const EvuJob *job, const uint8_t *vs2, rtlreg_t seed, uint32_t vl) {
  const int fp_type = job->sew == 1 ? FPCALL_W16 : FPCALL_W32;
  const unsigned lanes = CONFIG_CUSTOM_EVU_DLEN / (8u << job->sew);
  enum { ACC_SLOTS = 4 };
  rtlreg_t acc[ACC_SLOTS][CONFIG_CUSTOM_EVU_DLEN / 16] = {{0}};
  Assert(lanes && !(lanes & (lanes - 1)), "EVU FP reduction requires a power-of-two lane count");
  acc[0][0] = seed;
  // Match Saturn's four round-robin EG accumulators, then slot merges and
  // upper-half folds. For DLEN=256/FP32, source i goes to slot (i/8)%4,
  // lane i%8. Merge slots 1,2,3 into slot 0, then fold lanes by 4,2,1.
  // Use SoftFloat at the element width for EVERY add, preserving rounding
  // and exception flags. A serial or host-double sum is not bit equivalent.
  for (uint32_t idx = job->vstart; idx < vl; ++idx) {
    const unsigned slot = (idx / lanes) % ACC_SLOTS;
    const unsigned lane = idx % lanes;
    acc[slot][lane] = fp_binary(s, FPCALL_ADD, fp_type, get_element(vs2, idx, job->sew), acc[slot][lane]);
  }
  for (unsigned slot = 1; slot < ACC_SLOTS; ++slot)
    for (unsigned lane = 0; lane < lanes; ++lane)
      acc[0][lane] = fp_binary(s, FPCALL_ADD, fp_type, acc[slot][lane], acc[0][lane]);
  for (unsigned half = lanes / 2; half; half /= 2)
    for (unsigned lane = 0; lane < half; ++lane)
      acc[0][lane] = fp_binary(s, FPCALL_ADD, fp_type, acc[0][lane], acc[0][lane + half]);
  return acc[0][0];
}

static void execute_fp_reduce(Decode *s, EvuJob *job, const uint8_t *vs2, const uint8_t *vs1, uint8_t *output,
                              uint32_t vl) {
  if (vl == 0)
    return;
  const int fp_type = job->sew == 1 ? FPCALL_W16 : FPCALL_W32;
  rtlreg_t result = get_element(vs1, 0, job->sew);
  if (job->opcode == EVU_FREDUCE_SUM) {
    set_element(output, 0, job->sew, fp_unordered_sum(s, job, vs2, result, vl));
    return;
  }
  for (uint32_t idx = job->vstart; idx < vl; ++idx) {
    const rtlreg_t value = get_element(vs2, idx, job->sew);
    switch (job->opcode) {
    case EVU_FREDUCE_MIN:
      result = fp_binary(s, FPCALL_MIN, fp_type, result, value);
      break;
    case EVU_FREDUCE_MAX:
      result = fp_binary(s, FPCALL_MAX, fp_type, result, value);
      break;
    default:
      Assert(0, "unexpected EVU FP reduction operation 0x%x", job->opcode);
    }
  }
  set_element(output, 0, job->sew, result);
}

static void execute_permute(EvuJob *job, const uint8_t *vs2, const uint8_t *vs1, uint8_t *output, uint32_t vl,
                            uint32_t vlmax) {
  const uint64_t offset = job->opcode == EVU_GATHER_IMM ? job->vs1 : job->base;
  for (uint32_t idx = job->vstart; idx < vl; ++idx) {
    uint64_t result = 0;
    if (job->opcode == EVU_GATHER || job->opcode == EVU_GATHER_IMM) {
      const uint64_t index = job->opcode == EVU_GATHER_IMM ? offset : get_element(vs1, idx, job->sew);
      if (index < vlmax)
        result = get_element(vs2, (uint32_t)index, job->sew);
    } else if (job->opcode == EVU_SLIDE_UP) {
      result = idx >= offset ? get_element(vs2, idx - offset, job->sew) : get_element(output, idx, job->sew);
    } else if (job->opcode == EVU_SLIDE_DOWN) {
      result = offset < vlmax && idx < vlmax - offset ? get_element(vs2, idx + offset, job->sew) : 0;
    } else {
      Assert(0, "unexpected EVU permute operation 0x%x", job->opcode);
    }
    set_element(output, idx, job->sew, result);
  }
  fill_tail(output, vl, vlmax, job->sew, evu_current_vtype().vta);
}

static void execute_exp2(Decode *s, EvuJob *job, const uint8_t *vs2, uint8_t *output, uint32_t vl, uint32_t vlmax) {
  (void)s;
  for (uint32_t idx = job->vstart; idx < vl; ++idx) {
    vfexp2_result_t result = vfexp2_compute(get_element(vs2, idx, job->sew), job->sew, false, 0);
    set_element(output, idx, job->sew, result.result);
    job->flags |= result.fflags;
  }
  fill_tail(output, vl, vlmax, job->sew, evu_current_vtype().vta);
}

static void execute_rvv_math(EvuJob *job, const uint8_t *source, const uint8_t *source1, uint32_t vl) {
  const unsigned opcode = job->opcode;
  const unsigned input_sew = job->sew + evu_math_narrow(opcode) - evu_math_extend(opcode);
  const unsigned output_sew = job->sew + (opcode == EVU_FWCVT_FF);
  const unsigned input_bits = 8u << input_sew;
  job->uses_fp = opcode != EVU_NCLIP_IMM && opcode != EVU_NSRL_IMM && !evu_math_extend(opcode);
  for (uint32_t index = job->vstart; index < vl; ++index) {
    const uint64_t value = get_element(source, index, input_sew);
    uint64_t result = 0;
    switch (opcode) {
    case EVU_FSQRT:
      result = job->sew == 1 ? f16_sqrt((float16_t){ .v = value }).v :
        f32_sqrt((float32_t){ .v = value }).v;
      break;
    case EVU_FRSQRT7:
    case EVU_FREC7:
      result = evu_fp_estimate7(value, job->sew, opcode == EVU_FRSQRT7);
      break;
    case EVU_FSGNJX: {
      const uint64_t sign = UINT64_C(1) << (input_bits - 1);
      result = value ^ (get_element(source1, index, input_sew) & sign);
      break;
    }
    case EVU_FWCVT_FF: result = f16_to_f32((float16_t){ .v = value }).v; break;
    case EVU_FNCVT_FF: result = f32_to_f16((float32_t){ .v = value }).v; break;
    case EVU_FCVT_XF:
      result = (uint32_t)f32_to_i32((float32_t){ .v = value }, softfloat_round_near_even, true);
      break;
    case EVU_FCVT_FX: result = i32_to_f32((int32_t)value).v; break;
    case EVU_ZEXT2: result = value; break;
    case EVU_SEXT2: result = sign_extend(value, input_bits); break;
    case EVU_NSRL_IMM: result = value >> (job->vs1 & (input_bits - 1)); break;
    case EVU_NCLIP_IMM: {
      const unsigned shift = job->vs1 & (input_bits - 1);
      int64_t rounded = sign_extend(value, input_bits) >> shift;
      if (shift) rounded += (value >> (shift - 1)) & 1;
      job->vxsat |= sat_signed(rounded, 8u << output_sew, &result);
      break;
    }
    default: Assert(0, "unsupported RVV math opcode 0x%x", opcode);
    }
    set_element(job->output, index, output_sew, result);
  }
}

static void execute_matrix_operand(EvuJob *job, const uint8_t *a, const uint8_t *b, unsigned vl) {
  const unsigned mode = (job->base >> 8) & 255;
  uint8_t *vd = job->output;
  job->uses_fp = true;
  if (mode >= 24 && mode <= 26) {
    set_element(vd, 0, 2, matrix_dot(mode, a, b, get_element(vd, 1, 2), get_element(vd, 2, 2),
      get_element(vd, 0, 2)));
    return;
  }
  const bool decode = mode == 18 || mode == 19 || mode == 22 || mode == 23 || mode == 28;
  const bool nibble = mode <= 19 || mode >= 27;
  for (unsigned i = 0; i < vl; i++) {
    uint32_t input = decode ? native_low_code(a, i, nibble) : get_element(a, i, 2);
    EvuLowpResult r = matrix_convert(mode, input, b[0]);
    softfloat_exceptionFlags |= r.flags;
    if (decode) set_element(vd, i, 2, r.bits);
    else if (nibble) {
      unsigned shift = 4 * (i % 2);
      vd[i / 2] = (vd[i / 2] & ~(15u << shift)) | ((r.bits & 15) << shift);
    } else vd[i] = r.bits;
  }
}

static void math_register_groups(const EvuJob *job, uint32_t lmul, unsigned *source_count,
                                 unsigned *dest_count) {
  const unsigned ordinary = evu_lmul_regs(lmul);
  const unsigned doubled = lmul > 3 ? 1 : ordinary * 2;
  *source_count = evu_math_narrow(job->opcode) ? doubled : evu_math_extend(job->opcode) ?
    (ordinary > 1 ? ordinary / 2 : 1) : ordinary;
  *dest_count = job->opcode == EVU_FWCVT_FF ? doubled : ordinary;
  if (*source_count > 8 || *dest_count > 8 || (evu_math_extend(job->opcode) && lmul == 5))
    longjmp_exception(EX_II);
  const bool overlap = job->vd < job->vs2 + *source_count && job->vs2 < job->vd + *dest_count;
  if (!overlap) return;
  if (evu_math_narrow(job->opcode) && job->vd != job->vs2) longjmp_exception(EX_II);
  if (job->opcode == EVU_FWCVT_FF || evu_math_extend(job->opcode)) {
    const bool source_whole = lmul <= 3 && (!evu_math_extend(job->opcode) || lmul != 0);
    if (!source_whole || job->vs2 + *source_count != job->vd + *dest_count)
      longjmp_exception(EX_II);
  }
}

void evu_compute_execute(Decode *s, EvuJob *job) {
  const EvuVType vt = evu_current_vtype();
  const unsigned regs = source_regs(job);
  const uint32_t vlmax = evu_vlmax(job->sew, vt.lmul);
  const uint32_t vl = job->vl < vlmax ? job->vl : vlmax;
  const bool reduction = job->opcode == EVU_REDUCE_SUM || job->opcode == EVU_REDUCE_AND ||
    job->opcode == EVU_REDUCE_OR || job->opcode == EVU_REDUCE_XOR ||
    job->opcode == EVU_REDUCE_MIN || job->opcode == EVU_REDUCE_MAX ||
    job->opcode == EVU_FREDUCE_SUM || job->opcode == EVU_FREDUCE_MIN || job->opcode == EVU_FREDUCE_MAX;
  uint8_t vs2[EVU_MAX_GROUP_BYTES];
  uint8_t vs1[EVU_MAX_GROUP_BYTES];
  unsigned input_regs = regs;
  unsigned dest_regs = regs;
  const bool slide = job->opcode == EVU_SLIDE_UP || job->opcode == EVU_SLIDE_DOWN;
  if (job->opcode == EVU_SLIDE_UP && job->vd < job->vs2 + regs && job->vs2 < job->vd + regs)
    longjmp_exception(EX_II);
  if (evu_rvv_math(job->opcode)) math_register_groups(job, vt.lmul, &input_regs, &dest_regs);
  read_group(vs2, job->vs2, input_regs);
  if (job->opcode == EVU_BLOCK_PACK || job->opcode == EVU_NATIVE)
    read_group(vs1, job->base & 31, 1);
  else if (job->opcode != EVU_BLOCK_AMAX && job->opcode != EVU_EXP2 && job->opcode != EVU_GATHER_IMM && !slide &&
      (!evu_rvv_math(job->opcode) || job->opcode == EVU_FSGNJX))
    read_group(vs1, job->vs1, reduction ? 1 : regs);

  if (job->opcode == EVU_WADD || job->opcode == EVU_WSUB || job->opcode == EVU_WMUL)
    dest_regs = widening_dest_regs(vt.lmul);
  if (dest_regs > 8) longjmp_exception(EX_II);
  if (reduction)
    dest_regs = 1;
  set_write_group(job, job->vd, dest_regs);
  read_group(job->output, job->vd, dest_regs);
  const int64_t saved_flags = softfloat_exceptionFlags;
  const uint_fast8_t saved_rounding = softfloat_roundingMode;
  const uint_fast8_t saved_tininess = softfloat_detectTininess;
  softfloat_exceptionFlags = 0;
  softfloat_roundingMode = softfloat_round_near_even;
  softfloat_detectTininess = softfloat_tininess_afterRounding;

  if (job->opcode == EVU_NATIVE) {
    execute_matrix_operand(job, vs2, vs1, vl);
  } else if (job->opcode == EVU_BLOCK_AMAX) {
    job->uses_fp = true;
    for (unsigned group = 0; group < 4; ++group) {
      rtlreg_t maximum = 0;
      for (unsigned lane = 0; lane < 16; ++lane)
        maximum = fp_binary(s, FPCALL_MAX, FPCALL_W32, maximum,
          get_element(vs2, group * 16 + lane, 2) & UINT32_C(0x7fffffff));
      set_element(job->output, job->vs1 * 4 + group, 2, maximum);
    }
  } else if (job->opcode == EVU_BLOCK_PACK) {
    job->uses_fp = true;
    const uint32_t descriptor = get_element(vs1, (job->base >> 7) & 15, 2);
    const unsigned begin = ((job->base >> 5) & 3) * 16;
    uint8_t *out = job->output + ((job->base >> 11) & 7) * 8;
    for (unsigned lane = 0; lane < 16; ++lane) {
      const uint32_t product = fp_binary(s, FPCALL_MUL, FPCALL_W32, get_element(vs2, begin + lane, 2),
                                         descriptor & UINT32_C(0x7fffffff));
      const EvuLowpResult code = evu_lowp_convert((descriptor >> 31) ? product : 0, EVU_CVT_MXFP4_F32, 127);
      job->flags |= code.flags;
      if (!(lane & 1)) out[lane / 2] = code.bits & 15;
      else out[lane / 2] |= (code.bits & 15) << 4;
    }
  } else if (evu_low_precision(job->opcode)) {
    job->uses_fp = true;
    const EvuLowpOp op = evu_lowp_op(job->opcode);
    const bool packed = op.format == EVLP_E2M1;
    const unsigned low_sew = op.format == EVLP_BF16 ? 1 : 0;
    for (unsigned element = 0; element < vl; ++element) {
      const uint32_t source = op.decode && packed ? (vs2[element / 2] >> (4 * (element & 1))) & 15 :
        get_element(vs2, element, op.decode ? low_sew : 2);
      const EvuLowpResult converted = evu_lowp_convert(source, job->opcode, op.scaled ? vs1[0] : 127);
      job->flags |= converted.flags;
      if (!op.decode && packed) {
        if (!(element & 1)) job->output[element / 2] = converted.bits & 15;
        else job->output[element / 2] |= (converted.bits & 15) << 4;
      } else set_element(job->output, element, op.decode ? 2 : low_sew, converted.bits);
    }
  } else if (evu_rvv_math(job->opcode)) {
    execute_rvv_math(job, vs2, vs1, vl);
  } else switch (job->opcode) {
  case EVU_PACKED_E4M3_PRODUCT:
    job->uses_fp = true;
    if (!vl) job->writes_vrf = false;
    for (unsigned i = 0; i < vl; ++i) {
      const float32_t a = native_widen(vs2[i], EVU_CVT_F32_E4M3);
      const float32_t b = native_widen(vs1[i], EVU_CVT_F32_E4M3);
      set_element(job->output, i, 2, f32_mul(a, b).v);
    }
    break;
  case EVU_BF16_ADD:
  case EVU_BF16_MUL:
    if (vl) execute_bf16(job, vs2, vs1, vl);
    else job->writes_vrf = false;
    break;
  case EVU_ADD:
  case EVU_SUB:
  case EVU_AND:
  case EVU_OR:
  case EVU_XOR:
  case EVU_MUL:
  case EVU_MAC:
  case EVU_SLL:
  case EVU_SRL:
  case EVU_SRA:
  case EVU_MIN:
  case EVU_MAX:
  case EVU_MINU:
  case EVU_MAXU:
  case EVU_SATADD:
  case EVU_SATSUB:
    execute_integer_ew(s, job, vs2, vs1, job->output, vl, vlmax);
    break;
  case EVU_WADD:
  case EVU_WSUB:
  case EVU_WMUL:
    execute_widening(job, vs2, vs1, job->output, vl, vlmax);
    break;
  case EVU_FADD:
  case EVU_FSUB:
  case EVU_FMUL:
  case EVU_FMACC:
  case EVU_FDIV:
  case EVU_FMIN:
  case EVU_FMAX:
    execute_fp_ew(s, job, vs2, vs1, job->output, vl, vlmax);
    job->uses_fp = true;
    break;
  case EVU_EXP2:
    execute_exp2(s, job, vs2, job->output, vl, vlmax);
    job->uses_fp = true;
    break;
  case EVU_REDUCE_SUM:
  case EVU_REDUCE_AND:
  case EVU_REDUCE_OR:
  case EVU_REDUCE_XOR:
  case EVU_REDUCE_MIN:
  case EVU_REDUCE_MAX:
    execute_reduce(job, vs2, vs1, job->output, vl);
    break;
  case EVU_FREDUCE_SUM:
  case EVU_FREDUCE_MIN:
  case EVU_FREDUCE_MAX:
    execute_fp_reduce(s, job, vs2, vs1, job->output, vl);
    job->uses_fp = true;
    break;
  case EVU_GATHER:
  case EVU_GATHER_IMM:
  case EVU_SLIDE_UP:
  case EVU_SLIDE_DOWN:
    execute_permute(job, vs2, vs1, job->output, vl, vlmax);
    break;
  default:
    Assert(0, "EVU reference implementation missing opcode 0x%x", job->opcode);
  }

  job->flags |= (uint8_t)softfloat_exceptionFlags;
  softfloat_exceptionFlags = saved_flags;
  softfloat_roundingMode = saved_rounding;
  softfloat_detectTininess = saved_tininess;
}

void evu_publish_completion_flags(EvuJob *job) {
  if (job->cause && !(cpu.evu.status & 2)) {
    cpu.evu.status = 2 | (job->fault_address_valid ? 4 : 0);
    cpu.evu.cause = job->cause;
    cpu.evu.epc = job->pc;
    cpu.evu.tval = job->fault_address_valid ? job->fault_address : 0;
  }
  cpu.evu.fflags |= job->flags;
  cpu.evu.vxsat |= job->vxsat;
  if (job->cause || job->flags || job->vxsat || job->writes_vrf || job->updates_vector_state)
    evu_context_dirty();
}

#endif
