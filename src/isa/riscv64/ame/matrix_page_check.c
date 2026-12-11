// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)

#include <common.h>

#if defined(CONFIG_RV_AME) && defined(CONFIG_AME_MATRIX_PAGE_CHECK)

#include <isa.h>
#include <cpu/cpu.h>
#include <cpu/decode.h>
#include <memory/paddr.h>
#include <memory/vaddr.h>
#include <ame/matrix_page_check.h>
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include <ame/svstore_queue_wrapper.h>
#endif // CONFIG_AME_MEM_ACCESS_CHECK
#include "../instr/ame/mcommon.h"
#include "../instr/ame/mreg.h"
#include "../local-include/intr.h"

#define MATRIX_PAGE_CHECK_MAX_SEGMENTS 512

typedef struct {
  paddr_t paddr;
  size_t len;
  int memory_row;
  size_t row_offset;
} matrix_page_segment_t;

typedef struct {
  vaddr_t page_va;
  paddr_t page_pa;
} matrix_page_translation_t;

typedef struct {
  matrix_page_segment_t segments[MATRIX_PAGE_CHECK_MAX_SEGMENTS];
  matrix_page_translation_t translations[MATRIX_PAGE_CHECK_MAX_SEGMENTS];
  size_t nr_segments;
  size_t nr_translations;
  int mmu_mode;
} matrix_page_check_t;

static bool matrix_page_check_is_page_fault(int cause) {
  return cause == EX_LPF || cause == EX_SPF ||
         cause == EX_LGPF || cause == EX_SGPF;
}

static bool matrix_page_check_is_write(int type) {
  return type == MEM_TYPE_MATRIX_WRITE;
}

static __attribute__((noinline, noreturn)) void matrix_page_check_abort(
    struct Decode *s, vaddr_t va, int cause, int type, char m_name,
    int mreg_id, bool transpose, int memory_row, size_t row_offset,
    int element_width, bool packed_fp4, int memory_rows, size_t row_bytes,
    const matrix_page_check_t *check) {
  const int memory_column = packed_fp4 ? (int)(row_offset * 2)
                                       : (int)(row_offset / element_width);
  const int register_row = transpose ? memory_column : memory_row;
  const int register_column = transpose ? memory_row : memory_column;
  const int element_offset = packed_fp4 ? 0 : (int)(row_offset % element_width);
  const char operation = matrix_page_check_is_write(type) ? 's' : 'l';
  const size_t actual_bytes = (size_t)memory_rows * row_bytes;

  printf("[NEMU][MATRIX_PAGE_CHECK] fault: pc=" FMT_WORD
         " insn=%08x va=" FMT_WORD " cause=%d direction=%s op=m%c%c%s"
         " mreg=%c%d row=%d column=%d mem_row=%d mem_column=%d"
         " byte_offset=%lu element_offset=%d element_width=%d"
         " element=%s actual_bytes=%lu pages=%lu translated=%lu"
         " state=before_update\n",
         s->pc, (uint32_t)s->isa.instr.val, va, cause,
         matrix_page_check_is_write(type) ? "store" : "load",
         operation, m_name, transpose ? "t" : "", m_name, mreg_id,
         register_row, register_column, memory_row, memory_column,
         (unsigned long)row_offset, element_offset, element_width,
         packed_fp4 ? "packed_fp4" : "integer_fp", (unsigned long)actual_bytes,
         (unsigned long)check->nr_segments,
         (unsigned long)check->nr_translations);
  fflush(stdout);
  nemu_state.state = NEMU_ABORT;
  nemu_state.halt_pc = s->pc;
  nemu_state.halt_ret = -1;
  longjmp_context(NEMU_EXEC_END);
}

static __attribute__((noreturn)) void matrix_page_check_raise(
    struct Decode *s, vaddr_t va, int cause, int type, char m_name,
    int mreg_id, bool transpose, int memory_row, size_t row_offset,
    int element_width, bool packed_fp4, int memory_rows, size_t row_bytes,
    const matrix_page_check_t *check) {
  if (matrix_page_check_is_page_fault(cause)) {
    matrix_page_check_abort(s, va, cause, type, m_name, mreg_id, transpose,
                            memory_row, row_offset, element_width, packed_fp4,
                            memory_rows, row_bytes, check);
  }
  longjmp_exception(cause);
}

static bool matrix_page_check_address(vaddr_t base, vaddr_t stride,
                                      int memory_row, size_t row_offset,
                                      vaddr_t *address) {
  uint64_t row = (uint64_t)memory_row;
  uint64_t offset;
  if (row != 0 && (uint64_t)stride > UINT64_MAX / row) {
    return false;
  }
  offset = row * (uint64_t)stride;
  if ((uint64_t)row_offset > UINT64_MAX - offset ||
      offset + (uint64_t)row_offset > UINT64_MAX - (uint64_t)base) {
    return false;
  }
  *address = base + (vaddr_t)(offset + (uint64_t)row_offset);
  return true;
}

static paddr_t matrix_page_check_translate_page(
    struct Decode *s, matrix_page_check_t *check, vaddr_t page_va, size_t len,
    int type, vaddr_t fault_va, char m_name, int mreg_id, bool transpose,
    int memory_row, size_t row_offset, int element_width, bool packed_fp4,
    int memory_rows, size_t row_bytes) {
  for (size_t i = 0; i < check->nr_translations; i++) {
    if (check->translations[i].page_va == page_va) {
      return check->translations[i].page_pa;
    }
  }

  assert(check->nr_translations < MATRIX_PAGE_CHECK_MAX_SEGMENTS);
  paddr_t page_pa;
  int cause = vaddr_matrix_translate_page(page_va, len, type, check->mmu_mode,
                                          &page_pa);
  if (cause != 0) {
    matrix_page_check_raise(s, fault_va, cause, type, m_name, mreg_id,
                            transpose, memory_row, row_offset, element_width,
                            packed_fp4, memory_rows, row_bytes, check);
  }

  matrix_page_translation_t *entry =
      &check->translations[check->nr_translations++];
  entry->page_va = page_va;
  entry->page_pa = page_pa;
  return page_pa;
}

static void matrix_page_check_preflight(
    struct Decode *s, vaddr_t base, vaddr_t stride, int memory_rows,
    size_t row_bytes, int type, char m_name, int mreg_id, bool transpose,
    int element_width, bool packed_fp4, matrix_page_check_t *check) {
  check->nr_segments = 0;
  check->nr_translations = 0;

  int cause = 0;
  check->mmu_mode =
      vaddr_matrix_mmu_mode(base, element_width, type, &cause);
  if (cause != 0) {
    matrix_page_check_raise(s, base, cause, type, m_name, mreg_id, transpose,
                            0, 0, element_width, packed_fp4, memory_rows,
                            row_bytes, check);
  }

  for (int memory_row = 0; memory_row < memory_rows; memory_row++) {
    for (size_t row_offset = 0; row_offset < row_bytes;) {
      vaddr_t va;
      if (!matrix_page_check_address(base, stride, memory_row, row_offset,
                                     &va)) {
        longjmp_exception(EX_II);
      }
      vaddr_t page_va = va & ~(vaddr_t)PAGE_MASK;
      size_t remaining_in_page = PAGE_SIZE - (size_t)(va & PAGE_MASK);
      size_t remaining_in_row = row_bytes - row_offset;
      size_t len = remaining_in_page < remaining_in_row
                     ? remaining_in_page : remaining_in_row;

      paddr_t page_pa = matrix_page_check_translate_page(
          s, check, page_va, len, type, va, m_name, mreg_id, transpose,
          memory_row, row_offset, element_width, packed_fp4, memory_rows,
          row_bytes);
      paddr_t paddr = page_pa | (va & PAGE_MASK);

      int check_cause = 0;
      bool paddr_ok = false;
      PUSH_CONTEXT(&check_cause);
      if (check_cause == 0) {
        paddr_ok = check_paddr(paddr, (int)len, type, type, cpu.mode, va);
        pop_context();
      } else {
        pop_context();
      }
      if (check_cause != 0) {
        matrix_page_check_raise(s, va, check_cause, type, m_name, mreg_id,
                                transpose, memory_row, row_offset,
                                element_width, packed_fp4, memory_rows,
                                row_bytes, check);
      }
      if (!paddr_ok) {
        cpu.trapInfo.tval = va;
        cpu.amo = false;
        longjmp_exception(matrix_page_check_is_write(type) ? EX_SAF : EX_LAF);
      }

      assert(check->nr_segments < MATRIX_PAGE_CHECK_MAX_SEGMENTS);
      matrix_page_segment_t *segment = &check->segments[check->nr_segments++];
      segment->paddr = paddr;
      segment->len = len;
      segment->memory_row = memory_row;
      segment->row_offset = row_offset;
      row_offset += len;
    }
  }
}

static const matrix_page_segment_t *matrix_page_check_find_segment(
    const matrix_page_check_t *check, size_t *cursor, int memory_row,
    size_t row_offset, size_t len) {
  while (*cursor < check->nr_segments) {
    const matrix_page_segment_t *segment = &check->segments[*cursor];
    size_t segment_end = segment->row_offset + segment->len;
    if (segment->memory_row < memory_row ||
        (segment->memory_row == memory_row && segment_end <= row_offset)) {
      (*cursor)++;
      continue;
    }
    if (segment->memory_row == memory_row &&
        segment->row_offset <= row_offset &&
        row_offset + len <= segment_end) {
      return segment;
    }
    return NULL;
  }
  return NULL;
}

#ifdef CONFIG_AME_MEM_ACCESS_CHECK
static void matrix_page_check_validate_store_conflicts(
    struct Decode *s, vaddr_t base, vaddr_t stride,
    const matrix_page_check_t *check) {
  // This path bypasses paddr_read_matrix(), so preserve its conflict check
  // using the translated physical segment ranges.
  for (size_t i = 0; i < check->nr_segments; ++i) {
    const matrix_page_segment_t *segment = &check->segments[i];
    if (!in_pmem(segment->paddr)) continue;
    vaddr_t segment_va = base + (vaddr_t)segment->memory_row * stride +
                         segment->row_offset;
    if (svstore_queue_check_matrix_addr_conflict(
            segment->paddr, 0, 1, (int)segment->len, 0, false, s->pc,
            segment_va)) {
      break;
    }
  }
}
#endif // CONFIG_AME_MEM_ACCESS_CHECK

static void matrix_page_check_execute_read(
    vaddr_t base, vaddr_t stride, int row, int column, int msew, bool transpose,
    int mreg_id, const matrix_page_check_t *check) {
  const int width = 1 << msew;
  const int row_mem = transpose ? column : row;
  const int column_mem = transpose ? row : column;
  size_t cursor = 0;

  for (int r = 0; r < row_mem; r++) {
    for (int c = 0; c < column_mem; c++) {
      size_t row_offset = (size_t)c * width;
      vaddr_t element_va;
      if (!matrix_page_check_address(base, stride, r, row_offset,
                                     &element_va)) {
        longjmp_exception(EX_II);
      }
      word_t value = 0;
      const matrix_page_segment_t *segment =
          matrix_page_check_find_segment(check, &cursor, r, row_offset, width);
      if (segment != NULL) {
        value = paddr_read(segment->paddr + (row_offset - segment->row_offset),
                           width, MEM_TYPE_MATRIX_READ, MEM_TYPE_MATRIX_READ,
                           cpu.mode, element_va);
      } else {
        for (int byte = 0; byte < width; byte++) {
          size_t byte_offset = row_offset + byte;
          segment = matrix_page_check_find_segment(check, &cursor, r,
                                                   byte_offset, 1);
          assert(segment != NULL);
          word_t byte_value =
              paddr_read(segment->paddr + (byte_offset - segment->row_offset), 1,
                         MEM_TYPE_MATRIX_READ, MEM_TYPE_MATRIX_READ, cpu.mode,
                         element_va + byte);
          value |= byte_value << (byte * 8);
        }
      }
      int register_row = transpose ? c : r;
      int register_column = transpose ? r : c;
      set_mreg(mreg_id, register_row, register_column, value, msew);
    }
  }
}

static void matrix_page_check_execute_write(
    vaddr_t base, vaddr_t stride, int row, int column, int msew, bool transpose,
    int mreg_id, const matrix_page_check_t *check) {
  const int width = 1 << msew;
  const int row_mem = transpose ? column : row;
  const int column_mem = transpose ? row : column;
  size_t cursor = 0;

  for (int r = 0; r < row_mem; r++) {
    for (int c = 0; c < column_mem; c++) {
      size_t row_offset = (size_t)c * width;
      vaddr_t element_va;
      if (!matrix_page_check_address(base, stride, r, row_offset,
                                     &element_va)) {
        longjmp_exception(EX_II);
      }
      int register_row = transpose ? c : r;
      int register_column = transpose ? r : c;
      word_t value;
      get_mreg(mreg_id, register_row, register_column, &value, msew, false);
      const matrix_page_segment_t *segment =
          matrix_page_check_find_segment(check, &cursor, r, row_offset, width);
      if (segment != NULL) {
        paddr_write(segment->paddr + (row_offset - segment->row_offset), width,
                    value, cpu.mode, element_va);
      } else {
        for (int byte = 0; byte < width; byte++) {
          size_t byte_offset = row_offset + byte;
          segment = matrix_page_check_find_segment(check, &cursor, r,
                                                   byte_offset, 1);
          assert(segment != NULL);
          paddr_write(segment->paddr + (byte_offset - segment->row_offset), 1,
                      value >> (byte * 8), cpu.mode, element_va + byte);
        }
      }
    }
  }
}

void ame_matrix_page_check_read(struct Decode *s, vaddr_t base, vaddr_t stride,
                                int row, int column, int msew, bool transpose,
                                char m_name, int mreg_id) {
  matrix_page_check_t check;
  matrix_page_check_preflight(s, base, stride, transpose ? column : row,
                              (size_t)(transpose ? row : column) << msew,
                              MEM_TYPE_MATRIX_READ, m_name, mreg_id, transpose,
                              1 << msew, false, &check);
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
  matrix_page_check_validate_store_conflicts(s, base, stride, &check);
#endif // CONFIG_AME_MEM_ACCESS_CHECK
  // The page footprint has passed preflight. Mark the extension state dirty
  // before execution can partially update the destination matrix register.
  mp_set_dirty();
  matrix_page_check_execute_read(base, stride, row, column, msew, transpose,
                                 mreg_id, &check);
}

void ame_matrix_page_check_write(struct Decode *s, vaddr_t base, vaddr_t stride,
                                 int row, int column, int msew, bool transpose,
                                 char m_name, int mreg_id) {
  matrix_page_check_t check;
  matrix_page_check_preflight(s, base, stride, transpose ? column : row,
                              (size_t)(transpose ? row : column) << msew,
                              MEM_TYPE_MATRIX_WRITE, m_name, mreg_id, transpose,
                              1 << msew, false, &check);
  matrix_page_check_execute_write(base, stride, row, column, msew, transpose,
                                  mreg_id, &check);
}

#endif // CONFIG_RV_AME && CONFIG_AME_MATRIX_PAGE_CHECK
