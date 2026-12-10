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
#include <cpu/cpu.h>
#include <cpu/decode.h>
#include <ame/mstore.h>
#include <memory/paddr.h>
#include <memory/vaddr.h>
#include "ame/raw-fp4.h"
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include <ame/svstore_queue_wrapper.h>
#endif // CONFIG_AME_MEM_ACCESS_CHECK
#include "../instr/ame/mreg.h"
#include "../local-include/intr.h"

#if defined(CONFIG_RV_AME)

static bool translate_byte(vaddr_t address, int type, paddr_t *paddr) {
  if (isa_mmu_check(address, 1, type) == MMU_DIRECT) {
    *paddr = address;
    return true;
  }
  paddr_t page_base = isa_mmu_translate(address, 1, type);
  if ((page_base & PAGE_MASK) != MEM_RET_OK) return false;
  *paddr = page_base | (address & PAGE_MASK);
  return true;
}

static void raw_fp4_transfer_byte(uint8_t *memory, int row, int first_column, int columns,
                           bool transpose, bool store, int mreg_id) {
  uint8_t packed = *memory;
  for (int column = first_column; column < first_column + 2 && column < columns; ++column) {
    int r = raw_fp4_register_row(row, column, transpose);
    int k = raw_fp4_register_column(row, column, transpose);
    if (store) {
      packed = raw_fp4_set_nibble(packed, column, get_mreg_nibble(mreg_id, r, k));
    } else {
      set_mreg_nibble(mreg_id, r, k, raw_fp4_get_nibble(packed, column));
    }
  }
  if (store) *memory = packed;
}

void raw_fp4_transfer_matrix(uint8_t *base, uint64_t stride, int rows, int columns,
                             bool transpose, bool store, int reg) {
  int memory_rows = raw_fp4_memory_rows(rows, columns, transpose);
  int memory_columns = raw_fp4_memory_columns(rows, columns, transpose);
  for (int r = 0; r < memory_rows; ++r) {
    for (int c = 0; c < memory_columns; c += 2) {
      raw_fp4_transfer_byte(base + r * stride + c / 2, r, c, memory_columns,
                            transpose, store, reg);
    }
  }
}

static bool issue_packed_matrix(struct Decode *s, vaddr_t base, vaddr_t stride, int row,
                                int column, bool transpose, bool store, char m_name, int mreg_id) {
  // Issue one event with its original element dimensions. SHARE_REF transfers
  // the data when the corresponding AMU completion arrives.
  paddr_t pbase;
  save_globals(s);
  int type = store ? MEM_TYPE_MATRIX_WRITE : MEM_TYPE_MATRIX_READ;
  if (!translate_byte(base, type, &pbase)) return false;
  if (store) {
    paddr_write_matrix(pbase, stride, row, column, MSEW_FP4, transpose, cpu.mode, base, m_name, mreg_id);
  } else {
    paddr_read_matrix(pbase, stride, row, column, MSEW_FP4, transpose, cpu.mode, base, m_name, mreg_id);
  }
#ifdef CONFIG_QUERY_REF
  cpu.query_mem_event.pc = cpu.debug.current_pc;
  cpu.query_mem_event.mem_access = true;
  cpu.query_mem_event.mem_access_is_load = !store;
  cpu.query_mem_event.mem_access_vaddr = base;
#endif
  return true;
}

bool raw_fp4_matrix_access(struct Decode *s, vaddr_t base, vaddr_t stride, int row,
                           int column, bool transpose, bool store, char m_name, int mreg_id) {
  if (ISDEF(CONFIG_SHARE) || ISDEF(CONFIG_DIFFTEST_AMU_CTRL) ||
      ISDEF(CONFIG_DIFFTEST_STORE_COMMIT) || ISDEF(CONFIG_STORE_LOG)) {
    return issue_packed_matrix(s, base, stride, row, column, transpose, store, m_name, mreg_id);
  }

  if (mreg_id < 0 || mreg_id >= 4 || row < 0 || column < 0) {
    longjmp_exception(EX_II);
  }
  if (row > ROWNUM || column > TRENUM8 * 2) {
    longjmp_exception(EX_II);
  }

  int memory_rows = raw_fp4_memory_rows(row, column, transpose);
  int memory_columns = raw_fp4_memory_columns(row, column, transpose);
  size_t row_bytes = raw_fp4_packed_bytes((size_t)memory_columns);
  size_t tile_bytes = (size_t)row * raw_fp4_packed_bytes((size_t)column);
  size_t transfer_bytes = (size_t)memory_rows * row_bytes;

  if (tile_bytes > RAW_FP4_TILE_BYTES || transfer_bytes > RAW_FP4_TILE_BYTES) {
    longjmp_exception(EX_II);
  }

  int type = store ? MEM_TYPE_MATRIX_WRITE : MEM_TYPE_MATRIX_READ;
  vaddr_t effective_base = get_effective_address(base, type);
  if (matrix_page_check_enabled) {
    printf("[NEMU][MATRIX_FP4] direction=%s logical_rows=%d logical_columns=%d "
           "transpose=%d packed_row_bytes=%lu actual_bytes=%lu\n",
           store ? "store" : "load", row, column, transpose,
           (unsigned long)row_bytes, (unsigned long)transfer_bytes);
    fflush(stdout);
  }

  matrix_page_check_t check;
  if (!matrix_page_check_preflight(s, effective_base, stride, memory_rows,
                                   row_bytes, type, m_name, mreg_id, transpose,
                                   1, true, &check)) {
    return false;
  }

#ifdef CONFIG_AME_MEM_ACCESS_CHECK
  if (!store) {
    for (size_t i = 0; i < check.nr_segments; ++i) {
      const matrix_page_segment_t *segment = &check.segments[i];
      for (size_t byte = 0; byte < segment->len; ++byte) {
        size_t row_offset = segment->row_offset + byte;
        vaddr_t vaddr = effective_base + (vaddr_t)segment->memory_row * stride + row_offset;
        if (svstore_queue_check_matrix_addr_conflict(
                segment->paddr + byte, 0, 1, 1, 0, false, s->pc, vaddr)) {
          break;
        }
      }
    }
  }
#endif

  for (size_t i = 0; i < check.nr_segments; ++i) {
    const matrix_page_segment_t *segment = &check.segments[i];
    for (size_t byte = 0; byte < segment->len; ++byte) {
      size_t row_offset = segment->row_offset + byte;
      int memory_column = (int)(row_offset << 1);
      paddr_t paddr = segment->paddr + byte;
      vaddr_t vaddr = effective_base +
                      (vaddr_t)segment->memory_row * stride + row_offset;
      uint8_t packed;

      if (store) {
        int columns_remaining = memory_columns - memory_column;
        packed = 0;
        if (columns_remaining < 2) {
          packed = in_pmem(paddr)
                     ? *guest_to_host(paddr)
                     : (uint8_t)paddr_read(paddr, 1, MEM_TYPE_MATRIX_WRITE,
                                           MEM_TYPE_MATRIX_WRITE, cpu.mode,
                                           vaddr);
        }
        raw_fp4_transfer_byte(&packed, segment->memory_row, memory_column,
                              memory_columns, transpose, true, mreg_id);
        paddr_write(paddr, 1, packed, cpu.mode, vaddr);
      } else {
        packed = paddr_read(paddr, 1, MEM_TYPE_MATRIX_READ,
                            MEM_TYPE_MATRIX_READ, cpu.mode, vaddr);
        raw_fp4_transfer_byte(&packed, segment->memory_row, memory_column,
                              memory_columns, transpose, false, mreg_id);
      }
    }
  }
  return true;
}

#endif // CONFIG_RV_AME
