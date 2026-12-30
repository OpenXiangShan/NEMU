// SPDX-License-Identifier: MulanPSL-2.0

#ifndef __AME_MATRIX_PAGE_CHECK_H__
#define __AME_MATRIX_PAGE_CHECK_H__

#include <common.h>

struct Decode;

#ifdef CONFIG_AME_MATRIX_PAGE_CHECK

/*
 * Complete PAGE_CHECK preflight for AME matrix load/store, including
 * ordinary widths, Scale accesses (one byte per scale group), and the packed
 * INT4/UINT4/NVFP4/MXFP4/MXINT4 formats.
 *
 * On success, control returns to the original upstream address-translation
 * and physical-access path; no physical address is returned or cached. The
 * whole accessed footprint has been translated, physically checked, covered
 * by PMEM and proven to map contiguously.
 *
 * Page faults (including permission/A-D and guest-page faults) and mapping
 * discontinuities (including checked address/span overflow) abort with the
 * [NEMU][MATRIX_PAGE_CHECK] diagnostic and NEMU_ABORT before any data
 * transfer. A physical permission or PMEM coverage failure raises the
 * original guest access-fault exception (EX_LAF/EX_SAF); other MMU/guest
 * exceptions propagate unchanged (with the MMU fault address preserved).
 * Invalid matrix geometry retains the pre-existing EX_II.
 */
void ame_matrix_page_check_preflight_read(const struct Decode *s,
                                          vaddr_t base, vaddr_t stride,
                                          int row, int column, int msew,
                                          bool transpose, char m_name,
                                          int mreg_id);
void ame_matrix_page_check_preflight_write(const struct Decode *s,
                                           vaddr_t base, vaddr_t stride,
                                           int row, int column, int msew,
                                           bool transpose, char m_name,
                                           int mreg_id);

#endif /* CONFIG_AME_MATRIX_PAGE_CHECK */

#endif /* __AME_MATRIX_PAGE_CHECK_H__ */
