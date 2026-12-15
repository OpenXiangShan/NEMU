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

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>

// Keep reusable scratch space so exception longjmps cannot leak per-access
// allocations. Pending REF records copy their segments before this is reused.
static matrix_page_segment_t *matrix_page_check_segments;
static matrix_page_translation_t *matrix_page_check_translations;
static size_t matrix_page_check_capacity;

static size_t matrix_page_check_required_capacity(int memory_rows,
                                                 size_t row_bytes) {
  if (memory_rows < 0 ||
      (memory_rows != 0 && row_bytes > SIZE_MAX / (size_t)memory_rows)) {
    longjmp_exception(EX_II);
  }

  size_t capacity = 1;
  if (memory_rows > 0 && row_bytes > 0) {
    const size_t pages_per_row = row_bytes / PAGE_SIZE + 1 +
                                 (row_bytes % PAGE_SIZE != 0);
    if ((size_t)memory_rows > SIZE_MAX / pages_per_row) {
      longjmp_exception(EX_II);
    }
    capacity = (size_t)memory_rows * pages_per_row;
  }
  return capacity;
}

static void matrix_page_check_reserve(matrix_page_check_t *check,
                                      size_t required) {
  if (required > matrix_page_check_capacity) {
    size_t capacity = matrix_page_check_capacity == 0 ? 16 :
                      matrix_page_check_capacity;
    while (capacity < required) {
      if (capacity > SIZE_MAX / 2) {
        capacity = required;
        break;
      }
      capacity *= 2;
    }
    Assert(capacity <= SIZE_MAX / sizeof(*matrix_page_check_segments),
           "matrix page-check segment capacity overflow");
    Assert(capacity <= SIZE_MAX / sizeof(*matrix_page_check_translations),
           "matrix page-check translation capacity overflow");

    matrix_page_segment_t *segments =
        malloc(capacity * sizeof(*matrix_page_check_segments));
    matrix_page_translation_t *translations =
        malloc(capacity * sizeof(*matrix_page_check_translations));
    if (segments == NULL || translations == NULL) {
      free(segments);
      free(translations);
      fprintf(stderr, "cannot allocate matrix page-check scratch space\n");
      abort();
    }

    free(matrix_page_check_segments);
    free(matrix_page_check_translations);
    matrix_page_check_segments = segments;
    matrix_page_check_translations = translations;
    matrix_page_check_capacity = capacity;
  }

  check->segments = matrix_page_check_segments;
  check->translations = matrix_page_check_translations;
}

static bool matrix_page_check_pmem_range(paddr_t paddr, size_t len) {
  if (len == 0 || (uint64_t)(len - 1) > UINT64_MAX - (uint64_t)paddr) {
    return false;
  }
  paddr_t last = paddr + (paddr_t)len - 1;
  return in_pmem(paddr) && in_pmem(last);
}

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
    int element_width, int memory_rows, size_t row_bytes,
    const matrix_page_check_t *check) {
  const int memory_column = (int)(row_offset / element_width);
  const int register_row = transpose ? memory_column : memory_row;
  const int register_column = transpose ? memory_row : memory_column;
  const int element_offset = (int)(row_offset % element_width);
  const char operation = matrix_page_check_is_write(type) ? 's' : 'l';
  const size_t actual_bytes = (size_t)memory_rows * row_bytes;
  const size_t page_offset = (size_t)(va & PAGE_MASK);

  printf("[NEMU][MATRIX_PAGE_CHECK] fault: pc=" FMT_WORD
         " insn=%08x va=" FMT_WORD " cause=%d direction=%s op=m%c%c%s"
         " mreg=%c%d row=%d column=%d mem_row=%d mem_column=%d"
         " byte_offset=%lu element_offset=%d element_width=%d"
         " actual_bytes=%lu physical_segments=%lu translated_pages=%lu"
         " page_offset=%#lx"
         " state=before_update\n",
         s->pc, (uint32_t)s->isa.instr.val, va, cause,
         matrix_page_check_is_write(type) ? "store" : "load",
         operation, m_name, transpose ? "t" : "", m_name, mreg_id,
         register_row, register_column, memory_row, memory_column,
         (unsigned long)row_offset, element_offset, element_width,
         (unsigned long)actual_bytes, (unsigned long)check->nr_segments,
         (unsigned long)check->nr_translations, (unsigned long)page_offset);
  fflush(stdout);
  nemu_state.state = NEMU_ABORT;
  nemu_state.halt_pc = s->pc;
  nemu_state.halt_ret = -1;
  longjmp_context(NEMU_EXEC_END);
}

static __attribute__((noreturn)) void matrix_page_check_raise(
    struct Decode *s, vaddr_t va, int cause, int type, char m_name,
    int mreg_id, bool transpose, int memory_row, size_t row_offset,
    int element_width, int memory_rows, size_t row_bytes,
    const matrix_page_check_t *check) {
  if (matrix_page_check_is_page_fault(cause)) {
    matrix_page_check_abort(s, va, cause, type, m_name, mreg_id, transpose,
                            memory_row, row_offset, element_width, memory_rows,
                            row_bytes, check);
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
    struct Decode *s, matrix_page_check_t *check, vaddr_t va, size_t len,
    int type, char m_name, int mreg_id, bool transpose,
    int memory_row, size_t row_offset, int element_width, int memory_rows,
    size_t row_bytes) {
  const vaddr_t page_va = va & ~(vaddr_t)PAGE_MASK;
  for (size_t i = 0; i < check->nr_translations; i++) {
    if (check->translations[i].page_va == page_va) {
      return check->translations[i].page_pa;
    }
  }

  assert(check->nr_translations < matrix_page_check_capacity);
  paddr_t page_pa;
  int cause = vaddr_matrix_translate_page(va, len, type, check->mmu_mode,
                                          &page_pa);
  if (cause != 0) {
    matrix_page_check_raise(s, va, cause, type, m_name, mreg_id,
                            transpose, memory_row, row_offset, element_width,
                            memory_rows, row_bytes, check);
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
    int element_width, matrix_page_check_t *check) {
  check->nr_segments = 0;
  check->nr_translations = 0;
  check->base_paddr = 0;
  matrix_page_check_reserve(
      check, matrix_page_check_required_capacity(memory_rows, row_bytes));

  int cause = 0;
  check->mmu_mode =
      vaddr_matrix_mmu_mode(base, element_width, type, &cause);
  if (cause != 0) {
    matrix_page_check_raise(s, base, cause, type, m_name, mreg_id, transpose,
                            0, 0, element_width, memory_rows, row_bytes,
                            check);
  }

  for (int memory_row = 0; memory_row < memory_rows; memory_row++) {
    for (size_t row_offset = 0; row_offset < row_bytes;) {
      vaddr_t va;
      if (!matrix_page_check_address(base, stride, memory_row, row_offset,
                                     &va)) {
        longjmp_exception(EX_II);
      }
      size_t remaining_in_page = PAGE_SIZE - (size_t)(va & PAGE_MASK);
      size_t remaining_in_row = row_bytes - row_offset;
      size_t len = remaining_in_page < remaining_in_row
                     ? remaining_in_page : remaining_in_row;

      paddr_t page_pa = matrix_page_check_translate_page(
          s, check, va, len, type, m_name, mreg_id, transpose, memory_row,
          row_offset, element_width, memory_rows, row_bytes);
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
                                element_width, memory_rows, row_bytes, check);
      }
      if (!paddr_ok) {
        cpu.trapInfo.tval = va;
        cpu.amo = false;
        longjmp_exception(matrix_page_check_is_write(type) ? EX_SAF : EX_LAF);
      }

      if (!matrix_page_check_pmem_range(paddr, len)) {
        cpu.trapInfo.tval = va;
        cpu.amo = false;
        longjmp_exception(matrix_page_check_is_write(type) ? EX_SAF : EX_LAF);
      }

      assert(check->nr_segments < matrix_page_check_capacity);
      matrix_page_segment_t *segment =
          &check->segments[check->nr_segments++];
      segment->paddr = paddr;
      segment->len = len;
      segment->memory_row = memory_row;
      segment->row_offset = row_offset;
      row_offset += len;
    }
  }

  if (check->nr_segments != 0) {
    check->base_paddr = check->segments[0].paddr;
    return;
  }

  // Preserve the upstream empty-matrix behavior: the base page is translated
  // and permission-checked even though no data bytes are transferred.
  paddr_t page_pa = matrix_page_check_translate_page(
      s, check, base, 1, type, m_name, mreg_id, transpose, 0, 0,
      element_width, memory_rows, row_bytes);
  check->base_paddr = page_pa | (base & PAGE_MASK);
  if (!in_pmem(check->base_paddr)) {
    cpu.trapInfo.tval = base;
    cpu.amo = false;
    longjmp_exception(matrix_page_check_is_write(type) ? EX_SAF : EX_LAF);
  }

  int check_cause = 0;
  bool paddr_ok = false;
  PUSH_CONTEXT(&check_cause);
  if (check_cause == 0) {
    paddr_ok = check_paddr(check->base_paddr, element_width, type, type,
                           cpu.mode, base);
    pop_context();
  } else {
    pop_context();
  }
  if (check_cause != 0) {
    matrix_page_check_raise(s, base, check_cause, type, m_name, mreg_id,
                            transpose, 0, 0, element_width, memory_rows,
                            row_bytes, check);
  }
  if (!paddr_ok) {
    cpu.trapInfo.tval = base;
    cpu.amo = false;
    longjmp_exception(matrix_page_check_is_write(type) ? EX_SAF : EX_LAF);
  }
}

#ifdef CONFIG_AME_MEM_ACCESS_CHECK
static void matrix_page_check_validate_store_conflicts(
    struct Decode *s, vaddr_t base, vaddr_t stride,
    const matrix_page_check_t *check) {
  for (size_t i = 0; i < check->nr_segments; ++i) {
    const matrix_page_segment_t *segment = &check->segments[i];
    vaddr_t segment_va;
    if (!matrix_page_check_address(base, stride, segment->memory_row,
                                   segment->row_offset, &segment_va)) {
      longjmp_exception(EX_II);
    }
    Assert(segment->len <= INT_MAX, "matrix page-check segment is too large");
    if (svstore_queue_check_matrix_addr_conflict(
            segment->paddr, 0, 1, (int)segment->len, 0, false, s->pc,
            segment_va)) {
      break;
    }
  }
}
#endif // CONFIG_AME_MEM_ACCESS_CHECK

static size_t matrix_page_check_row_bytes(int columns, int msew) {
  if (columns < 0 || msew < 0 ||
      msew >= (int)(sizeof(int) * CHAR_BIT - 1)) {
    longjmp_exception(EX_II);
  }
  const size_t width = (size_t)1 << msew;
  if ((size_t)columns > SIZE_MAX / width) {
    longjmp_exception(EX_II);
  }
  return (size_t)columns * width;
}

void ame_matrix_page_check_preflight_read(
    struct Decode *s, vaddr_t base, vaddr_t stride, int row, int column,
    int msew, bool transpose, char m_name, int mreg_id,
    matrix_page_check_t *check) {
  const int memory_rows = transpose ? column : row;
  const int memory_columns = transpose ? row : column;
  const size_t row_bytes = matrix_page_check_row_bytes(memory_columns, msew);
  const int element_width = 1 << msew;
  matrix_page_check_preflight(
      s, base, stride, memory_rows, row_bytes, MEM_TYPE_MATRIX_READ, m_name,
      mreg_id, transpose, element_width, check);
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
  matrix_page_check_validate_store_conflicts(s, base, stride, check);
#endif // CONFIG_AME_MEM_ACCESS_CHECK
}

void ame_matrix_page_check_preflight_write(
    struct Decode *s, vaddr_t base, vaddr_t stride, int row, int column,
    int msew, bool transpose, char m_name, int mreg_id,
    matrix_page_check_t *check) {
  const int memory_rows = transpose ? column : row;
  const int memory_columns = transpose ? row : column;
  const size_t row_bytes = matrix_page_check_row_bytes(memory_columns, msew);
  const int element_width = 1 << msew;
  matrix_page_check_preflight(
      s, base, stride, memory_rows, row_bytes, MEM_TYPE_MATRIX_WRITE, m_name,
      mreg_id, transpose, element_width, check);
}

static const matrix_page_segment_t *matrix_page_check_find_segment(
    const matrix_page_segment_t *segments, size_t nr_segments, size_t *cursor,
    int memory_row, size_t row_offset, int width) {
  while (*cursor < nr_segments) {
    const matrix_page_segment_t *segment = &segments[*cursor];
    if (memory_row < segment->memory_row) {
      return NULL;
    }
    if (memory_row > segment->memory_row ||
        row_offset >= segment->row_offset + segment->len) {
      (*cursor)++;
      continue;
    }
    if (row_offset < segment->row_offset) {
      return NULL;
    }
    if (row_offset + (size_t)width <= segment->row_offset + segment->len) {
      return segment;
    }
    break;
  }
  return NULL;
}

void ame_matrix_page_check_execute_read(
    int row, int column, int msew, bool transpose, int mreg_id,
    const matrix_page_segment_t *segments, size_t nr_segments) {
  const int width = 1 << msew;
  const int row_mem = transpose ? column : row;
  const int column_mem = transpose ? row : column;
  size_t cursor = 0;

  for (int r = 0; r < row_mem; r++) {
    for (int c = 0; c < column_mem; c++) {
      size_t row_offset = (size_t)c * width;
      word_t value = 0;
      const matrix_page_segment_t *segment =
          matrix_page_check_find_segment(segments, nr_segments, &cursor, r,
                                         row_offset, width);
      if (segment != NULL) {
        value = paddr_read_matrix_segment(
            segment->paddr + (row_offset - segment->row_offset), width);
      } else {
        for (int byte = 0; byte < width; byte++) {
          size_t byte_offset = row_offset + byte;
          segment = matrix_page_check_find_segment(
              segments, nr_segments, &cursor, r, byte_offset, 1);
          assert(segment != NULL);
          word_t byte_value = paddr_read_matrix_segment(
              segment->paddr + (byte_offset - segment->row_offset), 1);
          value |= byte_value << (byte * 8);
        }
      }
      int register_row = transpose ? c : r;
      int register_column = transpose ? r : c;
      set_mreg(mreg_id, register_row, register_column, value, msew);
    }
  }
}

void ame_matrix_page_check_execute_write(
    int row, int column, int msew, bool transpose, int mreg_id,
    const matrix_page_segment_t *segments, size_t nr_segments) {
  const int width = 1 << msew;
  const int row_mem = transpose ? column : row;
  const int column_mem = transpose ? row : column;
  size_t cursor = 0;

  pmem_record_matrix_store_segments(segments, nr_segments);
  for (int r = 0; r < row_mem; r++) {
    for (int c = 0; c < column_mem; c++) {
      size_t row_offset = (size_t)c * width;
      int register_row = transpose ? c : r;
      int register_column = transpose ? r : c;
      word_t value;
      get_mreg(mreg_id, register_row, register_column, &value, msew, false);
      const matrix_page_segment_t *segment =
          matrix_page_check_find_segment(segments, nr_segments, &cursor, r,
                                         row_offset, width);
      if (segment != NULL) {
        paddr_write_matrix_segment(
            segment->paddr + (row_offset - segment->row_offset), width, value);
      } else {
        for (int byte = 0; byte < width; byte++) {
          size_t byte_offset = row_offset + byte;
          segment = matrix_page_check_find_segment(
              segments, nr_segments, &cursor, r, byte_offset, 1);
          assert(segment != NULL);
          paddr_write_matrix_segment(
              segment->paddr + (byte_offset - segment->row_offset), 1,
              value >> (byte * 8));
        }
      }
    }
  }
}

#if defined(CONFIG_SHARE_REF) && defined(CONFIG_DIFFTEST_AMU_CTRL)
typedef struct matrix_page_record {
  struct matrix_page_record *next;
  size_t nr_segments;
  matrix_page_segment_t segments[];
} matrix_page_record_t;

static matrix_page_record_t *page_record_head;
static matrix_page_record_t *page_record_tail;
static size_t page_record_count;
static size_t page_record_segment_count;

void ame_matrix_page_check_pending_reset(void) {
  while (page_record_head != NULL) {
    matrix_page_record_t *record = page_record_head;
    page_record_head = record->next;
    free(record);
  }
  page_record_tail = NULL;
  page_record_count = 0;
  page_record_segment_count = 0;
}

void ame_matrix_page_check_pending_enqueue(const matrix_page_check_t *check) {
  size_t bytes = sizeof(matrix_page_record_t) +
                 check->nr_segments * sizeof(matrix_page_segment_t);
  matrix_page_record_t *record = calloc(1, bytes);
  assert(record != NULL);
  record->nr_segments = check->nr_segments;
  memcpy(record->segments, check->segments,
         check->nr_segments * sizeof(matrix_page_segment_t));

  if (page_record_tail == NULL) {
    page_record_head = record;
  } else {
    page_record_tail->next = record;
  }
  page_record_tail = record;
  page_record_count++;
  page_record_segment_count += check->nr_segments;
}

bool ame_matrix_page_check_pending_front(
    const matrix_page_segment_t **segments, size_t *nr_segments) {
  if (page_record_head == NULL) {
    *segments = NULL;
    *nr_segments = 0;
    return false;
  }
  *segments = page_record_head->segments;
  *nr_segments = page_record_head->nr_segments;
  return true;
}

void ame_matrix_page_check_pending_pop(void) {
  assert(page_record_head != NULL);
  matrix_page_record_t *record = page_record_head;
  page_record_head = record->next;
  if (page_record_head == NULL) {
    page_record_tail = NULL;
  }
  assert(page_record_count != 0);
  assert(page_record_segment_count >= record->nr_segments);
  page_record_count--;
  page_record_segment_count -= record->nr_segments;
  free(record);
}

size_t ame_matrix_page_check_pending_state_size(void) {
  size_t size = sizeof(size_t);
  for (matrix_page_record_t *record = page_record_head; record != NULL;
       record = record->next) {
    size += sizeof(size_t) +
            record->nr_segments * sizeof(matrix_page_segment_t);
  }
  return size;
}

size_t ame_matrix_page_check_pending_state_save(void *state) {
  uint8_t *cursor = state;
  memcpy(cursor, &page_record_count, sizeof(page_record_count));
  cursor += sizeof(page_record_count);
  for (matrix_page_record_t *record = page_record_head; record != NULL;
       record = record->next) {
    memcpy(cursor, &record->nr_segments, sizeof(record->nr_segments));
    cursor += sizeof(record->nr_segments);
    size_t bytes = record->nr_segments * sizeof(matrix_page_segment_t);
    memcpy(cursor, record->segments, bytes);
    cursor += bytes;
  }
  return (size_t)(cursor - (uint8_t *)state);
}

void ame_matrix_page_check_pending_state_restore(
    const void *state, size_t state_size) {
  ame_matrix_page_check_pending_reset();
  const uint8_t *cursor = state;
  const uint8_t *end = (const uint8_t *)state + state_size;
  assert((size_t)(end - cursor) >= sizeof(size_t));
  size_t count;
  memcpy(&count, cursor, sizeof(count));
  cursor += sizeof(count);

  for (size_t i = 0; i < count; i++) {
    assert((size_t)(end - cursor) >= sizeof(size_t));
    size_t nr_segments;
    memcpy(&nr_segments, cursor, sizeof(nr_segments));
    cursor += sizeof(nr_segments);
    size_t bytes = nr_segments * sizeof(matrix_page_segment_t);
    assert((size_t)(end - cursor) >= bytes);
    size_t record_bytes = sizeof(matrix_page_record_t) + bytes;
    matrix_page_record_t *record = calloc(1, record_bytes);
    assert(record != NULL);
    record->nr_segments = nr_segments;
    memcpy(record->segments, cursor, bytes);
    cursor += bytes;

    if (page_record_tail == NULL) {
      page_record_head = record;
    } else {
      page_record_tail->next = record;
    }
    page_record_tail = record;
    page_record_count++;
    page_record_segment_count += nr_segments;
  }
  assert(cursor == end);
}
#endif // CONFIG_SHARE_REF && CONFIG_DIFFTEST_AMU_CTRL

#endif // CONFIG_RV_AME && CONFIG_AME_MATRIX_PAGE_CHECK
