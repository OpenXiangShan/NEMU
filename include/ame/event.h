#ifndef __AME_EVENT_H__
#define __AME_EVENT_H__

#include <common.h>

#ifdef CONFIG_RV_AME

// INT4/UINT4/NVFP4/MXFP4/MXINT4 share the MSEW=7 AMU ABI width.
enum { MSEW_SCALE = 4, MSEW_PACKED4 = 7 };

// The field order is part of the AMU control ABI shared with XSAI.
typedef struct {
  uint8_t  valid;
  uint8_t  op;
  uint8_t  rm;
  uint8_t  md;       // also used as ms
  uint8_t  sat;      // also used as ls
  uint8_t  ms1;
  uint8_t  ms2;
  uint16_t mtilem;   // also used as row
  uint16_t mtilen;   // also used as column
  uint16_t mtilek;
  uint8_t  types1;   // also used as isacc
  uint8_t  types2;
  uint8_t  typed;    // also used as widths
  uint8_t  isfp;     // also used as transpose
  // MMA: when set, types1/types2 are NVFP4=0, MXFP4=1, MXINT4=2,
  // MXFP8 E5M2=3 or MXFP8 E4M3=4. For MLS widths=4, mtilem and
  // mtilen are the register row and scale-group counts, for both A and B.
  uint8_t block_scaled;
  uint64_t base;
  uint64_t stride;
  uint64_t pc;
} amu_ctrl_event_t;

// The memory interface supplies B dimensions in (K, N) order. Scale MLS
// events carry (register rows, K groups) for both A and B.
static inline void amu_set_mls_shape(amu_ctrl_event_t *event, uint16_t dim0,
                                     uint16_t dim1, uint8_t msew) {
  bool b_scale = msew == MSEW_SCALE && !event->types1 && !event->types2;
  event->mtilem = b_scale ? dim1 : dim0;
  event->mtilen = b_scale ? dim0 : dim1;
  event->typed = msew;
}

// Natural-layout CRC64-ISO completion, shared with DiffTest's MatrixHashResult.
// lo is the CRC, hi is reserved and must be zero; preserve the ABI field order.
typedef struct {
  uint64_t lo;
  uint64_t hi;
  uint32_t bytes;
} amu_hash_t;

#endif // CONFIG_RV_AME

#endif // __AME_EVENT_H__
