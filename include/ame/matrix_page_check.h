// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
#ifndef __AME_MATRIX_PAGE_CHECK_H__
#define __AME_MATRIX_PAGE_CHECK_H__

#include <common.h>

struct Decode;

#if defined(CONFIG_RV_AME) && defined(CONFIG_AME_MATRIX_PAGE_CHECK)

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
  matrix_page_segment_t *segments;
  matrix_page_translation_t *translations;
  size_t nr_segments;
  size_t nr_translations;
  int mmu_mode;
  paddr_t base_paddr;
} matrix_page_check_t;

#ifdef __cplusplus
extern "C" {
#endif

void ame_matrix_page_check_preflight_read(
    struct Decode *s, vaddr_t base, vaddr_t stride, int row, int column,
    int msew, bool transpose, char m_name, int mreg_id,
    matrix_page_check_t *check);
void ame_matrix_page_check_preflight_write(
    struct Decode *s, vaddr_t base, vaddr_t stride, int row, int column,
    int msew, bool transpose, char m_name, int mreg_id,
    matrix_page_check_t *check);
void ame_matrix_page_check_execute_read(
    int row, int column, int msew, bool transpose, int mreg_id,
    const matrix_page_segment_t *segments, size_t nr_segments);
void ame_matrix_page_check_execute_write(
    int row, int column, int msew, bool transpose, int mreg_id,
    const matrix_page_segment_t *segments, size_t nr_segments);

#if defined(CONFIG_SHARE_REF) && defined(CONFIG_DIFFTEST_AMU_CTRL)
void ame_matrix_page_check_pending_enqueue(const matrix_page_check_t *check);
bool ame_matrix_page_check_pending_front(
    const matrix_page_segment_t **segments, size_t *nr_segments);
void ame_matrix_page_check_pending_pop(void);
void ame_matrix_page_check_pending_reset(void);
size_t ame_matrix_page_check_pending_state_size(void);
size_t ame_matrix_page_check_pending_state_save(void *state);
void ame_matrix_page_check_pending_state_restore(
    const void *state, size_t state_size);
#endif // CONFIG_SHARE_REF && CONFIG_DIFFTEST_AMU_CTRL

void pmem_record_matrix_store_segments(
    const matrix_page_segment_t *segments, size_t nr_segments);

#ifdef __cplusplus
}
#endif

#endif // CONFIG_RV_AME && CONFIG_AME_MATRIX_PAGE_CHECK

#endif // __AME_MATRIX_PAGE_CHECK_H__
