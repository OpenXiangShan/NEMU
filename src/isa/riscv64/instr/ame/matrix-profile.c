/***************************************************************************************
* Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of Sciences
*
* NEMU is licensed under Mulan PSL v2.
***************************************************************************************/

#include <common.h>

#ifdef CONFIG_RV_AME

#include <cpu/cpu.h>
#include <string.h>
#include <ame/matrix-profile.h>

#define COMPILED_ROWS (CONFIG_RV_AME_TLEN / CONFIG_RV_AME_TRLEN)
#define COMPILED_AB_ROW_BYTES (CONFIG_RV_AME_TRLEN / 8)
#define COMPILED_ACC_ROW_BYTES (COMPILED_ROWS * CONFIG_RV_AME_MLEN / 8)

MatrixTileProfile matrix_tile_profile = {
  .enabled = false,
  .name = "compiled",
  .rows = COMPILED_ROWS,
  .ab_row_bytes = COMPILED_AB_ROW_BYTES,
  .acc_row_bytes = COMPILED_ACC_ROW_BYTES,
};

bool matrix_tile_profile_select(const char *name) {
  if (name == NULL) return false;

  if (strcmp(name, "minimal") == 0) {
    // XiangShan MinimalMatrixConfig: TLEN=64*64*8, TRLEN=64*8, MELEN=32.
    matrix_tile_profile = (MatrixTileProfile) {
      .enabled = true,
      .name = "minimal",
      .rows = 64,
      .ab_row_bytes = 64,
      .acc_row_bytes = 64 * 4,
    };
  } else if (strcmp(name, "default") == 0) {
    // XiangShan DefaultMatrixConfig: TLEN=128*64*8, TRLEN=64*8, MELEN=32.
    matrix_tile_profile = (MatrixTileProfile) {
      .enabled = true,
      .name = "default",
      .rows = 128,
      .ab_row_bytes = 64,
      .acc_row_bytes = 128 * 4,
    };
  } else {
    return false;
  }

  matrix_tile_profile_print();
  return true;
}

void matrix_tile_profile_print(void) {
  printf("[NEMU][MATRIX_PROFILE] profile=%s rows=%lu ab_row_bytes=%lu "
         "acc_row_bytes=%lu ab_total_bytes=%lu acc_total_bytes=%lu "
         "source=xiangshan_tlen_trl_len_melen units={rows=count,bytes=byte}\n",
         matrix_tile_profile.name,
         (unsigned long)matrix_tile_profile.rows,
         (unsigned long)matrix_tile_profile.ab_row_bytes,
         (unsigned long)matrix_tile_profile.acc_row_bytes,
         (unsigned long)(matrix_tile_profile.rows * matrix_tile_profile.ab_row_bytes),
         (unsigned long)(matrix_tile_profile.rows * matrix_tile_profile.acc_row_bytes));
  fflush(stdout);
}

#endif // CONFIG_RV_AME
