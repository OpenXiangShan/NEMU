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

#include "jit_internal.h"
#include <isa.h>
#include <memory/cmo_write_watch.h>
#include <memory/paddr.h>
#include <memory/store_log_hash.h>
#include "../../isa/riscv64/local-include/csr.h"
#include "../../isa/riscv64/local-include/trigger.h"

#ifdef CONFIG_RISCV_JIT

/* Self-contained 2-bank (bank 0 = U, bank 1 = S/M) 16-byte tag-combined L1 JIT-TLB
 * (16K entries/dir = 64 MiB), backed by a per-bank 64K-entry L2 JIT-TLB (256 MiB,
 * O(1) generation invalidation). Stays decoupled from trunk HostTLBEntry and caches
 * only normal RAM translations (cpu.pbmt == 0, strictly inside guest RAM). */
#define JIT_TLB_FILL_LOG 4096
#define JIT_L2_TLB_BITS  16
#define JIT_L2_TLB_SIZE  (1u << JIT_L2_TLB_BITS)
#define JIT_TLB_MAX_SUPER 32u

typedef struct {
  uint8_t *offset;
  vaddr_t page;
  uint64_t gen;
} JitL2TLBEntry;

/* Recorded 2 MiB / 1 GiB leaf mappings so single-page SFENCE.VMA(vaddr) falls back
 * to a full bank flush when vaddr hits a superpage covering multiple 4 KiB slots. */
typedef struct {
  vaddr_t base;
  vaddr_t mask;
} JitTlbSuperRange;

/* Layout per bank: [0 .. JIT_HOSTTLB_SIZE-1] = read, [JIT_HOSTTLB_SIZE .. 2*SIZE-1] = write. */
static JitHostTLBEntry jit_tlb_banks[2][JIT_HOSTTLB_SIZE * 2];
/* Sparse log of filled L1 slots for O(fills) bank flush; overflows to full memset(0xff). */
static JitHostTLBEntry *jit_tlb_fill_log[2][JIT_TLB_FILL_LOG];
static unsigned jit_tlb_fill_count[2];
static JitL2TLBEntry jit_l2_tlb[2][2][JIT_L2_TLB_SIZE];
static uint64_t jit_l2_gen[2] = { 1, 1 };
static JitTlbSuperRange jit_tlb_super[2][JIT_TLB_MAX_SUPER];
static uint8_t jit_tlb_super_cnt[2];
static bool jit_tlb_super_overflow[2];
static uint64_t jit_tlb_generation = 1;
static bool jit_tlb_initialized = false;
static bool jit_tlb_bank_ready[2] = { false, false };

static uint64_t cached_satp = UINT64_MAX;
static uint16_t cached_common = UINT16_MAX;
static uint16_t cached_s_ctx = UINT16_MAX;

static inline unsigned jit_tlb_idx(vaddr_t effective_addr) {
  return (unsigned)((effective_addr >> PAGE_SHIFT) & (JIT_HOSTTLB_SIZE - 1u));
}

static inline unsigned jit_l2_idx(vaddr_t page) {
  return (unsigned)((page >> PAGE_SHIFT) & (JIT_L2_TLB_SIZE - 1u));
}

static inline void jit_tlb_fill_l1(int bank, bool is_write, vaddr_t page, uint8_t *offset) {
  JitHostTLBEntry *slot = &jit_tlb_banks[bank][(is_write ? JIT_HOSTTLB_SIZE : 0u) + jit_tlb_idx(page)];
  slot->offset = offset;
  slot->tag = page;
  unsigned cnt = jit_tlb_fill_count[bank];
  if (cnt < JIT_TLB_FILL_LOG) {
    jit_tlb_fill_log[bank][cnt] = slot;
    jit_tlb_fill_count[bank] = cnt + 1;
  } else {
    jit_tlb_fill_count[bank] = JIT_TLB_FILL_LOG + 1;
  }
}

static inline void jit_tlb_clear_bank_all(int bank) {
  memset(jit_tlb_banks[bank], 0xff, sizeof(jit_tlb_banks[bank]));
  jit_tlb_fill_count[bank] = 0;
  jit_tlb_bank_ready[bank] = true;
}

static void jit_tlb_flush_bank(int bank) {
  ++jit_tlb_generation;
  jit_tlb_super_cnt[bank] = 0;
  jit_tlb_super_overflow[bank] = false;
  if (!jit_tlb_bank_ready[bank]) return;
  if (unlikely(++jit_l2_gen[bank] == 0)) {
    memset(jit_l2_tlb[bank], 0, sizeof(jit_l2_tlb[bank]));
    jit_l2_gen[bank] = 1;
  }
  if (jit_tlb_fill_count[bank] <= JIT_TLB_FILL_LOG) {
    for (unsigned i = 0; i < jit_tlb_fill_count[bank]; ++i) {
      jit_tlb_fill_log[bank][i]->tag = UINT64_MAX;
    }
    jit_tlb_fill_count[bank] = 0;
  } else {
    jit_tlb_clear_bank_all(bank);
  }
}

static bool jit_tlb_bank_hits_super(int bank, vaddr_t vaddr) {
  if (jit_tlb_super_overflow[bank]) return true;
  for (unsigned i = 0; i < jit_tlb_super_cnt[bank]; ++i) {
    if ((vaddr & jit_tlb_super[bank][i].mask) == jit_tlb_super[bank][i].base) {
      return true;
    }
  }
  return false;
}

static void jit_tlb_record_super(int bank, vaddr_t page) {
  int level = jit_walk_satp_leaf_level(page, satp->val);
  if (likely(level == 0)) return;
  if (level < 0 || level > 2) {
    jit_tlb_super_overflow[bank] = true;
    return;
  }
  unsigned shift = (level == 1) ? 21u : 30u;
  vaddr_t mask = ~((UINT64_C(1) << shift) - 1u);
  vaddr_t base = page & mask;
  for (unsigned i = 0; i < jit_tlb_super_cnt[bank]; ++i) {
    if (jit_tlb_super[bank][i].base == base && jit_tlb_super[bank][i].mask == mask) return;
  }
  if (jit_tlb_super_cnt[bank] < JIT_TLB_MAX_SUPER) {
    jit_tlb_super[bank][jit_tlb_super_cnt[bank]++] = (JitTlbSuperRange){ .base = base, .mask = mask };
  } else {
    jit_tlb_super_overflow[bank] = true;
  }
}

void jit_tlb_init(void) {
  if (jit_tlb_initialized) return;
  /* L2 TLB is zero-initialized static BSS and jit_l2_gen starts at 1, so entries
   * are invalid without faulting 6 MiB upfront. L1 banks initialize lazily on first use. */
  jit_l2_gen[0] = jit_l2_gen[1] = 1;
  jit_tlb_super_cnt[0] = jit_tlb_super_cnt[1] = 0;
  jit_tlb_super_overflow[0] = jit_tlb_super_overflow[1] = false;
  cached_satp = UINT64_MAX;
  cached_common = UINT16_MAX;
  cached_s_ctx = UINT16_MAX;
  jit_tlb_generation = 1;
  jit_tlb_initialized = true;
}

extern uint64_t mmu_ctx_version;
static uint64_t jit_tlb_cached_ver = 0;
static bool jit_tlb_cached_ok = false;
static uint8_t jit_tlb_cached_mask_shift = 0;
static JitMemoryContext jit_tlb_cached_ctx;

void jit_tlb_flush_all(void) {
  jit_tlb_cached_ver = 0;
  if (!jit_tlb_initialized) return;
  jit_tlb_flush_bank(0);
  jit_tlb_flush_bank(1);
  cached_s_ctx = UINT16_MAX;
}

void jit_tlb_flush_vaddr(vaddr_t vaddr) {
  if (!jit_tlb_initialized) return;
  if (vaddr == 0) {
    jit_tlb_flush_all();
    return;
  }
  vaddr_t page = vaddr & ~(vaddr_t)PAGE_MASK;
  unsigned l1_idx = jit_tlb_idx(page);
  unsigned l2_idx = jit_l2_idx(page);
  for (int bank = 0; bank < 2; ++bank) {
    if (!jit_tlb_bank_ready[bank]) continue;
    if (jit_tlb_bank_hits_super(bank, vaddr)) {
      jit_tlb_flush_bank(bank);
    } else {
      jit_tlb_banks[bank][l1_idx].tag = UINT64_MAX;
      jit_tlb_banks[bank][JIT_HOSTTLB_SIZE + l1_idx].tag = UINT64_MAX;
      jit_l2_tlb[bank][0][l2_idx].gen = 0;
      jit_l2_tlb[bank][1][l2_idx].gen = 0;
    }
  }
}

static inline bool jit_mprv_active(void) {
#ifdef CONFIG_RVH
  return mstatus->mprv && cpu.mode == MODE_M;
#else
  return mstatus->mprv && cpu.mode == MODE_M;
#endif
}

/* Compute active pointer-masking (Zpm) sign-extension shift: 0, 7, or 16 bits. */
uint8_t jit_tlb_current_mask_shift(void) {
#ifndef CONFIG_RVH
  return 0;
#else
  bool virt = cpu.v;
  int mode = cpu.mode;
  bool mxr_effective = virt ? (vsstatus->mxr || mstatus->mxr) : mstatus->mxr;
  int pmm = 0;
  if (mode == MODE_M) {
    pmm = mseccfg->pmm;
  } else if (mxr_effective) {
    pmm = 0;
  } else if (!virt && mode == MODE_S) {
    pmm = menvcfg->pmm;
  } else if (virt && mode == MODE_S) {
    pmm = henvcfg->pmm;
  } else if (mode == MODE_U) {
    pmm = senvcfg->pmm;
  }
  switch (pmm) {
    case 2: return 7;
    case 3: return 16;
    default: return 0;
  }
#endif
}

static bool jit_tlb_prepare_slow(JitMemoryContext *context, uint8_t mask_shift) {
  /* Eligibility checks: non-virtualized Sv39/Sv48, normal RAM access only. */
  if (!jit_fast_mode() || cpu.amo || cpu.mode >= MODE_M || jit_mprv_active() ||
      IFDEF(CONFIG_GUIDED_EXEC, cpu.guided_exec ||)
      IFDEF(CONFIG_SHARE, dynamic_config.debug_difftest ||)
      ISDEF(CONFIG_MEMLOG) || ISDEF(CONFIG_TRANSLOG) ||
      ISDEF(CONFIG_MULTICORE_DIFF) || ISDEF(CONFIG_MEMORY_REGION_ANALYSIS) ||
      ISDEF(CONFIG_AME_MEM_ACCESS_CHECK) || ISDEF(CONFIG_RV_MPT_CHECK) ||
      ISDEF(CONFIG_RV_MBMC)) {
    return false;
  }
#ifdef CONFIG_RVH
  extern bool hld_st;
  extern bool hlvx;
  if (cpu.v || hld_st || hlvx) return false;
#endif
#ifdef CONFIG_TDATA1_MCONTROL6
  if (trigger_mcontrol6_active(cpu.TM)) return false;
#endif
#ifdef CONFIG_RV_CFI
  if (cpu.shadow_stack_access || cpu.cbo_access) return false;
#endif

  if (satp->mode == SATP_MODE_Sv39) {
    context->canonical_shift = 25;
  }
#ifdef CONFIG_RV_SV48
  else if (satp->mode == SATP_MODE_Sv48) {
    context->canonical_shift = 16;
  }
#endif
  else {
    return false;
  }

  uintptr_t base = (uintptr_t)get_pmem();
  if (base == 0 || MEMORY_SIZE > UINTPTR_MAX - base) return false;

  if (unlikely(!jit_tlb_initialized)) jit_tlb_init();

  /* Synchronize 2-bank JIT-TLB against current satp and privilege context. */
  uint16_t common = (uint16_t)(
      (mstatus->mxr << 0) |
      (menvcfg->pbmte << 1) |
      (menvcfg->adue << 2)
#ifdef CONFIG_RV_CFI
      | (menvcfg->sse << 3)
#endif
  );
  if (unlikely(cached_satp != satp->val || cached_common != common)) {
    jit_tlb_flush_all();
    cached_satp = satp->val;
    cached_common = common;
    cached_s_ctx = UINT16_MAX;
  }

  int bank = (cpu.mode == MODE_U) ? 0 : 1;
  if (unlikely(!jit_tlb_bank_ready[bank])) {
    jit_tlb_clear_bank_all(bank);
  }
  if (bank == 1) {
    uint16_t s_ctx = (uint16_t)(cpu.mode | (mstatus->sum << 2));
    if (unlikely(cached_s_ctx != s_ctx)) {
      jit_tlb_flush_bank(1);
      cached_s_ctx = s_ctx;
    }
  }

  context->table = &jit_tlb_banks[bank][0];
  context->write_table = vaddr_write_uses_builtin() ? &jit_tlb_banks[bank][JIT_HOSTTLB_SIZE] : NULL;
  context->mask_shift = mask_shift;
  context->generation = jit_tlb_generation;
  context->ram_base = base;
  context->ram_end = base + MEMORY_SIZE;
#ifdef CONFIG_PERF_OPT_SHARE
  context->pmem_guest_bias = (intptr_t)CONFIG_MBASE - (intptr_t)base;
#endif
  return true;
}

bool jit_tlb_prepare_context(JitMemoryContext *context, uint8_t mask_shift) {
#ifdef CMO_WRITE_WATCH
  /* Fall back to interpreter/hosttlb_write while any CBO.INVAL line is watched. */
  if (unlikely(cmo_write_watch_filter != 0)) return false;
#endif
  if (unlikely(jit_tlb_cached_ver != mmu_ctx_version ||
               jit_tlb_cached_mask_shift != mask_shift ||
               jit_tlb_cached_ctx.generation != jit_tlb_generation)) {
    jit_tlb_cached_ok = jit_tlb_prepare_slow(&jit_tlb_cached_ctx, mask_shift);
    jit_tlb_cached_mask_shift = mask_shift;
    jit_tlb_cached_ver =
        (jit_tlb_cached_ok && !MUXDEF(CONFIG_SHARE, dynamic_config.debug_difftest, false))
            ? mmu_ctx_version : 0;
  }
  if (unlikely(!jit_tlb_cached_ok || cpu.amo ||
               IFDEF(CONFIG_GUIDED_EXEC, cpu.guided_exec ||)
               IFDEF(CONFIG_SHARE, dynamic_config.debug_difftest ||)
               MUXDEF(CONFIG_RVH, ({ extern bool hld_st; extern bool hlvx; hld_st || hlvx; }), false) ||
               MUXDEF(CONFIG_RV_CFI, cpu.shadow_stack_access || cpu.cbo_access, false))) {
    return false;
  }
  *context = jit_tlb_cached_ctx;
#ifdef CONFIG_PERF_OPT_SHARE
  if (MUXDEF(CONFIG_STORE_LOG, dynamic_config.enable_store_log, false)) {
    /* Sentinel (uint8_t*)1 makes store_hash_ptr >= store_hash_end always true so
     * native stores route through jit_store_ram_slow() to record rollback logs. */
    context->store_hash_ptr = (uint8_t *)1;
    context->store_hash_end = (uint8_t *)1;
  } else {
#ifdef CONFIG_STORE_LOG_HASH
    context->store_hash_ptr = store_log_hash_fast_begin(&context->store_hash_end);
#else
    context->store_hash_ptr = NULL;
    context->store_hash_end = NULL;
#endif
  }
#endif
  return true;
}

bool jit_tlb_l2_lookup(const JitMemoryContext *context, vaddr_t effective_addr,
                       bool is_write, uint8_t **haddr_out) {
  if (unlikely(context->generation != jit_tlb_generation)) return false;
  int bank = (cpu.mode == MODE_U) ? 0 : 1;
  if (unlikely(context->table != &jit_tlb_banks[bank][0])) return false;
  if (is_write && unlikely(context->write_table == NULL)) return false;

  vaddr_t page = effective_addr & ~(vaddr_t)PAGE_MASK;
  const JitL2TLBEntry *e = &jit_l2_tlb[bank][is_write ? 1 : 0][jit_l2_idx(page)];
  if (e->gen != jit_l2_gen[bank] || e->page != page) return false;

  jit_tlb_fill_l1(bank, is_write, page, e->offset);
  *haddr_out = e->offset + effective_addr;
  return true;
}

bool jit_tlb_refill_from_hosttlb(const JitMemoryContext *context, vaddr_t effective_addr, bool is_write) {
  if (cpu.pbmt != 0 || context->generation != jit_tlb_generation) return false;
  int bank = (cpu.mode == MODE_U) ? 0 : 1;
  if (context->table != &jit_tlb_banks[bank][0]) return false;

  uint8_t *offset = NULL;
  if (!hosttlb_peek_offset(effective_addr, is_write ? 1 : 0, &offset)) return false;

  /* Verify translated page lies strictly inside guest RAM before caching. */
  vaddr_t page = effective_addr & ~(vaddr_t)PAGE_MASK;
  uintptr_t hpage = (uintptr_t)offset + page;
  if (hpage < context->ram_base || hpage > context->ram_end - PAGE_SIZE) return false;

  jit_tlb_record_super(bank, page);
  jit_tlb_fill_l1(bank, is_write, page, offset);
  JitL2TLBEntry *l2 = &jit_l2_tlb[bank][is_write ? 1 : 0][jit_l2_idx(page)];
  l2->offset = offset;
  l2->page = page;
  l2->gen = jit_l2_gen[bank];
  return true;
}

#ifdef CONFIG_RVV
#ifdef CONFIG_PERF_OPT_SHARE
extern bool isa_hosttlb_check(int type);
#endif

/* Direct host RAM pointer lookup for single-page RVV unit-stride loads/stores via
 * L1/L2 JIT-TLB; returns NULL on cross-page, non-RAM, or ineligible context. */
static uint8_t *jit_rvv_try_ptr(vaddr_t raw_addr, unsigned size, bool is_write) {
  if (unlikely(!jit_is_enabled || size == 0 || size > PAGE_SIZE)) return NULL;
#ifdef CMO_WRITE_WATCH
  if (is_write && unlikely(cmo_write_watch_filter != 0)) return NULL;
#endif
  if (unlikely(jit_tlb_cached_ver != mmu_ctx_version ||
               jit_tlb_cached_ctx.generation != jit_tlb_generation)) {
    uint8_t mask_shift = jit_tlb_current_mask_shift();
    jit_tlb_cached_ok = jit_tlb_prepare_slow(&jit_tlb_cached_ctx, mask_shift);
    jit_tlb_cached_mask_shift = mask_shift;
    jit_tlb_cached_ver =
        (jit_tlb_cached_ok && !MUXDEF(CONFIG_SHARE, dynamic_config.debug_difftest, false))
            ? mmu_ctx_version : 0;
  }
  if (unlikely(!jit_tlb_cached_ok || cpu.amo ||
               IFDEF(CONFIG_GUIDED_EXEC, cpu.guided_exec ||)
               IFDEF(CONFIG_SHARE, dynamic_config.debug_difftest ||)
               MUXDEF(CONFIG_RVH, ({ extern bool hld_st; extern bool hlvx; hld_st || hlvx; }), false) ||
               MUXDEF(CONFIG_RV_CFI, cpu.shadow_stack_access || cpu.cbo_access, false))) {
    return NULL;
  }
  const JitMemoryContext *ctx = &jit_tlb_cached_ctx;
  if (is_write && unlikely(ctx->write_table == NULL)) return NULL;

  uint8_t mask_shift = ctx->mask_shift;
  vaddr_t addr = (vaddr_t)((int64_t)(raw_addr << mask_shift) >> mask_shift);
  if (unlikely((vaddr_t)((int64_t)(addr << ctx->canonical_shift) >> ctx->canonical_shift) != addr))
    return NULL;
  if (unlikely((addr & PAGE_MASK) > PAGE_SIZE - size)) return NULL;

  const JitHostTLBEntry *table = is_write ? ctx->write_table : ctx->table;
  vaddr_t tag = addr & ~(vaddr_t)PAGE_MASK;
  const JitHostTLBEntry *e = &table[jit_tlb_idx(tag)];
  uint8_t *haddr = NULL;
  if (likely(e->tag == tag)) {
    haddr = e->offset + addr;
  } else if (jit_tlb_l2_lookup(ctx, addr, is_write, &haddr)) {
    /* L2 hit refilled L1 */
  } else {
#ifdef CONFIG_PERF_OPT_SHARE
    if (!isa_hosttlb_check(is_write ? MEM_TYPE_WRITE : MEM_TYPE_READ)) return NULL;
#endif
    if (!jit_tlb_refill_from_hosttlb(ctx, addr, is_write)) return NULL;
    e = &table[jit_tlb_idx(tag)];
    if (unlikely(e->tag != tag)) return NULL;
    haddr = e->offset + addr;
  }

  uintptr_t hp = (uintptr_t)haddr;
  if (unlikely(hp < ctx->ram_base || hp > ctx->ram_end - size)) return NULL;
  return haddr;
}

const uint8_t *jit_rvv_load_pointer(vaddr_t raw_addr, unsigned size) {
  return jit_rvv_try_ptr(raw_addr, size, false);
}

uint8_t *jit_rvv_store_pointer(vaddr_t raw_addr, unsigned size) {
  return jit_rvv_try_ptr(raw_addr, size, true);
}
#endif

#endif
