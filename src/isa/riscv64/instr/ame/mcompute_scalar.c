/***************************************************************************************
* Copyright (c) 2020-2025 Institute of Computing Technology, Chinese Academy of Sciences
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

#include <common.h>

#if defined(CONFIG_RV_AME) && !defined(CONFIG_SHARE_REF)

#include "mcompute_impl.h"
#include "../local-include/csr.h"
#include <rtl/fp.h>

static bool is_signed_int_mtype(uint64_t type_code) {
  switch (type_code) {
    case MTYPECODE_UINT4:
    case MTYPECODE_UINT8:
      return false;
    case MTYPECODE_INT4:
    case MTYPECODE_INT8:
    case MTYPECODE_INT32:
    default:
      return true;
  }
}

static rtlreg_t mma_int_operand(int reg, uint64_t row, uint64_t k, bool packed, bool is_signed) {
  if (packed) {
    int value = get_packed_nibble(mtreg_l8(reg, row, k / 2), k);
    return is_signed && value >= 8 ? value - 16 : value;
  }
  rtlreg_t value;
  get_mreg(reg, row, k, &value, 0, is_signed);
  return value;
}

void scalar_int_mmacc(int td, int ts1, int ts2,
                      uint64_t tile_m, uint64_t tile_n, uint64_t tile_k,
                      mcfg_t s1mcfg, mcfg_t s2mcfg, uint8_t dsize) {
  bool packed = get_pack(s1mcfg) == 2;
  bool s1_signed = is_signed_int_mtype(s1mcfg.type_code);
  bool s2_signed = is_signed_int_mtype(s2mcfg.type_code);
  rtlreg_t tmp_reg[3];
  int64_t int_max = INT64_MAX >> (64 - 8 * (1 << dsize));
  int64_t int_min = INT64_MIN >> (64 - 8 * (1 << dsize));
  for (uint64_t i = 0; i < tile_m && tile_k != 0; i++) {
    for (uint64_t j = 0; j < tile_n; j++) {
      rtlreg_t acc;
      get_mreg(td, i, j, &acc, dsize, true);
      for (uint64_t k = 0; k < tile_k; k++) {
        tmp_reg[1] = mma_int_operand(ts1, i, k, packed, s1_signed);
        tmp_reg[2] = mma_int_operand(ts2, j, k, packed, s2_signed);
        if (msaten->val) {
          int64_t result = (int64_t)tmp_reg[1] * (int64_t)tmp_reg[2] + (int64_t)acc;
          if (result > int_max) {
            result = int_max;
            msat->val = 1;
          } else if (result < int_min) {
            result = int_min;
            msat->val = 1;
          }
          acc = result;
        } else {
          acc += tmp_reg[1] * tmp_reg[2];
        }
      }
      set_mreg(td, i, j, acc, dsize);
    }
  }
}

#ifndef CONFIG_FPU_NONE

// XSAI V2 unscaled MMACC rules, XiangShan-Design-Doc f1f9f4b, cute/Numerics.md.
#define MMACC_REDUCE_BYTES 32
#define MMACC_ALIGN_FRACTION 25
#define FP32_CANONICAL_NAN UINT32_C(0x7fc00000)
#define FP32_INF UINT32_C(0x7f800000)

typedef struct {
  uint8_t log2_bytes;
  uint8_t exponent_bits;
  uint8_t fraction_bits;
  uint8_t bias;
  uint8_t drop_low_bits;
  bool e4m3;
  int zero_acc_exponent;
} mmacc_format_t;

static const mmacc_format_t mmacc_formats[] = {
  // log2 bytes, exponent bits, fraction bits, bias, dropped bits, E4M3, zero-C exponent
  [FLOAT_MMACC_FP16_FP16_FP16]       = {1, 5, 10, 15,  0, false, INT32_MIN},
  [FLOAT_MMACC_FP8E4M3_FP8E4M3_FP32] = {0, 4, 3,   7,  0, true,  INT32_MIN},
  [FLOAT_MMACC_FP8E5M2_FP8E5M2_FP32] = {0, 5, 2,  15,  0, false, INT32_MIN},
  [FLOAT_MMACC_FP16_FP16_FP32]       = {1, 5, 10, 15,  0, false, INT32_MIN},
  [FLOAT_MMACC_BF16_BF16_FP32]       = {1, 8, 7, 127,  0, false, -6},
  [FLOAT_MMACC_TF32_TF32_FP32]       = {2, 8, 10, 127, 13, false, -6},
  [FLOAT_MMACC_FP32_FP32_FP32]       = {2, 8, 23, 127,  0, false, -6},
};

typedef struct {
  int32_t significand;
  uint16_t exponent;
  bool signaling_nan;
} mmacc_operand_t;

// Exponent 255 represents special values. A significand of 0 means NaN;
// +/-1 represent the two infinities. Finite zero has exponent 1.
static inline mmacc_operand_t decode_operand(uint32_t bits, const mmacc_format_t *format) {
  bits >>= format->drop_low_bits;
  unsigned fraction_mask = (1u << format->fraction_bits) - 1;
  unsigned exponent_mask = (1u << format->exponent_bits) - 1;
  unsigned fraction = bits & fraction_mask;
  unsigned sign_position = format->fraction_bits + format->exponent_bits;
  unsigned exponent = (bits >> format->fraction_bits) & exponent_mask;
  int sign = (bits >> sign_position) & 1 ? -1 : 1;

  if (unlikely(exponent == exponent_mask)) {
    if (!format->e4m3) {
      bool signaling_nan = fraction && !(fraction & (1u << (format->fraction_bits - 1)));
      return (mmacc_operand_t){fraction ? 0 : sign, 255, signaling_nan};
    }
    if (fraction == fraction_mask) {
      return (mmacc_operand_t){0, 255, false};
    }
  }
  int magnitude = fraction + (exponent ? fraction_mask + 1 : 0);
  return (mmacc_operand_t){sign * magnitude, exponent ? exponent : 1, false};
}

static void decode_row(mmacc_operand_t *decoded, int reg, uint64_t row, uint64_t tile_k,
                       const mmacc_format_t *format) {
  for (uint64_t k = 0; k < tile_k; k++) {
    rtlreg_t bits;
    get_mreg(reg, row, k, &bits, format->log2_bytes, false);
    decoded[k] = decode_operand(bits, format);
  }
}

static inline uint64_t round_shift(uint64_t magnitude, unsigned shift, bool negative, unsigned rm,
                                   bool *inexact) {
  if (shift == 0) return magnitude;
  uint64_t retained = shift < 64 ? magnitude >> shift : 0;
  uint64_t discarded = shift < 64 ? magnitude - (retained << shift) : magnitude;
  *inexact |= discarded != 0;
  if (rm == FPCALL_RM_RTZ) return retained;
  if (rm == FPCALL_RM_RDN) return retained + (negative && discarded != 0);
  if (rm == FPCALL_RM_RUP) return retained + (!negative && discarded != 0);
  if (shift > 64) return retained;
  uint64_t half = UINT64_C(1) << (shift - 1);
  return retained + (discarded > half ||
                     (discarded == half && (rm == FPCALL_RM_RMM || (retained & 1))));
}

// Round on the common alignment grid before adding the terms.
static inline int32_t align_term(int64_t value, int extra_bits, unsigned distance, unsigned rm,
                                 bool *inexact) {
  bool negative = value < 0;
  uint64_t magnitude = negative ? -value : value;
  unsigned shift = distance < 31 ? distance : 31;
  if (extra_bits >= 0) {
    magnitude <<= extra_bits;
  } else {
    shift += -extra_bits;
  }
  int32_t aligned = round_shift(magnitude, shift, negative, rm, inexact);
  return negative ? -aligned : aligned;
}

static uint32_t pack_block(int64_t sum, int exponent, bool fp16_acc, unsigned rm, uint32_t *flags) {
  if (!sum) return 0;
  const int fraction_bits = fp16_acc ? 10 : 23;
  const int exponent_max = fp16_acc ? 31 : 255;
  const int bias_delta = fp16_acc ? 127 - 15 : 0;
  uint32_t sign_bit = fp16_acc ? UINT32_C(0x8000) : UINT32_C(0x80000000);
  bool negative = sum < 0;
  uint32_t sign = negative ? sign_bit : 0;
  uint64_t magnitude = negative ? -sum : sum;
  int leading = 63 - __builtin_clzll(magnitude);
  int biased_exponent = exponent + leading - MMACC_ALIGN_FRACTION - bias_delta;
  // Use the destination's subnormal grid directly to avoid double rounding.
  int precision_shift = leading - fraction_bits;
  int shift = precision_shift;
  if (biased_exponent <= 0) shift += 1 - biased_exponent;
  bool inexact = false;
  uint32_t mantissa = shift > 0 ? round_shift(magnitude, shift, negative, rm, &inexact)
                                : magnitude << -shift;
  if (inexact) *flags |= FPCALL_EX_NX;
  if (biased_exponent <= 0) {
    if (inexact) {
      // Detect tininess after rounding to destination precision with an unbounded exponent.
      bool tiny = true;
      if (biased_exponent == 0 && precision_shift > 0) {
        tiny = round_shift(magnitude, precision_shift, negative, rm, &inexact) < (2u << fraction_bits);
      }
      if (tiny) *flags |= FPCALL_EX_UF;
    }
    return mantissa || rm != FPCALL_RM_RTZ ? sign | mantissa : 0;
  }
  if (mantissa == (2u << fraction_bits)) {
    mantissa >>= 1;
    biased_exponent++;
  }
  if (biased_exponent >= exponent_max) {
    *flags |= FPCALL_EX_OF | FPCALL_EX_NX;
    uint32_t inf = (uint32_t)exponent_max << fraction_bits;
    // The RTL's truncating path maps finite overflow to infinity.
    bool finite = (rm == FPCALL_RM_RDN && sum > 0) || (rm == FPCALL_RM_RUP && sum < 0);
    return sign | (inf - finite);
  }
  return sign | ((uint32_t)biased_exponent << fraction_bits) |
         (mantissa & ((1u << fraction_bits) - 1));
}

static inline uint32_t reduce_block(const mmacc_operand_t *a, const mmacc_operand_t *b, unsigned lanes,
                                    uint32_t acc, const mmacc_format_t *format, bool fp16_acc,
                                    unsigned rm, uint32_t *flags) {
  // FP16 writeback uses the same internal scale as FP32 and rounds to the
  // destination format at the end of each block.
  const unsigned acc_fraction_bits = fp16_acc ? 10 : 23;
  const unsigned acc_sign_shift = fp16_acc ? 15 : 31;
  const uint32_t acc_inf = fp16_acc ? UINT32_C(0x7c00) : FP32_INF;
  const uint32_t acc_nan = fp16_acc ? UINT32_C(0x7e00) : FP32_CANONICAL_NAN;
  unsigned acc_fraction = acc & ((1u << acc_fraction_bits) - 1);
  int acc_exp = (acc & acc_inf) >> acc_fraction_bits;
  bool acc_is_special = (acc & acc_inf) == acc_inf;
  bool nan = acc_is_special && acc_fraction;
  unsigned infinities = 0;
  if (unlikely(acc_is_special)) {
    if (!nan) {
      infinities = 1u << (acc >> acc_sign_shift);
    } else if (!(acc_fraction & (1u << (acc_fraction_bits - 1)))) {
      *flags |= FPCALL_EX_NV;
    }
  }
  int32_t acc_sig = acc_is_special ? 0 : acc_fraction + (acc_exp ? 1u << acc_fraction_bits : 0);
  if (acc >> acc_sign_shift) acc_sig = -acc_sig;
  if (!acc_exp) acc_exp = 1;
  if (fp16_acc) acc_exp += 127 - 15;
  int exponent = acc_sig ? acc_exp : format->zero_acc_exponent;

  int64_t products[MMACC_REDUCE_BYTES];
  int16_t exponents[MMACC_REDUCE_BYTES];
  const int product_bias = 127 - 2 * format->bias;
  const int product_shift = MMACC_ALIGN_FRACTION - 2 * format->fraction_bits;
  for (unsigned k = 0; k < lanes; k++) {
    int a_sig = a[k].significand;
    int b_sig = b[k].significand;
    int a_exp = a[k].exponent;
    int b_exp = b[k].exponent;
    if (unlikely(a_exp == 255 || b_exp == 255)) {
      if (!a_sig || !b_sig) {
        bool operand_nan = (a_exp == 255 && !a_sig) || (b_exp == 255 && !b_sig);
        if (!operand_nan || a[k].signaling_nan || b[k].signaling_nan) {
          *flags |= FPCALL_EX_NV; // Signaling NaN or zero times infinity.
        }
        nan = true;
      } else {
        infinities |= 1u << ((a_sig < 0) != (b_sig < 0));
      }
      products[k] = 0;
      exponents[k] = 0;
      continue;
    }
    int product_exp = a_exp + b_exp + product_bias;
    exponents[k] = product_exp;
    int64_t product = (int64_t)a_sig * b_sig;
    products[k] = product;
    if (product && product_exp > exponent) exponent = product_exp;
  }
  if (unlikely(nan || infinities)) {
    if (infinities == 3) *flags |= FPCALL_EX_NV;
    uint32_t sign = (infinities >> 1) << acc_sign_shift;
    return nan || infinities == 3 ? acc_nan : acc_inf | sign;
  }
  if (exponent == INT32_MIN) return 0;

  // Each segment has at most eight terms of magnitude below 2^27, and each
  // half has two segments. The total is bounded by 32 * (15 * 15 << 19)
  // + (1 << 26), which fits the signed 33-bit sum. The adder tree can be
  // collapsed once all terms have been aligned.
  bool inexact = false;
  int64_t sum = acc_sig ? align_term(acc_sig, MMACC_ALIGN_FRACTION - acc_fraction_bits,
                                     exponent - acc_exp, rm, &inexact) : 0;
  for (unsigned k = 0; k < lanes; k++) {
    if (products[k]) {
      sum += align_term(products[k], product_shift, exponent - exponents[k], rm, &inexact);
    }
  }
  if (inexact) *flags |= FPCALL_EX_NX;
  return pack_block(sum, exponent, fp16_acc, rm, flags);
}

static inline __attribute__((always_inline))
uint32_t reduce_tile(int td, int ts1, int ts2, uint64_t tile_m, uint64_t tile_n, uint64_t tile_k,
                     const mmacc_format_t *format, bool fp16_acc, unsigned rm) {
  // Decode each source element once. Reuse B across output rows and the
  // current A row across output columns. Missing K lanes are positive zero.
  mmacc_operand_t b[ROWNUM][TRENUM8];
  for (uint64_t j = 0; j < tile_n; j++) {
    decode_row(b[j], ts2, j, tile_k, format);
  }
  const unsigned block_lanes = MMACC_REDUCE_BYTES >> format->log2_bytes;
  uint32_t flags = 0;
  for (uint64_t i = 0; i < tile_m; i++) {
    mmacc_operand_t a[TRENUM8];
    decode_row(a, ts1, i, tile_k, format);
    for (uint64_t j = 0; j < tile_n; j++) {
      uint32_t acc = fp16_acc ? macc_l16(td, i, j) : macc_l32(td, i, j);
      for (uint64_t k = 0; k < tile_k; k += block_lanes) {
        unsigned lanes = tile_k - k < block_lanes ? tile_k - k : block_lanes;
        acc = reduce_block(a + k, b[j] + k, lanes, acc, format, fp16_acc, rm, &flags);
      }
      if (fp16_acc) {
        macc_l16(td, i, j) = acc;
      } else {
        macc_l32(td, i, j) = acc;
      }
    }
  }
  return flags;
}

uint32_t scalar_float_mmacc(int td, int ts1, int ts2,
                            uint64_t tile_m, uint64_t tile_n, uint64_t tile_k,
                            float_mmacc_type_t type, unsigned rm) {
  if (tile_m == 0 || tile_n == 0 || tile_k == 0) return 0;

  const mmacc_format_t *format = &mmacc_formats[type];
  if (type == FLOAT_MMACC_FP16_FP16_FP16) {
    return reduce_tile(td, ts1, ts2, tile_m, tile_n, tile_k, format, true, rm);
  }
  return reduce_tile(td, ts1, ts2, tile_m, tile_n, tile_k, format, false, rm);
}

#endif // CONFIG_FPU_NONE

#endif // CONFIG_RV_AME && !CONFIG_SHARE_REF
