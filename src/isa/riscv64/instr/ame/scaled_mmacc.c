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
#ifdef CONFIG_RV_AME
#include "mcompute_impl.h"
#include <isa.h>
#include <rtl/fp.h>

// Finite values represent (-1)^sign * sig * 2^exp. All input products,
// including both scale significands, fit exactly in the integer significand.
typedef struct {
  uint32_t sig;
  int exp;
  bool sign, inf, nan, signaling;
} scaled_number_t;

static scaled_number_t decode_binary(unsigned bits, int eb, int fb, bool ieee) {
  unsigned exp_mask = (1u << eb) - 1, frac_mask = (1u << fb) - 1;
  unsigned exp = (bits >> fb) & exp_mask, frac = bits & frac_mask;
  scaled_number_t v = {.sign = bits >> (fb + eb)};
  if (ieee && exp == exp_mask) {
    v.inf = frac == 0;
    v.nan = frac != 0;
    v.signaling = v.nan && !(frac & (1u << (fb - 1)));
  } else if (eb == 4 && exp == exp_mask && frac == frac_mask) {
    v.nan = true; // E4M3 finite-only encoding
  } else {
    v.sig = frac + (exp ? 1u << fb : 0);
    v.exp = (int)(exp ? exp : 1) - (int)(exp_mask >> 1) - fb;
  }
  return v;
}

static scaled_number_t decode_scale(unsigned bits, unsigned type) {
  if (type == MTYPECODE_NVFP4) return decode_binary(bits & 0x7f, 4, 3, false);
  return (scaled_number_t){.sig = 1, .exp = (int)bits - 127, .nan = bits == 255};
}

static scaled_number_t operand(int reg, unsigned row, unsigned k, unsigned type) {
  if (type == MTYPECODE_MXFP8E5M2) return decode_binary(mtreg_l8(reg, row, k), 5, 2, true);
  if (type == MTYPECODE_MXFP8E4M3) return decode_binary(mtreg_l8(reg, row, k), 4, 3, false);
  unsigned nibble = get_mreg_nibble(reg, row, k);
  if (type == MTYPECODE_MXINT4)
    return (scaled_number_t){.sig = nibble < 8 ? nibble : 16 - nibble, .exp = -2, .sign = nibble >= 8};
  return decode_binary(nibble, 2, 1, false);
}

static uint64_t shift_right_jam(uint64_t value, unsigned n) {
  if (!n) return value;
  if (n >= 64) return value != 0;
  return (value >> n) | ((value << (64 - n)) != 0);
}

static uint64_t normalize(scaled_number_t v, int *top) {
  if (!v.sig) return 0;
  unsigned bit = 31 - __builtin_clz(v.sig);
  *top = v.exp + (int)bit;
  return (uint64_t)v.sig << (61 - bit);
}

static uint32_t add_to_acc(scaled_number_t p, uint32_t acc, unsigned rm, unsigned *flags) {
  scaled_number_t c = decode_binary(acc, 8, 23, true);
  if (c.signaling || p.signaling || (p.inf && c.inf && p.sign != c.sign)) *flags |= FPCALL_EX_NV;
  if (p.nan || c.nan || (p.inf && c.inf && p.sign != c.sign)) return 0x7fc00000;
  if (p.inf) return ((uint32_t)p.sign << 31) | 0x7f800000;
  if (c.inf || (!p.sig && c.sig)) return acc;

  int ep = -1024, ec = -1024;
  uint64_t pm = normalize(p, &ep), cm = normalize(c, &ec);
  int top = ep > ec ? ep : ec;
  pm = shift_right_jam(pm, top - ep);
  cm = shift_right_jam(cm, top - ec);
  bool sign = pm > cm ? p.sign : c.sign;
  uint64_t sum = p.sign == c.sign ? pm + cm : (pm > cm ? pm - cm : cm - pm);
  if (!sum) return (uint32_t)(p.sign == c.sign ? c.sign : rm == FPCALL_RM_RDN) << 31;

  int high = 63 - __builtin_clzll(sum);
  int exponent = top + high - 61;
  int unit = (exponent < -126 ? -126 : exponent) - 23;
  int shift = unit - (top - 61);
  // Preserve guard, round and sticky bits for a single binary32 rounding.
  uint64_t ext = shift > 3 ? shift_right_jam(sum, shift - 3) : sum << (3 - shift);
  uint32_t sig = ext >> 3, tail = ext & 7;
  bool inc = (rm == FPCALL_RM_RNE && (tail > 4 || (tail == 4 && (sig & 1)))) ||
             (rm == FPCALL_RM_RMM && tail >= 4) ||
             (tail && (sign ? rm == FPCALL_RM_RDN : rm == FPCALL_RM_RUP));
  sig += inc;
  if (sig == (1u << 24)) {
    sig >>= 1;
    exponent++;
  }
  uint32_t sign_bit = (uint32_t)sign << 31;
  if (exponent > 127) {
    *flags |= FPCALL_EX_OF | FPCALL_EX_NX;
    bool finite = rm == FPCALL_RM_RTZ || (sign ? rm == FPCALL_RM_RUP : rm == FPCALL_RM_RDN);
    return sign_bit | (finite ? 0x7f7fffff : 0x7f800000);
  }
  if (tail) {
    *flags |= FPCALL_EX_NX;
    if (sig < (1u << 23)) *flags |= FPCALL_EX_UF;
  }
  uint32_t biased = sig < (1u << 23) ? 0 : (exponent < -126 ? 1 : exponent + 127);
  return sign_bit | (biased << 23) | (sig & 0x7fffff);
}

uint32_t scaled_mmacc(int dest, int a, int b, unsigned m, unsigned n, unsigned k,
                      mcfg_t cfg, unsigned rm) {
  unsigned flags = 0, group = scale_group_size(cfg);
  for (unsigned i = 0; i < m; ++i) {
    for (unsigned j = 0; j < n; ++j) {
      uint32_t acc = macc_l32(dest, i, j);
      bool nan_scale = false;
      for (unsigned first = 0; first < k; first += group) {
        scaled_number_t sa = decode_scale(cpu.mscale[a][i][first / group], cfg.type_code);
        scaled_number_t sb = decode_scale(cpu.mscale[b][j][first / group], cfg.type_code);
        if (sa.nan || sb.nan) {
          nan_scale = true;
          continue;
        }
        for (unsigned t = first; t < k && t < first + group; ++t) {
          scaled_number_t x = operand(a, i, t, cfg.type_code);
          scaled_number_t y = operand(b, j, t, cfg.type_code);
          bool zero = (!x.sig && !x.inf && !x.nan) || (!y.sig && !y.inf && !y.nan) || !sa.sig || !sb.sig;
          bool inf = x.inf || y.inf;
          scaled_number_t p = {
            .sig = x.sig * y.sig * sa.sig * sb.sig,
            .exp = x.exp + y.exp + sa.exp + sb.exp,
            .sign = x.sign != y.sign, .inf = inf && !zero && !x.nan && !y.nan,
            .nan = x.nan || y.nan || (inf && zero),
            .signaling = x.signaling || y.signaling || (inf && zero),
          };
          acc = add_to_acc(p, acc, rm, &flags);
        }
      }
      macc_l32(dest, i, j) = nan_scale ? 0x7fc00000 : acc;
    }
  }
  return flags;
}
#endif
