// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
#ifndef __AME_MATRIX_PAGE_CHECK_H__
#define __AME_MATRIX_PAGE_CHECK_H__

#include <common.h>

struct Decode;

#if defined(CONFIG_RV_AME) && defined(CONFIG_AME_MATRIX_PAGE_CHECK)
void ame_matrix_page_check_read(struct Decode *s, vaddr_t base, vaddr_t stride,
                                int row, int column, int msew, bool transpose,
                                char m_name, int mreg_id);
void ame_matrix_page_check_write(struct Decode *s, vaddr_t base, vaddr_t stride,
                                 int row, int column, int msew, bool transpose,
                                 char m_name, int mreg_id);
#endif // CONFIG_RV_AME && CONFIG_AME_MATRIX_PAGE_CHECK

#endif // __AME_MATRIX_PAGE_CHECK_H__
