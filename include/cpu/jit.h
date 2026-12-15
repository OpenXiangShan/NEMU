/***************************************************************************************
* Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of Sciences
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

#ifndef __CPU_JIT_H__
#define __CPU_JIT_H__

/* Public boundary between NEMU trunk (cpu-exec, difftest ref, fence/priv/tlb)
 * and the self-contained x86-64 JIT engine under src/engine/jit/. */
#include <common.h>

#ifdef CONFIG_RISCV_JIT
void jit_init(void);
void jit_set_enabled(bool enabled);
void jit_get_stats(uint64_t dest[3]);
void jit_flush_all(void);         /* Full flush of JIT-TLB, code cache, and trackers. */
void jit_flush_code(void);        /* FENCE.I: verify code snapshots, flush if modified. */
void jit_on_tlb_flush(vaddr_t vaddr); /* SFENCE.VMA: selective JIT-TLB & code invalidation. */
void jit_on_satp_write(void);     /* SATP write: flush JIT-TLB while keeping keyed code. */
/* Returns: 0 = not handled (stay in interpreter), 1 = executed native instructions. */
int jit_try_execute(int *n_remain, bool allow_jit);
void jit_log_stats(void);
const uint8_t *jit_rvv_load_pointer(vaddr_t raw_addr, unsigned size);
uint8_t *jit_rvv_store_pointer(vaddr_t raw_addr, unsigned size);
#else
static inline void jit_init(void) {}
static inline void jit_set_enabled(bool enabled) { (void)enabled; }
static inline void jit_get_stats(uint64_t dest[3]) {
  dest[0] = 0; dest[1] = 0; dest[2] = 0;
}
static inline void jit_flush_all(void) {}
static inline void jit_flush_code(void) {}
static inline void jit_on_tlb_flush(vaddr_t vaddr) { (void)vaddr; }
static inline void jit_on_satp_write(void) {}
static inline int jit_try_execute(int *n_remain, bool allow_jit) {
  (void)n_remain; (void)allow_jit; return 0;
}
static inline void jit_log_stats(void) {}
#endif

#endif
