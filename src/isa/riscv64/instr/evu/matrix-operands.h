#ifndef NEMU_EVU_MATRIX_OPERANDS_H
#define NEMU_EVU_MATRIX_OPERANDS_H

#include "mxint4-cvt.h"
#include <math.h>
#include <string.h>

/* Scale the exact binary64 magnitude. All finite FP32 values and the five
 * FP6 magnitude bits fit without binary64 underflow, overflow or rounding. */
static inline double matrix_fp6_magnitude(unsigned magnitude, bool e3) {
  unsigned fraction_bits = e3 ? 2 : 3;
  unsigned unit = 1u << fraction_bits;
  unsigned exponent = magnitude >> fraction_bits;
  unsigned significand = magnitude % unit + (exponent ? unit : 0);
  return ldexp(significand, (int)(exponent ? exponent : 1) - (e3 ? 3 : 1) - (int)fraction_bits);
}

static inline EvuLowpResult matrix_fp6_encode(uint32_t src, uint8_t scale, bool e3) {
  uint32_t mag = src & 0x7fffffff;
  unsigned sign = (src >> 31) << 5;
  if (mag > 0x7f800000 || scale == 255) return (EvuLowpResult){31, 16};
  if (mag == 0x7f800000) return (EvuLowpResult){sign | 31, 5};
  float f;
  memcpy(&f, &mag, sizeof(f));
  double x = ldexp((double)f, 127 - (int)scale);
  unsigned code = 0;
  for (; code < 31; ++code) {
    double low = matrix_fp6_magnitude(code, e3), high = matrix_fp6_magnitude(code + 1, e3);
    double midpoint = (low + high) * 0.5;
    if (x < midpoint || (x == midpoint && !(code & 1))) break;
  }
  double rounded = matrix_fp6_magnitude(code, e3);
  if (code == 31 && x >= rounded + (rounded - matrix_fp6_magnitude(30, e3)) * 0.5)
    return (EvuLowpResult){sign | 31, 5};
  return (EvuLowpResult){sign | code, x == rounded ? 0 : code < (e3 ? 4u : 8u) ? 3 : 1};
}

static inline EvuLowpResult matrix_fp6_decode(unsigned code, uint8_t scale, bool e3) {
  if (scale == 255) return (EvuLowpResult){0x7fc00000, 16};
  unsigned frac = e3 ? 2 : 3, exp = (code & 31) >> frac, unit = 1u << frac;
  return evu_lowp_expand((uint32_t)((code >> 5) & 1) << 31,
    (code & (unit - 1)) + (exp ? unit : 0),
    (int)(exp ? exp : 1) - (e3 ? 3 : 1) - (int)frac + (int)scale - 127);
}

static inline EvuLowpResult matrix_convert(unsigned mode, uint32_t input, uint8_t scale) {
  switch (mode) {
  case 16: case 18: return evu_mxint4_convert(input, 127, mode == 18);
  case 17: {
    EvuLowpResult r = evu_lowp_convert(input, EVU_CVT_U8_F32, 127);
    return r.bits > 15 ? (EvuLowpResult){15, 16} : r;
  }
  case 19: return evu_lowp_expand(0, input & 15, 0);
  case 20: case 21: return matrix_fp6_encode(input, scale, mode == 21);
  case 22: case 23: return matrix_fp6_decode(input, scale, mode == 23);
  default: return evu_mxint4_convert(input, scale, mode == 28);
  }
}

static inline float32_t matrix_scale(uint8_t code) {
  return native_word(code == 255 ? 0x7fc00000 : evu_lowp_expand(0, 1, (int)code - 127).bits);
}

static inline uint32_t matrix_dot(unsigned mode, const uint8_t *a, const uint8_t *b,
                                  uint8_t sa, uint8_t sb, uint32_t seed) {
  float64_t sum = {.v = 0};
  for (unsigned i = 0; i < 32; i++) {
    bool integer = mode == 24;
    unsigned decoder = integer ? 18 : mode == 25 ? 22 : 23;
    float32_t x = native_word(matrix_convert(decoder, native_low_code(a, i, integer), 127).bits);
    float32_t y = native_word(matrix_convert(decoder, native_low_code(b, i, integer), 127).bits);
    sum = f64_mulAdd(f32_to_f64(x), f32_to_f64(y), sum);
  }
  return f32_add(f32_mul(f32_mul(f64_to_f32(sum), matrix_scale(sa)), matrix_scale(sb)), native_word(seed)).v;
}
#endif
