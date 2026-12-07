#ifndef NEMU_EVU_MXINT4_CVT_H
#define NEMU_EVU_MXINT4_CVT_H

#include "lowp.h"

static inline EvuLowpResult evu_mxint4_convert(uint32_t input, uint8_t scale, bool decode) {
  if (scale == 255) return (EvuLowpResult){decode ? 0x7fc00000u : 7u, 16};
  if (decode) {
    const unsigned code = input & 15;
    const bool negative = code >= 8;
    return evu_lowp_expand((uint32_t)negative << 31, negative ? 16 - code : code, (int)scale - 127);
  }
  const bool negative = input >> 31;
  const unsigned exp = (input >> 23) & 255;
  const uint32_t frac = input & 0x7fffff;
  const unsigned limit = negative ? 8 : 7;
  if (exp == 255) return (EvuLowpResult){frac ? 7 : limit, 16};
  if (!exp && !frac) return (EvuLowpResult){0, 0};
  // Scale is a power of two. Keep the full source significand through
  // the shift, including subnormals, and round once to an integer.
  int exponent = (exp ? (int)exp : 1) - (int)scale;
  uint32_t sig = exp ? frac | 0x800000 : frac;
  if (exponent > 3) return (EvuLowpResult){limit, 16};
  bool inexact;
  uint32_t mag = evu_lowp_round(sig, 23 - exponent, &inexact);
  if (mag > limit) return (EvuLowpResult){limit, 16};
  return (EvuLowpResult){(negative ? 0u - mag : mag) & 15u, inexact};
}

#endif
