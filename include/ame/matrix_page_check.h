// SPDX-License-Identifier: MulanPSL-2.0

#ifndef __AME_MATRIX_PAGE_CHECK_H__
#define __AME_MATRIX_PAGE_CHECK_H__

#include <common.h>

struct Decode;

#ifdef CONFIG_AME_MATRIX_PAGE_CHECK

/*
 * Complete PAGE_CHECK preflight for ordinary AME matrix load/store.
 *
 * On success the returned value is the byte physical address corresponding
 * to `base`, after the whole accessed footprint has been translated,
 * physically checked, covered by PMEM and proven to map contiguously.
 *
 * Page faults (including permission/A-D and guest-page faults) abort with
 * the [NEMU][MATRIX_PAGE_CHECK] diagnostic and NEMU_ABORT before any data
 * transfer. A physical permission or PMEM coverage failure raises the
 * original guest access-fault exception (EX_LAF/EX_SAF); other exceptions
 * propagate unchanged (with the MMU fault address preserved).
 */
paddr_t ame_matrix_page_check_preflight_read(const struct Decode *s,
                                             vaddr_t base, vaddr_t stride,
                                             int row, int column, int msew,
                                             bool transpose, char m_name,
                                             int mreg_id);
paddr_t ame_matrix_page_check_preflight_write(const struct Decode *s,
                                              vaddr_t base, vaddr_t stride,
                                              int row, int column, int msew,
                                              bool transpose, char m_name,
                                              int mreg_id);

#endif /* CONFIG_AME_MATRIX_PAGE_CHECK */

#endif /* __AME_MATRIX_PAGE_CHECK_H__ */
