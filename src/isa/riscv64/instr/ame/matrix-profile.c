/***************************************************************************************
* Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of Sciences
*
* NEMU is licensed under Mulan PSL v2.
***************************************************************************************/

#include <common.h>

#ifdef CONFIG_RV_AME

#include <cpu/cpu.h>
#include <cpu/exec.h>
#include "../local-include/intr.h"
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

bool matrix_profile_check_region(struct Decode *s, const char *op,
                                 const char *role, int mreg_id,
                                 uint64_t rows, uint64_t row_bytes,
                                 uint64_t element_bytes,
                                 const char *matrix_kind) {
  if (!matrix_tile_profile.enabled) return true;

  uint64_t row_limit = matrix_tile_profile.rows;
  uint64_t byte_limit = strcmp(matrix_kind, "acc") == 0
                        ? matrix_tile_profile.acc_row_bytes
                        : matrix_tile_profile.ab_row_bytes;
  if (rows <= row_limit && row_bytes <= byte_limit) return true;

  const char *reason = rows > row_limit ? "row_count" : "row_width";
  uint64_t total_bytes = rows * row_bytes;
  uint64_t total_limit = row_limit * byte_limit;

  printf("[NEMU][MATRIX_CAPACITY] reject: profile=%s pc=" FMT_WORD
         " insn=%08x op=%s role=%s matrix=%s mreg=%d rows=%lu row_bytes=%lu "
         "total_bytes=%lu element_bytes=%lu limit_rows=%lu "
         "limit_row_bytes=%lu limit_total_bytes=%lu reason=%s state=before_update\n",
         matrix_tile_profile.name, s->pc, s->isa.instr.val, op, role,
         matrix_kind, mreg_id, (unsigned long)rows,
         (unsigned long)row_bytes, (unsigned long)total_bytes,
         (unsigned long)element_bytes, (unsigned long)row_limit,
         (unsigned long)byte_limit, (unsigned long)total_limit, reason);
  fflush(stdout);
  nemu_state.state = NEMU_ABORT;
  nemu_state.halt_pc = s->pc;
  nemu_state.halt_ret = -1;
  longjmp_context(NEMU_EXEC_END);
}

#endif // CONFIG_RV_AME
