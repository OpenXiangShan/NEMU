#ifndef NEMU_EVU_NATIVE_ARITHMETIC_H
#define NEMU_EVU_NATIVE_ARITHMETIC_H

#include "lowp.h"
#include <softfloat.h>

static inline uint32_t native_low_code(const uint8_t *bytes, unsigned index, bool nibble) {
  return nibble ? (bytes[index / 2] >> (4 * (index % 2))) & 15 : bytes[index];
}

static inline float32_t native_word(uint32_t word) {
  return (float32_t){.v = word};
}

static inline float32_t native_widen(uint32_t code, unsigned opcode) {
  EvuLowpResult result = evu_lowp_convert(code, opcode, 127);
  softfloat_exceptionFlags |= result.flags;
  return native_word(result.bits);
}

#endif
