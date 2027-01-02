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

/* JIT execution orchestrator: hotness filtering, standalone block fetch/compile,
 * native chain dispatch loop, slow-path load/store helpers (L2 TLB + vaddr_*),
 * and conservative FENCE.I / selective SFENCE.VMA / SATP invalidation hooks. */

#include "jit_internal.h"
#include <isa.h>
#include <memory/paddr.h>
#include <memory/vaddr.h>
#include <memory/store_log_hash.h>
#include "../../isa/riscv64/local-include/csr.h"
#include "../../isa/riscv64/local-include/trigger.h"

#ifdef CONFIG_RISCV_JIT

bool jit_is_enabled = false;
uint64_t jit_compiled_blocks = 0;
uint64_t jit_cache_hits = 0;
uint64_t jit_executed_instructions = 0;

static bool jit_exec_initialized = false;

/* Lightweight per-PC hotness filter: skip one-shot cold code and short microbenchmarks
 * so JIT init/compilation only triggers on genuinely repeated basic blocks. */
#define JIT_HOT_TABLE_SIZE 4096u
#define JIT_COMPILE_THRESHOLD 8u
static uint8_t jit_hot_cnt[JIT_HOT_TABLE_SIZE];

static inline bool jit_pc_is_hot(vaddr_t pc) {
  uint8_t *slot = &jit_hot_cnt[(pc >> 2) & (JIT_HOT_TABLE_SIZE - 1u)];
  if (*slot >= JIT_COMPILE_THRESHOLD) return true;
  (*slot)++;
  return false;
}

/* Exact guest-code byte snapshot for zero-false-negative FENCE.I verification.
 * Any non-RAM, cross-page, RVH, multicore-difftest, or overflowed block sets
 * jit_verify_unverified = true so FENCE.I conservatively flushes the full cache. */
#define JIT_VERIFY_MAX_SPANS 16384u
#define JIT_VERIFY_BUF_SIZE  (512u * 1024u)
typedef struct {
  const uint8_t *host_ptr;
  uint32_t buf_off;
  uint16_t len;
} JitCodeSpan;

static JitCodeSpan jit_verify_spans[JIT_VERIFY_MAX_SPANS];
static uint8_t jit_verify_buf[JIT_VERIFY_BUF_SIZE];
static uint32_t jit_verify_span_cnt = 0;
static uint32_t jit_verify_buf_used = 0;
static bool jit_verify_unverified = false;

static void jit_verify_reset(void) {
  jit_verify_span_cnt = 0;
  jit_verify_buf_used = 0;
  jit_verify_unverified = false;
}

static void jit_verify_record(const Decode *first, size_t count) {
  if (count == 0 || jit_verify_unverified) return;
#ifdef CONFIG_MULTICORE_DIFF
  jit_verify_unverified = true;
  return;
#endif
  if (MUXDEF(CONFIG_RVH, cpu.v, false)) {
    jit_verify_unverified = true;
    return;
  }
  vaddr_t start_va = first->pc;
  vaddr_t end_va = (first + count - 1)->snpc;
  if (end_va <= start_va) {
    jit_verify_unverified = true;
    return;
  }
  size_t byte_len = (size_t)(end_va - start_va);
  if (byte_len > UINT16_MAX ||
      ((end_va - 1) & ~(vaddr_t)PAGE_MASK) != (start_va & ~(vaddr_t)PAGE_MASK)) {
    jit_verify_unverified = true;
    return;
  }

  uintptr_t ram_base = (uintptr_t)get_pmem();
  if (ram_base == 0 || MEMORY_SIZE > UINTPTR_MAX - ram_base) {
    jit_verify_unverified = true;
    return;
  }
  uintptr_t ram_end = ram_base + MEMORY_SIZE;
  uintptr_t haddr = 0;

  if (cpu.mode == MODE_M || satp->mode == SATP_MODE_BARE) {
    if (!in_pmem(start_va) || byte_len > MEMORY_SIZE || !in_pmem(end_va - 1)) {
      jit_verify_unverified = true;
      return;
    }
    haddr = (uintptr_t)guest_to_host(start_va);
  } else {
    uint8_t *offset = NULL;
    if (!hosttlb_peek_offset(start_va, 2, &offset)) {
      jit_verify_unverified = true;
      return;
    }
    haddr = (uintptr_t)offset + start_va;
  }

  if (haddr < ram_base || byte_len > ram_end - haddr) {
    jit_verify_unverified = true;
    return;
  }
  if (jit_verify_span_cnt >= JIT_VERIFY_MAX_SPANS ||
      byte_len > JIT_VERIFY_BUF_SIZE - jit_verify_buf_used) {
    jit_verify_unverified = true;
    return;
  }

  const uint8_t *host_ptr = (const uint8_t *)haddr;
  uint32_t off = jit_verify_buf_used;
  memcpy(jit_verify_buf + off, host_ptr, byte_len);
  jit_verify_spans[jit_verify_span_cnt++] = (JitCodeSpan){
    .host_ptr = host_ptr,
    .buf_off = off,
    .len = (uint16_t)byte_len,
  };
  jit_verify_buf_used = off + (uint32_t)byte_len;
}

static bool jit_verify_any_modified(void) {
  if (jit_verify_unverified) return true;
  for (uint32_t i = 0; i < jit_verify_span_cnt; ++i) {
    if (memcmp(jit_verify_spans[i].host_ptr,
               jit_verify_buf + jit_verify_spans[i].buf_off,
               jit_verify_spans[i].len) != 0) {
      return true;
    }
  }
  return false;
}

/* ==================== Exact Context Key ==================== */

/* Cached (space, flags, ibcache) keyed by mmu_ctx_version (bumped by update_mmu_state()
 * and trigger_mark_state_dirty()) plus mstatus.FS, avoiding per-entry CSR packing. */
static uint64_t jit_ctx_cached_ver = 0;
static uint8_t jit_ctx_cached_mask = 0;
static uint8_t jit_ctx_cached_fs = 0xff;
static uint64_t jit_ctx_cached_space = 0;
static uint32_t jit_ctx_cached_flags = 0;
static void *jit_ctx_cached_ibcache = NULL;

static void jit_ctx_reset(void) {
  jit_ctx_cached_ver = 0;
  jit_ctx_cached_ibcache = NULL;
}

uint64_t jit_ctx_space_fast(void) {
  uint8_t fs_on = (mstatus->fs != 0) ? 1u : 0u;
  if (likely(jit_ctx_cached_ver == mmu_ctx_version && jit_ctx_cached_fs == fs_on)) {
    return jit_ctx_cached_space;
  }
  uint8_t mask_shift = jit_tlb_current_mask_shift();
  uint64_t space;
  uint32_t flags;
  jit_ctx_current(mask_shift, &space, &flags);
  return space;
}

/* Compact decode-time state key for jit_icache (mode + FS/VS/MS/MPRV). */
uint8_t jit_ctx_decode_state(void) {
  return (uint8_t)((cpu.mode & 3u) |
                   ((mstatus->fs != 0) ? 4u : 0u) |
                   ((mstatus->vs != 0) ? 8u : 0u) |
                   ((mstatus->ms != 0) ? 16u : 0u) |
                   ((mstatus->mprv & 1u) ? 32u : 0u));
}

bool jit_pc_is_negative(vaddr_t pc) {
  if (unlikely(MUXDEF(CONFIG_TDATA1_MCONTROL6, trigger_mcontrol6_active(cpu.TM), false))) {
    return false;
  }
  uint8_t fs_on = (mstatus->fs != 0) ? 1u : 0u;
  uint64_t space;
  uint32_t flags;
  if (likely(jit_ctx_cached_ver == mmu_ctx_version && jit_ctx_cached_fs == fs_on)) {
    space = jit_ctx_cached_space;
    flags = jit_ctx_cached_flags;
  } else {
    jit_ctx_current(jit_tlb_current_mask_shift(), &space, &flags);
  }
  const JitBlock *blk = jit_blk_find(pc, space, flags);
  return blk != NULL && ((blk->span_flags & JIT_NEGATIVE) != 0);
}

/* Pack privilege/MMU/FP/CFI state into a context key so compiled blocks for different
 * satp values or translation/FP flags coexist without flushing across context switches. */
void jit_ctx_current(uint8_t mask_shift, uint64_t *space_out, uint32_t *flags_out) {
  uint8_t fs_on = (mstatus->fs != 0) ? 1u : 0u;
  if (likely(jit_ctx_cached_ver == mmu_ctx_version &&
             jit_ctx_cached_mask == mask_shift &&
             jit_ctx_cached_fs == fs_on)) {
    *space_out = jit_ctx_cached_space;
    *flags_out = jit_ctx_cached_flags;
    return;
  }
  uint32_t flags = (uint32_t)(
      (cpu.mode & 0x3u) |
      ((mstatus->mxr & 0x1u) << 2) |
      ((mstatus->sum & 0x1u) << 3) |
      ((menvcfg->pbmte & 0x1u) << 4) |
      ((menvcfg->adue & 0x1u) << 5) |
      ((mstatus->mprv & 0x1u) << 6) |
      ((uint32_t)fs_on << 7) |
      (((uint32_t)mask_shift & 0x1fu) << 8)
  );
#ifdef CONFIG_RV_CFI
  flags |= (uint32_t)(menvcfg->sse & 0x1u) << 13;
#endif
  uint64_t space = (cpu.mode < MODE_M) ? satp->val : 0;
  jit_ctx_cached_ver = mmu_ctx_version;
  jit_ctx_cached_mask = mask_shift;
  jit_ctx_cached_fs = fs_on;
  jit_ctx_cached_space = space;
  jit_ctx_cached_flags = flags;
  jit_ctx_cached_ibcache = jit_ibcache_for_ctx(space, flags);
  *space_out = space;
  *flags_out = flags;
}

/* ==================== Exact-Leaf-Level Code-Page Tracking for Selective SFENCE.VMA ==================== */

/* Track translated JIT code pages at their exact Sv39/Sv48 leaf page size (4 KiB,
 * 2 MiB, or 1 GiB) via a read-only page-table walk when a new unique code page is
 * compiled. Any RVH, Sv48 512 GiB leaf, or non-RAM page-table walk sets
 * jit_code_unbounded = true so SFENCE.VMA conservatively flushes the full cache. */
#define JIT_CODE_BLOOM_WORDS 32u
#define JIT_CODE_BLOOM_BITS  (JIT_CODE_BLOOM_WORDS * 64u)
static uint64_t jit_code_bloom_4k[JIT_CODE_BLOOM_WORDS];
static uint64_t jit_code_bloom_2m[JIT_CODE_BLOOM_WORDS];
static uint64_t jit_code_bloom_1g[JIT_CODE_BLOOM_WORDS];
static bool jit_code_has_2m = false;
static bool jit_code_has_1g = false;
static bool jit_code_unbounded = false;

#define JIT_CODE_DEDUP_SIZE 64u
typedef struct {
  vaddr_t va_page;
  uint64_t satp_val;
} JitCodeDedup;
static JitCodeDedup jit_code_dedup[JIT_CODE_DEDUP_SIZE];

static inline unsigned jit_code_bloom_bit(uint64_t key) {
  return (unsigned)((key ^ (key >> 11) ^ (key >> 22)) & (JIT_CODE_BLOOM_BITS - 1u));
}

static inline void jit_bloom_set(uint64_t *bloom, uint64_t key) {
  unsigned b = jit_code_bloom_bit(key);
  bloom[b >> 6] |= (UINT64_C(1) << (b & 63u));
}

static inline bool jit_bloom_test(const uint64_t *bloom, uint64_t key) {
  unsigned b = jit_code_bloom_bit(key);
  return (bloom[b >> 6] & (UINT64_C(1) << (b & 63u))) != 0;
}

/* Read-only Sv39/Sv48 leaf level lookup: 0=4KiB, 1=2MiB, 2=1GiB, 3=512GiB, -1=unknown. */
int jit_walk_satp_leaf_level(vaddr_t va, uint64_t satp_val) {
  uint64_t mode = satp_val >> 60;
  int levels = (mode == SATP_MODE_Sv39) ? 3 :
               IFDEF(CONFIG_RV_SV48, (mode == SATP_MODE_Sv48) ? 4 :) 0;
  if (levels == 0) return -1;
  uint64_t ppn = satp_val & ((UINT64_C(1) << 44) - 1);
  for (int level = levels - 1; level >= 0; --level) {
    uint64_t vpn = (va >> (12 + level * 9)) & 0x1ffu;
    paddr_t pte_pa = (ppn << 12) + vpn * 8u;
    if (!in_pmem(pte_pa) || !in_pmem(pte_pa + 7u)) return -1;
    uint64_t pte = 0;
    memcpy(&pte, guest_to_host(pte_pa), sizeof(pte));
    if ((pte & 1u) == 0) return -1;
    if ((pte & 0x0eu) != 0) return level;
    ppn = (pte >> 10) & ((UINT64_C(1) << 44) - 1);
  }
  return -1;
}

void jit_code_pages_reset(void) {
  memset(jit_code_bloom_4k, 0, sizeof(jit_code_bloom_4k));
  memset(jit_code_bloom_2m, 0, sizeof(jit_code_bloom_2m));
  memset(jit_code_bloom_1g, 0, sizeof(jit_code_bloom_1g));
  memset(jit_code_dedup, 0, sizeof(jit_code_dedup));
  jit_code_has_2m = false;
  jit_code_has_1g = false;
  jit_code_unbounded = false;
}

static void jit_code_record_va(vaddr_t va) {
  if (jit_code_unbounded) return;
  if (MUXDEF(CONFIG_RVH, cpu.v, false)) {
    jit_code_unbounded = true;
    return;
  }
  if (cpu.mode == MODE_M || satp->mode == SATP_MODE_BARE) {
    return;
  }
  vaddr_t va_page = va & ~(vaddr_t)PAGE_MASK;
  uint64_t satp_val = satp->val;
  unsigned dslot = (unsigned)(((va_page >> PAGE_SHIFT) ^ satp_val) & (JIT_CODE_DEDUP_SIZE - 1u));
  if (jit_code_dedup[dslot].satp_val == satp_val && jit_code_dedup[dslot].va_page == va_page) {
    return;
  }
  int level = jit_walk_satp_leaf_level(va_page, satp_val);
  if (level == 0) {
    jit_bloom_set(jit_code_bloom_4k, va_page >> 12);
  } else if (level == 1) {
    jit_code_has_2m = true;
    jit_bloom_set(jit_code_bloom_2m, va_page >> 21);
  } else if (level == 2) {
    jit_code_has_1g = true;
    jit_bloom_set(jit_code_bloom_1g, va_page >> 30);
  } else {
    jit_code_unbounded = true;
    return;
  }
  jit_code_dedup[dslot].va_page = va_page;
  jit_code_dedup[dslot].satp_val = satp_val;
}

bool jit_code_pages_record(const Decode *first, size_t count) {
  if (count == 0) return true;
  vaddr_t start = first->pc;
  vaddr_t end = (first + count - 1)->snpc - 1;
  jit_code_record_va(start);
  if ((end & ~(vaddr_t)PAGE_MASK) != (start & ~(vaddr_t)PAGE_MASK)) {
    jit_code_record_va(end);
  }
  return true;
}

bool jit_code_pages_may_contain(vaddr_t vaddr) {
  if (jit_code_unbounded) return true;
  if (jit_bloom_test(jit_code_bloom_4k, vaddr >> 12)) return true;
  if (jit_code_has_2m && jit_bloom_test(jit_code_bloom_2m, vaddr >> 21)) return true;
  if (jit_code_has_1g && jit_bloom_test(jit_code_bloom_1g, vaddr >> 30)) return true;
  return false;
}

/* ==================== Lifecycle & Flush Hooks ==================== */

void jit_init(void) {
  if (jit_exec_initialized) return;
  jit_tlb_init();
  jit_x64_init();
  jit_verify_reset();
  jit_exec_initialized = true;
}

void jit_get_stats(uint64_t dest[3]) {
  dest[0] = jit_compiled_blocks;
  dest[1] = jit_cache_hits;
  dest[2] = jit_executed_instructions;
}

void jit_flush_all(void) {
  if (!jit_exec_initialized) return;
  jit_tlb_flush_all();
  jit_x64_flush();
  jit_code_pages_reset();
  jit_verify_reset();
  jit_ctx_reset();
  tcache_invalidate_jit_icache();
}

void jit_flush_code(void) {
  if (!jit_exec_initialized) return;
  if (!jit_verify_any_modified()) {
    return;
  }
  jit_x64_flush();
  jit_code_pages_reset();
  jit_verify_reset();
  jit_ctx_reset();
  tcache_invalidate_jit_icache();
}

void jit_on_satp_write(void) {
  if (!jit_exec_initialized) return;
  jit_tlb_flush_all();
  jit_ctx_reset();
}

void jit_on_tlb_flush(vaddr_t vaddr) {
  if (!jit_exec_initialized) return;
  jit_tlb_flush_vaddr(vaddr);
  if (vaddr == 0 || jit_code_pages_may_contain(vaddr)) {
    jit_x64_flush();
    jit_code_pages_reset();
    jit_verify_reset();
    jit_ctx_reset();
    tcache_invalidate_jit_icache();
  }
}

void jit_log_stats(void) {
  Log("JIT compiled blocks = %'lu, cache hits = %'lu, executed instructions = %'lu",
      jit_compiled_blocks, jit_cache_hits, jit_executed_instructions);
}

/* ==================== Slow-Path Memory Helpers (Called From Native Code) ==================== */

#if defined(__x86_64__) && defined(__linux__)

static Decode jit_mem_decode;

static inline void jit_sync_store_hash_commit(JitMemoryContext *context) {
#if defined(CONFIG_PERF_OPT_SHARE) && defined(CONFIG_STORE_LOG_HASH)
  if (context->store_hash_ptr > (uint8_t *)1) {
    store_log_hash_fast_commit(context->store_hash_ptr);
    context->store_hash_ptr = NULL;
    context->store_hash_end = NULL;
  }
#else
  (void)context;
#endif
}

static inline void jit_sync_store_hash_refresh(JitMemoryContext *context) {
#ifdef CONFIG_PERF_OPT_SHARE
  if (MUXDEF(CONFIG_STORE_LOG, dynamic_config.enable_store_log, false)) {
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
#else
  (void)context;
#endif
}

enum JitLoadResult jit_slow_load(JitMemoryContext *context, const JitMemDesc *desc,
                                 unsigned budget_before, unsigned len_flags, vaddr_t effective_addr) {
  if (unlikely(!vaddr_read_uses_builtin())) return JIT_LOAD_UNTOUCHED;
  unsigned len = len_flags & 0xffu;
  bool is_signed = (len_flags & JIT_SLOW_SIGNED) != 0;
  bool is_fp = (len_flags & JIT_SLOW_FP) != 0;

  /* Fast L2 JIT-TLB hit for aligned RAM accesses: bypasses vaddr_read/PTW completely. */
  uint8_t *haddr = NULL;
  if (likely((effective_addr & (len - 1u)) == 0) &&
      jit_tlb_l2_lookup(context, effective_addr, false, &haddr)) {
    word_t value = 0;
    switch (len) {
      case 1: { uint8_t  v; memcpy(&v, haddr, 1); value = v; break; }
      case 2: { uint16_t v; memcpy(&v, haddr, 2); value = v; break; }
      case 4: { uint32_t v; memcpy(&v, haddr, 4); value = v; break; }
      case 8: { uint64_t v; memcpy(&v, haddr, 8); value = v; break; }
      default: break;
    }
    if (is_fp) {
      if (len == 4) value |= UINT64_C(0xffffffff00000000);
      *desc->dest_preg = value;
#ifndef CONFIG_FPU_NONE
      mstatus->fs = 3;
#endif
    } else {
      if (is_signed) {
        switch (len) {
          case 1: value = (uint64_t)(int64_t)(int8_t)value; break;
          case 2: value = (uint64_t)(int64_t)(int16_t)value; break;
          case 4: value = (uint64_t)(int64_t)(int32_t)value; break;
          default: break;
        }
      }
      if (desc->dest_preg != &cpu.gpr[0]._64) {
        *desc->dest_preg = value;
      }
    }
    context->last_pc = desc->pc;
    return (budget_before > 1) ? JIT_LOAD_RESUME : JIT_LOAD_STOP;
  }

  /* Commit hash buffer and temporarily account already-retired instructions + fault
   * Decode so a longjmp_exception() inside vaddr_read() observes exact arch state. */
  jit_sync_store_hash_commit(context);
  unsigned native_retired = context->initial_budget - budget_before;
  cpu_exec_account_jit((int64_t)native_retired);
  jit_executed_instructions += native_retired;

  jit_mem_decode.pc = desc->pc;
  jit_mem_decode.snpc = desc->snpc;
  jit_mem_decode.idx_in_bb = 1;
  jit_mem_decode.isa.instr.val = desc->raw_instr;
  cpu_exec_set_jit_fault_decode(&jit_mem_decode);
  IFDEF(CONFIG_PERF_OPT_SHARE, cpu.amo = false; cpu.pbmt = 0; cpu.debug.current_pc = desc->pc; cpu.pc = desc->snpc);

  vaddr_t raw = *desc->src1_preg + desc->imm;
  word_t value = vaddr_read(&jit_mem_decode, raw, (int)len, MMU_TRANSLATE);
  if (is_fp) {
    if (len == 4) value |= UINT64_C(0xffffffff00000000);
    *desc->dest_preg = value;
#ifndef CONFIG_FPU_NONE
    mstatus->fs = 3;
#endif
  } else {
    if (is_signed) {
      switch (len) {
        case 1: value = (uint64_t)(int64_t)(int8_t)value; break;
        case 2: value = (uint64_t)(int64_t)(int16_t)value; break;
        case 4: value = (uint64_t)(int64_t)(int32_t)value; break;
        default: break;
      }
    }
    if (desc->dest_preg != &cpu.gpr[0]._64) {
      *desc->dest_preg = value;
    }
  }
  /* No exception raised: undo temporary accounting (outer dispatch accounts the full
   * chain once), refresh store-hash pointer, and refill JIT-TLB if normal RAM. */
  context->last_pc = desc->pc;
  context->helper_loads++;
  cpu_exec_account_jit(-(int64_t)native_retired);
  jit_executed_instructions -= native_retired;
  jit_sync_store_hash_refresh(context);

  bool refilled = jit_tlb_refill_from_hosttlb(context, effective_addr, false);
  return (budget_before > 1 && refilled) ? JIT_LOAD_RESUME : JIT_LOAD_STOP;
}

enum JitLoadResult jit_slow_store(JitMemoryContext *context, const JitMemDesc *desc,
                                  unsigned budget_before, unsigned len, uint64_t data, vaddr_t effective_addr) {
  if (unlikely(!vaddr_write_uses_builtin())) return JIT_LOAD_UNTOUCHED;

  /* Fast L2 JIT-TLB hit for aligned RAM writes (when full store-log is inactive). */
  uint8_t *haddr = NULL;
  if (likely((effective_addr & (len - 1u)) == 0) &&
      !MUXDEF(CONFIG_STORE_LOG, dynamic_config.enable_store_log, false) &&
      jit_tlb_l2_lookup(context, effective_addr, true, &haddr)) {
    switch (len) {
      case 1: { uint8_t  v = (uint8_t)data;  memcpy(haddr, &v, 1); break; }
      case 2: { uint16_t v = (uint16_t)data; memcpy(haddr, &v, 2); break; }
      case 4: { uint32_t v = (uint32_t)data; memcpy(haddr, &v, 4); break; }
      case 8: { uint64_t v = (uint64_t)data; memcpy(haddr, &v, 8); break; }
      default: break;
    }
#if defined(CONFIG_PERF_OPT_SHARE) && defined(CONFIG_STORE_LOG_HASH)
    if (context->store_hash_ptr > (uint8_t *)1) {
      uint64_t gaddr = (uint64_t)((intptr_t)haddr + context->pmem_guest_bias);
      context->store_hash_ptr = store_log_hash_fast_flush_and_append(
          context->store_hash_ptr, gaddr, data, (int)len);
    }
#endif
    context->last_pc = desc->pc;
    return (budget_before > 1) ? JIT_LOAD_RESUME : JIT_LOAD_STOP;
  }

  jit_sync_store_hash_commit(context);
  unsigned native_retired = context->initial_budget - budget_before;
  cpu_exec_account_jit((int64_t)native_retired);
  jit_executed_instructions += native_retired;

  jit_mem_decode.pc = desc->pc;
  jit_mem_decode.snpc = desc->snpc;
  jit_mem_decode.idx_in_bb = 1;
  jit_mem_decode.isa.instr.val = desc->raw_instr;
  cpu_exec_set_jit_fault_decode(&jit_mem_decode);
  IFDEF(CONFIG_PERF_OPT_SHARE, cpu.amo = false; cpu.pbmt = 0; cpu.debug.current_pc = desc->pc; cpu.pc = desc->snpc);

  vaddr_t raw = *desc->src1_preg + desc->imm;
  vaddr_write(&jit_mem_decode, raw, (int)len, data, MMU_TRANSLATE);
  context->last_pc = desc->pc;
  context->helper_loads++;
  cpu_exec_account_jit(-(int64_t)native_retired);
  jit_executed_instructions -= native_retired;
  jit_sync_store_hash_refresh(context);

  bool refilled = jit_tlb_refill_from_hosttlb(context, effective_addr, true);
  return (budget_before > 1 && refilled) ? JIT_LOAD_RESUME : JIT_LOAD_STOP;
}

/* ==================== Standalone Block Fetcher & Dispatch Loop ==================== */

static Decode jit_decode_buf[JIT_MAX_BLOCK_INSTRS];
static int jit_decode_ids[JIT_MAX_BLOCK_INSTRS];

static const JitBlock *jit_fetch_and_compile(vaddr_t start_pc, uint64_t ctx_space, uint32_t ctx_flags) {
  Decode *buf = jit_decode_buf;
  int *exec_ids = jit_decode_ids;
  size_t count = 0;
  vaddr_t cur_pc = start_pc;
  vaddr_t start_page = start_pc & ~(vaddr_t)PAGE_MASK;

  /* Publish exact fault PC for instruction 0 in case isa_fetch_decode raises IPF/IAF. */
  jit_mem_decode.pc = start_pc;
  jit_mem_decode.snpc = start_pc;
  jit_mem_decode.idx_in_bb = 1;
  cpu_exec_set_jit_fault_decode(&jit_mem_decode);
  IFDEF(CONFIG_PERF_OPT_SHARE, cpu.amo = false; cpu.pbmt = 0; cpu.debug.current_pc = start_pc; cpu.pc = start_pc);

  while (count < JIT_MAX_BLOCK_INSTRS) {
    if (count > 0) {
      /* Never speculatively fetch across a 4 KiB page boundary or potential straddle. */
      if ((cur_pc & ~(vaddr_t)PAGE_MASK) != start_page ||
          (cur_pc & PAGE_MASK) > (PAGE_SIZE - 4u)) {
        break;
      }
    }
    Decode *d = &buf[count];
    d->pc = cur_pc;
    d->snpc = cur_pc;
    int id = isa_fetch_decode(d);
    exec_ids[count] = id;
    count++;
    cur_pc = d->snpc;
    if (d->type != INSTR_TYPE_N) break;
  }

  const JitBlock *blk = NULL;
  if (!jit_x64_compile_block(buf, exec_ids, count, ctx_space, ctx_flags, &blk)) {
    /* Arena or block table full: flush and retry once. */
    jit_x64_flush();
    jit_code_pages_reset();
    jit_verify_reset();
    jit_ctx_reset();
    jit_x64_compile_block(buf, exec_ids, count, ctx_space, ctx_flags, &blk);
  }
  if (blk != NULL && !(blk->span_flags & JIT_NEGATIVE)) {
    size_t run_len = JIT_RUN_LENGTH(blk->span_flags);
    jit_code_pages_record(buf, run_len);
    jit_verify_record(buf, run_len);
  }
  return blk;
}

int jit_try_execute(int *n_remain, bool allow_jit) {
  if (unlikely(!allow_jit || !jit_fast_mode() || *n_remain <= 0)) {
    return 0;
  }
#ifdef CONFIG_TDATA1_MCONTROL6
  if (unlikely(trigger_mcontrol6_active(cpu.TM))) return 0;
#endif
#ifdef CONFIG_RV_CFI
  /* Zicfilp landing-pad tracking (cpu.elp / lpad) is not modeled in native code;
   * fall back to the interpreter while ELP is pending or LPE is enabled. */
  if (unlikely(cpu.elp != ELP_NO_LP_EXPECTED ||
               (cpu.mode == MODE_U ? senvcfg->lpe : menvcfg->lpe))) {
    return 0;
  }
#endif
#ifdef CONFIG_SHARE
  if (unlikely(dynamic_config.debug_difftest || cpu.guided_exec)) return 0;
#endif
  if (unlikely(!jit_exec_initialized)) {
    if (satp->mode == SATP_MODE_BARE || !jit_pc_is_hot(cpu.pc)) return 0;
  } else if (unlikely(!jit_is_enabled)) {
    return 0;
  }

  uint8_t mask_shift;
  uint64_t ctx_space;
  uint32_t ctx_flags;
  void *ibcache;
  uint8_t fs_on = (mstatus->fs != 0) ? 1u : 0u;
  if (likely(jit_exec_initialized &&
             jit_ctx_cached_ver == mmu_ctx_version &&
             jit_ctx_cached_fs == fs_on &&
             jit_ctx_cached_ibcache != NULL)) {
    mask_shift = jit_ctx_cached_mask;
    ctx_space = jit_ctx_cached_space;
    ctx_flags = jit_ctx_cached_flags;
    ibcache = jit_ctx_cached_ibcache;
  } else {
    mask_shift = jit_tlb_current_mask_shift();
    JitMemoryContext probe;
    if (!jit_tlb_prepare_context(&probe, mask_shift)) return 0;
    if (unlikely(!jit_exec_initialized)) jit_init();
    if (unlikely(!jit_is_enabled)) return 0;
    jit_ctx_current(mask_shift, &ctx_space, &ctx_flags);
    ibcache = jit_ctx_cached_ibcache;
  }

  vaddr_t cur_pc = cpu.pc;
  const JitBlock *blk = jit_blk_find(cur_pc, ctx_space, ctx_flags);
  if (blk == NULL) {
    if (!jit_pc_is_hot(cur_pc)) return 0;
  } else if ((blk->span_flags & JIT_NEGATIVE) || blk->entry == NULL ||
             (unsigned)*n_remain < JIT_RUN_LENGTH(blk->span_flags)) {
    return 0;
  }

  JitMemoryContext ctx;
  if (unlikely(!jit_tlb_prepare_context(&ctx, mask_shift))) return 0;
  ctx.ibcache = ibcache;

  bool ran_any = false;

  while (*n_remain > 0) {
    if (blk == NULL) {
      blk = jit_fetch_and_compile(cur_pc, ctx_space, ctx_flags);
      if (blk == NULL) break;
    }
    if ((blk->span_flags & JIT_NEGATIVE) || blk->entry == NULL) {
      break;
    }
    unsigned min_span = JIT_RUN_LENGTH(blk->span_flags);
    if ((unsigned)*n_remain < min_span) {
      break;
    }
    if ((blk->span_flags & JIT_MEMORY_RUN) &&
        (((blk->span_flags & JIT_MEM_MASKED) != 0) != (ctx.mask_shift != 0))) {
      break;
    }

    unsigned chain_budget = (blk->span_flags & JIT_CHAIN_EXIT)
        ? (unsigned)*n_remain : min_span;
    ctx.initial_budget = chain_budget;
    ctx.remaining_budget = chain_budget;
    ctx.helper_loads = 0;
    ctx.last_pc = cur_pc;

    JitChainResult res = jit_run_chain(&ctx, blk->entry, chain_budget, &cpu.gpr[16]._64);
    jit_sync_store_hash_commit(&ctx);

    /* Decode exit protocol: low bit 1 => indirect miss (target_pc | 1); else 3-bit tag. */
    unsigned executed = chain_budget - ctx.remaining_budget;
    unsigned tag = (res.tag_val & 1u) ? JIT_EXIT_INDIRECT : (unsigned)(res.tag_val & 7u);
    vaddr_t next_pc = (tag == JIT_EXIT_INDIRECT) ? (res.tag_val & ~UINT64_C(1)) : res.next_pc;

    if (executed > 0) {
      jit_cache_hits++;
      jit_executed_instructions += executed - ctx.helper_loads;
      cpu_exec_account_jit((int64_t)executed);
      ran_any = true;
    }

    if (unlikely(nemu_state.state != NEMU_RUNNING)) {
      if (tag == JIT_EXIT_NORMAL) IFDEF(CONFIG_PERF_OPT_SHARE, cpu.debug.current_pc = ctx.last_pc);
      cur_pc = next_pc;
      break;
    }
    if (tag == JIT_EXIT_SHORT || tag == JIT_EXIT_INTERP) {
      cur_pc = next_pc;
      break;
    }
    if (tag == JIT_EXIT_PATCH) {
      /* Compile/find target block and backpatch the direct branch edge if cache gen held. */
      JitPatchEdge *edge = (JitPatchEdge *)(uintptr_t)(res.tag_val & ~UINT64_C(7));
      cur_pc = next_pc;
      if (*n_remain > 0) {
        uint32_t gen_before = jit_x64_gen();
        const JitBlock *target = jit_blk_find(cur_pc, ctx_space, ctx_flags);
        if (target == NULL) {
          target = jit_fetch_and_compile(cur_pc, ctx_space, ctx_flags);
        }
        if (target != NULL && !(target->span_flags & JIT_NEGATIVE) &&
            target->chain_entry != NULL) {
          if (jit_x64_gen() == gen_before) {
            jit_patch_edge_entry(edge, target);
          }
          jit_sync_store_hash_refresh(&ctx);
          blk = target;
          continue;
        }
      }
      break;
    }
    if (tag == JIT_EXIT_INDIRECT) {
      /* Compile/find indirect target and populate the active ibcache slot. */
      vaddr_t tail_pc = res.next_pc;
      (void)tail_pc;
      cur_pc = next_pc;
      if (*n_remain <= 0) {
        IFDEF(CONFIG_PERF_OPT_SHARE, cpu.debug.current_pc = tail_pc);
        break;
      }
      const JitBlock *target = jit_blk_find(cur_pc, ctx_space, ctx_flags);
      if (target == NULL) {
        target = jit_fetch_and_compile(cur_pc, ctx_space, ctx_flags);
      }
      if (target != NULL && !(target->span_flags & JIT_NEGATIVE) &&
          target->chain_entry != NULL) {
        jit_ibcache_fill_entry(ibcache, cur_pc, target, ctx.mask_shift != 0);
        jit_sync_store_hash_refresh(&ctx);
        blk = target;
        continue;
      }
      break;
    }

    /* JIT_EXIT_NORMAL */
    cur_pc = next_pc;
    if (*n_remain <= 0) {
      IFDEF(CONFIG_PERF_OPT_SHARE, cpu.debug.current_pc = ctx.last_pc);
      break;
    }
    if (executed == 0) break;
    jit_sync_store_hash_refresh(&ctx);
    blk = jit_blk_find(cur_pc, ctx_space, ctx_flags);
  }

  cpu.pc = cur_pc;
  IFDEF(CONFIG_SHARE, if (ran_any) csr_difftest_mark_dirty());
  return ran_any ? 1 : 0;
}

#else

int jit_try_execute(int *n_remain, bool allow_jit) {
  (void)n_remain; (void)allow_jit;
  return 0;
}

#endif
#endif
