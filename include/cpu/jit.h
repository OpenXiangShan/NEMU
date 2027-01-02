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

struct Decode;

#ifdef CONFIG_RISCV_JIT
extern uint64_t mmu_ctx_version;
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
uint64_t jit_ctx_space_fast(void);
uint8_t jit_ctx_decode_state(void);
bool jit_pc_is_negative(vaddr_t pc);
const uint8_t *jit_rvv_load_pointer(vaddr_t raw_addr, unsigned size);
uint8_t *jit_rvv_store_pointer(vaddr_t raw_addr, unsigned size);
bool tcache_is_running(void);
struct Decode *tcache_enter_pc(vaddr_t pc);
struct Decode *tcache_park_pc(vaddr_t pc);
void tcache_invalidate_jit_icache(void);
bool tcache_in_jit_icache(const struct Decode *s);
bool tcache_is_jit_icache_next(const struct Decode *s);
void tcache_mark_jit_icache_multi_neg(const struct Decode *s);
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
static inline struct Decode *tcache_park_pc(vaddr_t pc) { (void)pc; return NULL; }
static inline bool tcache_in_jit_icache(const struct Decode *s) { (void)s; return false; }
#endif

#endif
