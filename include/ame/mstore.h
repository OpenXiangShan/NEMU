#ifndef __AME_MSTORE_H__
#define __AME_MSTORE_H__

#include <common.h>

#ifdef CONFIG_RV_AME

enum { MSEW_FP4 = 7 };

static inline size_t matrix_row_bytes(size_t columns, int msew) {
  if (msew == MSEW_FP4) return (columns + 1) / 2;
  return columns << msew;
}

#endif // CONFIG_RV_AME
#endif // __AME_MSTORE_H__

