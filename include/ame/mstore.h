#ifndef __AME_MSTORE_H__
#define __AME_MSTORE_H__

#include <common.h>

#ifdef CONFIG_RV_AME

#include <isa-def.h>

enum { MSEW_FP4 = 7 };

/* This header is expanded inside execute(); keep the helper as a macro
 * instead of defining a block-scope function, which is invalid in C. */
#define matrix_row_bytes(columns, msew) \
  ((msew) == MSEW_FP4 ? (((columns) + 1) / 2) : ((columns) << (msew)))

typedef struct {
  uint64_t base_vaddr;
  uint64_t stride;
  uint64_t pc;
  uint32_t row;
  uint32_t column;
  uint32_t msew;
  bool     transpose;

  bool     valid[MSYNC];
  uint64_t mrelease[MSYNC];
} mstore_info_t;

#endif // CONFIG_RV_AME
#endif // __AME_MSTORE_H__

