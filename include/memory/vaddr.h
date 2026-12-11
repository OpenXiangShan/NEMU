/***************************************************************************************
* Copyright (c) 2014-2021 Zihao Yu, Nanjing University
*
* NEMU is licensed under Mulan PSL v2.
* You can use this software according to the terms and conditions of the Mulan PSL v2.
* You may obtain a copy of Mulan PSL v2 at:
*          http://license.coscl.org.cn/MulanPSL2
*
* THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
* EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
* MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
*
* See the Mulan PSL v2 for more details.
***************************************************************************************/

#ifndef __MEMORY_VADDR_H__
#define __MEMORY_VADDR_H__

#include <common.h>

struct Decode;

#if defined(CONFIG_RV_AME) && defined(CONFIG_AME_MATRIX_PAGE_CHECK)
int vaddr_matrix_mmu_mode(vaddr_t base, int len, int type, int *cause);
int vaddr_matrix_translate_page(vaddr_t va, size_t len, int type,
                                int mmu_mode, paddr_t *paddr);
#endif // CONFIG_RV_AME && CONFIG_AME_MATRIX_PAGE_CHECK

word_t vaddr_ifetch(vaddr_t addr, int len);
word_t vaddr_read(struct Decode *s, vaddr_t addr, int len, int mmu_mode);
void vaddr_read_matrix(struct Decode *s, vaddr_t base, vaddr_t stride,
                        int row, int column, int msew, bool transpose, int mmu_mode,
                        char m_name, int mreg_id);
void vaddr_write(struct Decode *s, vaddr_t addr, int len, word_t data, int mmu_mode);
void vaddr_write_matrix(struct Decode *s, vaddr_t base, vaddr_t stride,
                        int row, int column, int msew, bool transpose, int mmu_mode,
                        char m_name, int mreg_id);

word_t vaddr_read_safe(vaddr_t addr, int len);

#define PAGE_SHIFT        12
#define PAGE_SIZE         (1ul << PAGE_SHIFT)
#define PAGE_MASK         (PAGE_SIZE - 1)

int force_raise_pf(vaddr_t vaddr, int type);
int force_raise_gpf(vaddr_t vaddr, int type);

#endif
