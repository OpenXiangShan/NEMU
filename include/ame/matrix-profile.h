#ifndef __RISCV64_MATRIX_PROFILE_H__
#define __RISCV64_MATRIX_PROFILE_H__

#include <common.h>
#include <cpu/decode.h>

#ifdef CONFIG_RV_AME

typedef struct {
  bool enabled;
  const char *name;
  uint64_t rows;
  uint64_t ab_row_bytes;
  uint64_t acc_row_bytes;
} MatrixTileProfile;

extern MatrixTileProfile matrix_tile_profile;

bool matrix_tile_profile_select(const char *name);
void matrix_tile_profile_print(void);

#endif // CONFIG_RV_AME

#endif // __RISCV64_MATRIX_PROFILE_H__
