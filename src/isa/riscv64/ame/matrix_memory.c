/***************************************************************************************
* Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of Sciences
*
* NEMU is licensed under Mulan PSL v2.
* You can use this software according to the terms and conditions of the Mulan PSL v2.
* You may obtain a copy of the license at:
*          http://license.coscl.org.cn/MulanPSL2
*
* THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
* EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
* MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
*
* See the Mulan PSL v2 for more details.
***************************************************************************************/

#include <isa.h>
#include <ame/event.h>
#include <ame/matrix-memory.h>
#include <memory/host.h>
#include "../instr/ame/mreg.h"

#if defined(CONFIG_RV_AME)

static void transfer_packed_byte(uint8_t *memory, int memory_row, int first_column,
                                 int columns, bool transpose, bool store, int mreg_id) {
  uint8_t packed = *memory;
  for (int column = first_column; column < first_column + 2 && column < columns; ++column) {
    int r = transpose ? column : memory_row;
    int k = transpose ? memory_row : column;
    if (store) {
      packed = set_packed_nibble(packed, column, get_mreg_nibble(mreg_id, r, k));
    } else {
      set_mreg_nibble(mreg_id, r, k, get_packed_nibble(packed, column));
    }
  }
  if (store) *memory = packed;
}

static void packed_transfer_matrix(uint8_t *base, uint64_t stride, int rows, int columns,
                                   bool transpose, bool store, int reg) {
  int memory_rows = transpose ? columns : rows;
  int memory_columns = transpose ? rows : columns;
  for (int r = 0; r < memory_rows; ++r) {
    for (int c = 0; c < memory_columns; c += 2) {
      transfer_packed_byte(base + r * stride + c / 2, r, c, memory_columns, transpose, store, reg);
    }
  }
}

static void transfer_scale_byte(uint8_t *memory, int r, int c, bool transpose,
                                bool store, int reg) {
  uint8_t *scale = &cpu.mscale[reg][transpose ? c : r][transpose ? r : c];
  if (store) *memory = *scale;
  else *scale = *memory;
}

static void scale_transfer_matrix(uint8_t *base, uint64_t stride, int rows, int groups,
                                  bool transpose, bool store, int reg) {
  for (int r = 0; r < (transpose ? groups : rows); ++r)
    for (int c = 0; c < (transpose ? rows : groups); ++c)
      transfer_scale_byte(base + r * stride + c, r, c, transpose, store, reg);
}

void ame_transfer_matrix(uint8_t *base, uint64_t stride, int rows, int columns,
                         int msew, bool transpose, bool store, char kind, int reg) {
  switch (msew) {
    case MSEW_SCALE:
      scale_transfer_matrix(base, stride, rows, columns, transpose, store, reg);
      break;
    case MSEW_PACKED4:
      packed_transfer_matrix(base, stride, rows, columns, transpose, store, reg);
      break;
    default:
      if (store) host_write_matrix(base, stride, rows, columns, msew, transpose, kind, reg);
      else host_read_matrix(base, stride, rows, columns, msew, transpose, kind, reg);
      break;
  }
}

#endif // CONFIG_RV_AME
