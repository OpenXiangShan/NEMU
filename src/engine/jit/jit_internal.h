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

#ifndef __ENGINE_JIT_INTERNAL_H__
#define __ENGINE_JIT_INTERNAL_H__

#include <common.h>
#include <cpu/cpu.h>
#include <cpu/decode.h>
#include <cpu/jit.h>
#include <cpu/ref.h>

/* Shared with x86-64 emitter; 16-byte entries index with a shift by 4. */
typedef struct {
  uint8_t *offset;
  vaddr_t tag;
} JitHostTLBEntry;
_Static_assert(sizeof(JitHostTLBEntry) == 16, "JitHostTLBEntry must be 16 bytes");

#define JIT_HOSTTLB_SIZE_SHIFT 14
#define JIT_HOSTTLB_SIZE (1u << JIT_HOSTTLB_SIZE_SHIFT)
#define JIT_HOSTTLB_SLOT_MASK ((JIT_HOSTTLB_SIZE - 1u) << 4)
#define JIT_HOSTTLB_WRITE_DELTA (JIT_HOSTTLB_SIZE * sizeof(JitHostTLBEntry))

typedef struct JitMemoryContext {
  const JitHostTLBEntry *table;
  void *ibcache;
  uint32_t initial_budget;
  uint32_t remaining_budget;
  uint8_t mask_shift, canonical_shift;
  unsigned helper_loads;
  uint64_t generation;
  uintptr_t ram_base, ram_end;
  const JitHostTLBEntry *write_table;
#ifdef CONFIG_PERF_OPT_SHARE
  intptr_t pmem_guest_bias;
  uint8_t *store_hash_ptr;
  uint8_t *store_hash_end;
#endif
  vaddr_t last_pc;
} JitMemoryContext;

/* Span flag bits stored in JitBlock.span_flags. */
#define JIT_MAX_BLOCK_INSTRS 512u
#define JIT_RUN_LENGTH(span) ((span) & 0x7ffu)
#define JIT_MEMORY_RUN  (1u << 11)
#define JIT_CHAIN_EXIT  (1u << 12)
#define JIT_MEM_MASKED  (1u << 13)
#define JIT_NEGATIVE    (1u << 14)

#define JIT_EXIT_NORMAL   0u
#define JIT_EXIT_INDIRECT 1u
#define JIT_EXIT_PATCH    2u
#define JIT_EXIT_INTERP   4u
#define JIT_EXIT_SHORT    6u

typedef struct {
  uint64_t tag_val;
  vaddr_t next_pc;
} JitChainResult;

typedef struct JitPatchEdge JitPatchEdge;

typedef struct JitMemDesc {
  vaddr_t pc;
  vaddr_t snpc;
  rtlreg_t *src1_preg;
  rtlreg_t *dest_preg;
  sword_t imm;
  uint32_t raw_instr;
} JitMemDesc;

typedef struct JitBlock {
  vaddr_t pc;
  uint64_t ctx_space;
  uint32_t ctx_flags;
  uint32_t span_flags;
  void *entry;
  void *chain_entry;
  uint32_t gen;
} JitBlock;

enum JitLoadResult { JIT_LOAD_UNTOUCHED, JIT_LOAD_STOP, JIT_LOAD_RESUME };
#define JIT_SLOW_SIGNED (1u << 8)
#define JIT_SLOW_FP     (1u << 9)

static inline bool jit_fast_mode(void) {
  return MUXDEF(CONFIG_PERF_OPT_SHARE, ref_is_fast(), ISDEF(CONFIG_PERF_OPT));
}

/* Shared counters inside src/engine/jit/ */
extern bool jit_is_enabled;
extern uint64_t jit_compiled_blocks;
extern uint64_t jit_cache_hits;
extern uint64_t jit_executed_instructions;

/* jit_tlb.c */
void jit_tlb_init(void);
void jit_tlb_flush_all(void);
void jit_tlb_flush_vaddr(vaddr_t vaddr);
uint8_t jit_tlb_current_mask_shift(void);
bool jit_tlb_prepare_context(JitMemoryContext *context, uint8_t mask_shift);
bool jit_tlb_l2_lookup(const JitMemoryContext *context, vaddr_t effective_addr,
                       bool is_write, uint8_t **haddr_out);
bool jit_tlb_refill_from_hosttlb(const JitMemoryContext *context, vaddr_t effective_addr, bool is_write);

/* jit_exec.c */
int jit_walk_satp_leaf_level(vaddr_t va, uint64_t satp_val);
void jit_ctx_current(uint8_t mask_shift, uint64_t *space_out, uint32_t *flags_out);
bool jit_code_pages_record(const Decode *first, size_t count);
void jit_code_pages_reset(void);
bool jit_code_pages_may_contain(vaddr_t vaddr);
__attribute__((used, visibility("hidden")))
enum JitLoadResult jit_slow_load(JitMemoryContext *context, const JitMemDesc *desc,
                                 unsigned budget_before, unsigned len_flags, vaddr_t effective_addr);
__attribute__((used, visibility("hidden")))
enum JitLoadResult jit_slow_store(JitMemoryContext *context, const JitMemDesc *desc,
                                  unsigned budget_before, unsigned len, uint64_t data, vaddr_t effective_addr);

/* jit_x64.c */
void jit_x64_init(void);
void jit_x64_flush(void);
uint32_t jit_x64_gen(void);
const JitBlock *jit_blk_find(vaddr_t pc, uint64_t ctx_space, uint32_t ctx_flags);
bool jit_x64_compile_block(Decode *first, const int *exec_ids, size_t count,
                           uint64_t ctx_space, uint32_t ctx_flags, const JitBlock **out_blk);
void *jit_ibcache_for_ctx(uint64_t ctx_space, uint32_t ctx_flags);
void jit_ibcache_fill_entry(void *ibcache, vaddr_t pc, const JitBlock *target, bool masked);
void jit_patch_edge_entry(JitPatchEdge *edge, const JitBlock *target);
JitChainResult jit_run_chain(JitMemoryContext *context, void *entry, unsigned budget, void *gpr16);

/* Trunk helpers (in cpu-exec.c / host-tlb.c / vaddr.c) */
extern void cpu_exec_set_jit_fault_decode(Decode *s);
extern void cpu_exec_account_jit(int64_t retired);
extern bool hosttlb_peek_offset(vaddr_t vaddr, int kind, uint8_t **offset_out);
extern bool vaddr_read_uses_builtin(void);
extern bool vaddr_write_uses_builtin(void);

#endif
