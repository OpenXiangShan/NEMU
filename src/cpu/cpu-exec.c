/***************************************************************************************
 * Copyright (c) 2014-2021 Zihao Yu, Nanjing University
 * Copyright (c) 2020-2022 Institute of Computing Technology, Chinese Academy of
 *Sciences
 *
 * NEMU is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan
 *PSL v2. You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 *
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 *KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 *NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 *
 * See the Mulan PSL v2 for more details.
 ***************************************************************************************/

#include <cpu/cpu.h>
#include <cpu/exec.h>
#include <cpu/jit.h>
#include <cpu/difftest.h>
#include <cpu/decode.h>
#include <cpu/instr_stat.h>
#include <ame/event.h>
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include <ame/mstore.h>
#endif
#include <memory/host-tlb.h>
#include <isa-all-instr.h>
#include <locale.h>
#include <limits.h>
#include <setjmp.h>
#include <unistd.h>
#include <generated/autoconf.h>
#ifdef CONFIG_RV_CFI
#include "../isa/riscv64/local-include/intr.h"
#endif
#include <profiling/profiling_control.h>
#include <checkpoint/semantic_point.h>
#include "../local-include/trigger.h"
#include "../local-include/aia.h"
#include "macro.h"

/* The assembly code of instructions executed is only output to the screen
 * when the number of instructions executed is less than this value.
 * This is useful when you use the `si' command.
 * You can modify this value as you want.
 */
#define MAX_INSTR_TO_PRINT 10
#ifndef CONFIG_SHARE
#define BATCH_SIZE 65536
#else
#define BATCH_SIZE 1
#endif

CPU_state cpu = {};

// Global number of guest instructions
uint64_t g_nr_guest_instr = 0;
// Note: Always use get_abs_instr_count() to get the instr count
// In BY_BB mode, g_nr_guest_instr is updated in update_instr_cnt().
// In BY_INSTR mode, g_nr_guest_instr is updated in execute().

uint64_t g_nr_vst = 0, g_nr_vst_unit = 0, g_nr_vst_unit_optimized = 0;
static uint64_t g_timer = 0; // unit: us
static bool g_print_step = false;
const rtlreg_t rzero = 0;
rtlreg_t tmp_reg[4];

static uint64_t n_remain_total; // instructions remaining in cpu_exec()
static int n_remain;            // instructions remaining in execute()
static int n_batch;             // instructions that execute() plans to batch
// Note: In BY_BB mode, n_remain and n_batch are used in instuction counting calculating.
// Note: n_remain is setup and mainly updated in execute(), but it is also updated after longjmp from execute().
// Note: n_remain and n_batch is cleared in update_instr_cnt() to avoid duplicate updating of g_nr_guest_instr.
#ifdef CONFIG_INSTR_CNT_BY_BB
  static int instr_count_bb_unsettled = 0;  // unsettled number of instruction when BATCH ends but BB does not end.
#endif

// Note for BY_BB mode:
// - g_nr_guest_instr provides BATCH-level instr-count.
// - n_remain and n_batch provide BB-level instr-count.
// - s->idx_in_bb provides INSTR-level instr-count.
// - instr_count_bb_unsettled handles special case where BATCH is end but BB is not end.

Decode *prev_s;

#ifdef CONFIG_DEBUG
static inline void debug_hook(vaddr_t pc, const char *asmbuf) {
  Logti("%s", asmbuf);
  if (g_print_step) {
    puts(asmbuf);
  }

  void scan_watchpoint(vaddr_t pc);
  scan_watchpoint(pc);
}
#endif


void save_globals(Decode *s) {
#if defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE)
  prev_s = s;
#endif
}

// Get the number of executed instructions:
// Two function is provided: get_abs_instr_count() and get_abs_instr_count_csr()
// For INSTR-level (INSTR_CNT_BY_INSTR), there is no different between two function.
// For BB-level (INSTR_CNT_BY_BB):
//  - get_abs_instr_count() returns bb-level instruction counts, and can be used everywhere.
//  - get_abs_instr_count_csr() returns instr-level instruction counts, and should only be used during instrcution execution.

// The integration of these two functions is challenging due to the following issue:
//   After one basic block ends, idx_in_bb is settled into n_remain, but s->idx_in_bb could not be clear.
//   As a result, get_abs_instr_count_csr() will return an incorrect value with a duplicate size of bb.

// This function returns the number of executed instructions. The accuracy depens on config.
// This is widely used for profiling, timer and so on.
// Refer to the comment above for more technical details.
uint64_t get_abs_instr_count() {
#if defined(CONFIG_INSTR_CNT_BY_BB)
  // BB-level
  uint32_t n_executed = n_batch - n_remain;
  return n_executed + g_nr_guest_instr;
#elif defined(CONFIG_INSTR_CNT_BY_INSTR)
  // INSTR-level
  return g_nr_guest_instr;
#else // CONFIG_INSTR_CNT_DISABLED
  return 0;
#endif
}

// This function returns the number of executed instructions. The accuracy is always instruction.
// This is only used in CSR read & write, for basic counters (mcycle, minstret, cycle, instret)
// Refer to the comment above for more technical details.
uint64_t get_abs_instr_count_csr() {
#if defined(CONFIG_INSTR_CNT_BY_BB)
  return get_abs_instr_count() + prev_s->idx_in_bb - 1;
  // s of this instruction is saved into prev_s, in EHelper of csrrw/csrrs/csrrc.
#elif defined(CONFIG_INSTR_CNT_BY_INSTR)
  // INSTR-level
  return g_nr_guest_instr;
#else // CONFIG_INSTR_CNT_DISABLED
  return 0;
#endif
}

static void update_instr_cnt() {
#ifdef CONFIG_ENABLE_INSTR_CNT
  uint32_t n_executed = n_batch - n_remain;

  // clear n_batch and n_remain to avoid duplicate updates.
  n_batch = 0;
  n_remain = 0;

  if (n_remain_total != -1) {
    // update n_remain_total, While preventing n_remain_total from becoming negative.
    n_remain_total -= MIN_OF(n_remain_total, n_executed);
  }

  // update g_nr_guest_instr, only if instr count is by bb.
  IFDEF(CONFIG_INSTR_CNT_BY_BB, g_nr_guest_instr += n_executed);
#endif // CONFIG_ENABLE_INSTR_CNT
}

static inline void update_instr_cnt_after_execute() {
#if defined(CONFIG_SHARE) && !defined(CONFIG_LIGHTQS) && \
    defined(CONFIG_INSTR_CNT_BY_INSTR)
  if (!ref_is_fast()) {
    // The single-step shared path has no generic batch delta left to settle.
    n_batch = 0;
    n_remain = 0;
    n_remain_total = 0;
    return;
  }
#endif
  update_instr_cnt();
}

void monitor_statistic() {
  setlocale(LC_NUMERIC, "");
  Log("host time spent = %'ld us", g_timer);
#ifdef CONFIG_ENABLE_INSTR_CNT
  Log("total guest instructions = %'ld", g_nr_guest_instr);
#ifdef CONFIG_INSTR_CNT_BY_CATEGORY
  char instr_stat_buf[1024];
  instr_stat_format(instr_stat_buf, sizeof(instr_stat_buf));
  Log("%s", instr_stat_buf);
#endif
  Log("vst count = %'ld, vst unit count = %'ld, vst unit optimized count = %'ld",
      g_nr_vst, g_nr_vst_unit, g_nr_vst_unit_optimized);
  IFDEF(CONFIG_RISCV_JIT, jit_log_stats());
  if (g_timer > 0)
    Log("simulation frequency = %'ld instr/s",
        g_nr_guest_instr * 1000000 / g_timer);
  else
    Log("Finish running in less than 1 us and can not calculate the simulation "
        "frequency");
#else
  Log("Instruction counting is disabled.");
#endif
  fflush(stdout);
}

static word_t g_ex_cause = 0;
static int g_sys_state_flag = 0;

void set_sys_state_flag(int flag) { g_sys_state_flag |= flag; }

void mmu_tlb_flush(vaddr_t vaddr) {
  hosttlb_flush(vaddr);
  isa_mmu_tlb_flush();
  IFDEF(CONFIG_RISCV_JIT, jit_on_tlb_flush(vaddr));
  set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
}

#ifdef CONFIG_RISCV_JIT
void mmu_tlb_flush_satp(vaddr_t vaddr) {
  hosttlb_flush(vaddr);
  isa_mmu_tlb_flush();
  jit_on_satp_write();
  set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
}
#endif

#ifdef CONFIG_RVH
void mmu_tlb_flush_host(vaddr_t vaddr) {
  hosttlb_flush(vaddr);
  isa_mmu_tlb_flush_host();
  IFDEF(CONFIG_RISCV_JIT, jit_on_tlb_flush(vaddr));
  set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
}

void mmu_tlb_flush_guest_vvma(vaddr_t vaddr) {
  isa_mmu_tlb_flush_guest_vvma();
  IFDEF(CONFIG_RISCV_JIT, jit_on_tlb_flush(vaddr));
  (void)vaddr;
  set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
}

void mmu_tlb_flush_guest_gvma(vaddr_t vaddr) {
  isa_mmu_tlb_flush_guest_gvma();
  IFDEF(CONFIG_RISCV_JIT, jit_on_tlb_flush(vaddr));
  (void)vaddr;
  set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
}
#endif

#ifdef CONFIG_RISCV_JIT
void cpu_exec_set_jit_fault_decode(Decode *s) {
  prev_s = s;
}

void cpu_exec_account_jit(int64_t retired) {
  n_remain -= (int)retired;
  IFDEF(CONFIG_INSTR_CNT_BY_INSTR, g_nr_guest_instr += (uint64_t)retired);
}
#endif

jmp_buf context_stack[CONTEXT_STACK_SIZE] = {};
int context_idx = -1;

void pop_context() {
  if (context_idx < 0) {
    panic("Unexcepted exeception context idx = %d", context_idx);
  }
  context_idx--;
}

_Noreturn void longjmp_context(int cause) {
  Loge("Longjmp to jbuf_exec with cause: %i", cause);
  if (context_idx < 0) {
    panic("Unexcepted exeception context idx = %d", context_idx);
  }
  longjmp(context_stack[context_idx], cause);
}

_Noreturn void longjmp_exception(int ex_cause) {
  if (context_idx == 0) {
    // context_idx == 0 means only the execute loop context saved.
  #ifdef CONFIG_GUIDED_EXEC
    cpu.guided_exec = false;
  #endif
    g_ex_cause = ex_cause;
    Loge("longjmp_context(NEMU_EXEC_EXCEPTION)");
    longjmp_context(NEMU_EXEC_EXCEPTION);
  } else {
    // For other condition, we should pass parameter ex_cause to longjmp
    longjmp_context(ex_cause);
  }
}

#ifdef CONFIG_RV_CFI_DEBUG
const char *riscv64_cfi_op;

static void cfi_log_fault(const Decode *s, word_t cause) {
  const char *op = riscv64_cfi_op;
  riscv64_cfi_op = NULL;
  word_t tval = cpu.trapInfo.tval;

  if (cause == EX_SWC) {
    if (tval == SHADOW_STACK_FAULT || tval == LANDING_PAD_FAULT) {
      CFI_LOG(s, "fault", "cause=%lu tval=" FMT_WORD " (%s)", cause, tval,
          tval == SHADOW_STACK_FAULT ? "SHADOW_STACK_FAULT" : "LANDING_PAD_FAULT");
    }
    return;
  }
  if (!op) return;

  const char *name;
  switch (cause) {
    case EX_SAM:  name = "store/AMO address misaligned"; break;
    case EX_SAF:  name = "store/AMO access fault"; break;
    case EX_SPF:  name = "store/AMO page fault"; break;
    case EX_SGPF: name = "store/AMO guest-page fault"; break;
    case EX_HWE:  name = "hardware error"; break;
    case EX_II:   name = "illegal instruction"; break;
    case EX_VI:   name = "virtual instruction"; break;
    default: return;
  }
  if (cause == EX_II || cause == EX_VI) tval = MUXDEF(CONFIG_TVAL_EX_II, cpu.instr, 0);
  CFI_LOG(s, "fault", "cause=%lu tval=" FMT_WORD " (%s) op=%s", cause, tval, name, op);
}
#endif

#ifdef CONFIG_RV_CFI
// Use the decoded bytes so a 16-bit instruction at a page boundary does not
// access the next page when checking for a landing pad.
static inline void check_decoded_landing_pad(const Decode *s) {
  if ((s->isa.instr.val & MASK_LPAD) != MATCH_LPAD) {
    CFI_LOG(s, "fail", "expected LPAD at indirect branch target");
    riscv64_raise_software_check(LANDING_PAD_FAULT);
  }
}
#endif

#if defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE)
static bool manual_cpt_quit = false;
#define FILL_EXEC_TABLE(name) [concat(EXEC_ID_, name)] = &&concat(exec_, name),
#define FILL_ICOUNT_EXEC_TABLE(name) [concat(EXEC_ID_, name)] = &&concat(icount_exec_, name),

// this rtl_j() is only used in PERF_OPT
#define rtl_j(s, target)                                                       \
  do {                                                                         \
    /* Settle instruction counting for the last bb. */                         \
    IFDEF(CONFIG_INSTR_CNT_BY_BB, n_remain -= s->idx_in_bb);                   \
    s = s->tnext;                                                              \
    goto end_of_bb;                                                            \
  } while (0)

// this rtl_jr() is only used in PERF_OPT
#define rtl_jr(s, target)                                                      \
  do {                                                                         \
    /* Settle instruction counting for the last bb. */                         \
    IFDEF(CONFIG_INSTR_CNT_BY_BB, n_remain -= s->idx_in_bb);                   \
    s = jr_fetch(s, *(target));                                                \
    goto end_of_bb;                                                            \
  } while (0)

// this rtl_jrelop() is only used in PERF_OPT
#define rtl_jrelop(s, relop, src1, src2, target)                               \
  do {                                                                         \
    /* Settle instruction counting for the last bb. */                         \
    IFDEF(CONFIG_INSTR_CNT_BY_BB, n_remain -= s->idx_in_bb);                   \
    if (interpret_relop(relop, *src1, *src2)) {                                \
      s = s->tnext;                                                            \
    } else                                                                     \
      s = s->ntnext;                                                           \
    goto end_of_bb;                                                            \
  } while (0)

#define rtl_priv_next(s)                                                       \
  do {                                                                         \
    if (g_sys_state_flag) {                                                    \
      if (g_sys_state_flag & SYS_STATE_FLUSH_TCACHE) {                         \
        Decode *executed_s = s; /* save the executed instruction */            \
        /* Settle instruction counting for the unended bb. */                  \
        IFDEF(CONFIG_INSTR_CNT_BY_BB, n_remain -= s->idx_in_bb);               \
        s = tcache_handle_flush(s->snpc);                                      \
        save_globals(executed_s);                                              \
      } else if (MUXDEF(CONFIG_RISCV_JIT, tcache_in_jit_icache(s), false)) {   \
        Decode *executed_s = s;                                                \
        IFDEF(CONFIG_INSTR_CNT_BY_BB, n_remain -= s->idx_in_bb);               \
        s = tcache_park_pc(s->snpc);                                           \
        save_globals(executed_s);                                              \
      } else {                                                                 \
        /* BB has not end, but BATCH is about to end. */                       \
        /* Record unsettled instruction number for feature flush. */           \
        IFDEF(CONFIG_INSTR_CNT_BY_BB, instr_count_bb_unsettled = s->idx_in_bb);\
        s = s + 1;                                                             \
      }                                                                        \
      g_sys_state_flag = 0;                                                    \
      goto end_of_loop;                                                        \
    }                                                                          \
  } while (0)

#define rtl_priv_jr(s, target)                                                 \
  do {                                                                         \
    Decode *executed_s = s;                                                    \
    /* Settle instruction counting for the last bb. */                         \
    IFDEF(CONFIG_INSTR_CNT_BY_BB, n_remain -= s->idx_in_bb);                   \
    profile_control_exit = true;                                               \
    s = jr_fetch(s, *(target));                                                \
    if (g_sys_state_flag) {                                                    \
      if (g_sys_state_flag & SYS_STATE_FLUSH_TCACHE) {                         \
        s = tcache_handle_flush(s->pc);                                        \
        save_globals(executed_s);                                              \
      }                                                                        \
      g_sys_state_flag = 0;                                                    \
    }                                                                          \
    goto end_of_loop;                                                          \
  } while (0)

static const void **g_exec_table;

Decode *tcache_jr_fetch(Decode *s, vaddr_t jpc);
Decode *tcache_decode(Decode *s);
void tcache_handle_exception(vaddr_t jpc);
Decode *tcache_handle_flush(vaddr_t snpc);
Decode *tcache_init(const void *decode_entry, vaddr_t reset_vector);

static inline Decode *jr_fetch(Decode *s, vaddr_t target) {
  if (likely(s->tnext->pc == target))
    return s->tnext;
  if (likely(s->ntnext->pc == target))
    return s->ntnext;
  return tcache_jr_fetch(s, target);
}

static inline void debug_difftest(Decode *_this, Decode *next) {
  IFDEF(CONFIG_IQUEUE, iqueue_commit(_this->pc, (void *)&_this->isa.instr.val,
                                     _this->snpc - _this->pc));
  IFDEF(CONFIG_DEBUG, debug_hook(_this->pc, _this->logbuf));
  IFDEF(CONFIG_DIFFTEST, save_globals(next));
  IFDEF(CONFIG_DIFFTEST, cpu.pc = next->pc);
  IFDEF(CONFIG_DIFFTEST, difftest_step(_this->pc, next->pc));
}

#ifndef CONFIG_PERF_OPT_SHARE
uint64_t per_bb_profile(Decode *prev_s, Decode *s) {
  // Publish the completed control instruction before checkpoint/profile hooks.
  IFDEF(CONFIG_TDATA1_ICOUNT, trigger_icount_retire(cpu.TM));


  // checkpoint_icount_base is set from nemu_trap.
  // Profiling and checkpointing use this as the starting point for instruction counting.
  uint64_t abs_inst_count = get_abs_instr_count() - checkpoint_icount_base;
  bool workload_ready = workload_loaded || donot_skip_boot;
  // workload_loaded set from nemu_trap
  //
  if (workload_ready && enable_semantic_point_cpt()) {
    semantic_point_profile(prev_s->pc, true, abs_inst_count);
    semantic_point_profile(s->pc, false, abs_inst_count);
  }

  if (workload_ready && profiling_state == SimpointProfiling) {
    simpoint_profiling_bb(prev_s->pc, s->pc, abs_inst_count);
  }

  if (!workload_ready || checkpoint_state == NoCheckpoint) {
    return abs_inst_count;
  }

  //umod or not set force m mod
  extern bool able_to_take_cpt();
  bool able_to_take = able_to_take_cpt() || force_cpt_mmode;
  if (!able_to_take) {
    return abs_inst_count;
  }

  switch (checkpoint_state) {
  case NoCheckpoint:
    return abs_inst_count;
  case ManualOneShotCheckpointing:
    if (recvd_manual_oneshot_cpt && !manual_cpt_quit) {
      break;
    } else {
      return abs_inst_count;
    }
  case ManualUniformCheckpointing:
    if (recvd_manual_uniform_cpt) {
      break;
    } else {
      return abs_inst_count;
    }
  case UniformCheckpointing:
      break;
  case SimpointCheckpointing:
      break;
  case SemanticCheckpointing:
      break;
  case CheckpointOnNEMUTrap:
      break;
  }

  cpu.pc = s->pc;

  extern bool try_take_cpt(uint64_t icount);
  bool taken = try_take_cpt(abs_inst_count);
  if (taken) {
    Log("Have taken checkpoint on pc 0x%lx", s->pc);
    if (checkpoint_state == SemanticCheckpointing || recvd_manual_oneshot_cpt || checkpoint_state == CheckpointOnNEMUTrap) {
      Log("Quit after taken manual cpt\n");
      nemu_state.state = NEMU_QUIT;
      manual_cpt_quit = true;
    }
  }
  return abs_inst_count;
}
#endif // CONFIG_PERF_OPT_SHARE

#ifdef CONFIG_RISCV_JIT
static __attribute__((noinline)) Decode *cpu_exec_try_jit(Decode *s, bool jit_allow, bool *exhausted) {
  cpu.pc = s->pc;
  int jit_rc = jit_try_execute(&n_remain, jit_allow);
  if (jit_rc == 1) {
    if (unlikely(n_remain <= 0)) {
      save_globals(tcache_park_pc(cpu.pc));
      *exhausted = true;
      return s;
    }
    if (unlikely(g_sys_state_flag & SYS_STATE_FLUSH_TCACHE)) {
      s = tcache_handle_flush(cpu.pc);
      g_sys_state_flag &= ~SYS_STATE_FLUSH_TCACHE;
    } else if (s->pc != cpu.pc || tcache_is_jit_icache_next(s)) {
      s = tcache_enter_pc(cpu.pc);
    }
  } else if (tcache_is_jit_icache_next(s)) {
    tcache_mark_jit_icache_multi_neg(s);
    s = tcache_enter_pc(cpu.pc);
  }
  return s;
}
#endif

static void execute(int n) {
  Logtb("execute() Will execute %i instrs\n", n);
  n_remain = n;
  // Note: n_remain in PERF_OPT execute may be less than 0, as it is only computed at end of basic block.
  // Note: n is no longer used below, use n_remain instead.
  // NEMU could longjmp out of execute(), so return value makes no sense.
  IFDEF(CONFIG_INSTR_CNT_BY_BB, instr_count_bb_unsettled = 0);

  // Select dispatch once per batch. The table supplies handlers for decoded
  // instructions, while decode_entry handles entries that still need decoding.
  static const void *normal_exec_table[TOTAL_INSTR] = {
      MAP(INSTR_LIST, FILL_EXEC_TABLE)
  };
  const void **exec_table = normal_exec_table;
  const void *decode_entry = &&exec_nemu_decode;
#ifdef CONFIG_TDATA1_ICOUNT
  static const void *icount_exec_table[TOTAL_INSTR] = {
      MAP(INSTR_LIST, FILL_ICOUNT_EXEC_TABLE)
  };
  // A cache-full retry can enter a new batch with its snapshot already taken.
  bool icount_started = cpu.TM->icount_inflight;
  // Use counting entries for an in-flight snapshot or an armed icount slot
  // (nonzero count or pending breakpoint). Pair the table with its decode entry.
  const bool use_icount_dispatch = icount_started || trigger_icount_active(cpu.TM);
  if (use_icount_dispatch) {
    exec_table = icount_exec_table;
    decode_entry = &&icount_exec_nemu_decode;
  }
#elif defined(CONFIG_RV_CFI)
  // Select the normal path for the landing-pad check below.
  const bool use_icount_dispatch = false;
#endif

  Decode *s = prev_s;
  // On first use or a table switch, discard cached handler addresses and
  // restart at cpu.pc with the selected decode entry.
  if (unlikely(g_exec_table != exec_table)) {
    s = tcache_init(decode_entry, cpu.pc);
    // A null table marks the first batch, when the host TLB is initialized.
    IFDEF(CONFIG_MODE_SYSTEM, if (g_exec_table == NULL) hosttlb_init());
    g_exec_table = exec_table;
  }
#ifdef CONFIG_PERF_OPT_SHARE
  else if (unlikely(s->pc != cpu.pc || (g_sys_state_flag & SYS_STATE_FLUSH_TCACHE) ||
                    MUXDEF(CONFIG_RISCV_JIT, tcache_in_jit_icache(s), false))) {
    s = tcache_handle_flush(cpu.pc);
    g_sys_state_flag &= ~SYS_STATE_FLUSH_TCACHE;
  }
#endif

  __attribute__((unused)) Decode *this_s = NULL;
  __attribute__((unused)) bool profile_control_exit = false;
#ifndef CONFIG_PERF_OPT_SHARE
  const bool per_bb_profile_active =
    profiling_state != NoProfiling || checkpoint_state != NoCheckpoint;
#else
  const bool per_bb_profile_active = false;
#endif

  // main loop
#ifdef CONFIG_RISCV_JIT
  const bool jit_allow = !per_bb_profile_active &&
                         !MUXDEF(CONFIG_TDATA1_ICOUNT, use_icount_dispatch, false);
  if (unlikely(cpu.mode < MODE_M && jit_allow && tcache_is_running())) {
    bool jit_exhausted = false;
    s = cpu_exec_try_jit(s, jit_allow, &jit_exhausted);
    if (jit_exhausted) return;
  }
#endif
  while (true) {
    IFDEF(CONFIG_RV_CFI_DEBUG, riscv64_cfi_op = NULL);
#ifdef CONFIG_PERF_OPT_SHARE
    cpu.amo = false;
    cpu.pbmt = 0;
    cpu.debug.current_pc = s->pc;
    cpu.pc = s->snpc;
#endif
#if defined(CONFIG_DEBUG) || defined(CONFIG_DIFFTEST) || defined(CONFIG_IQUEUE) || defined(CONFIG_INSTR_CNT_BY_CATEGORY) || defined(CONFIG_PERF_OPT_SHARE)
    this_s = s;
#endif
    __attribute__((unused)) rtlreg_t ls0, ls1, ls2;
#ifdef CONFIG_RV_CFI
    // Fetch must succeed first. The counting entries also check icount first.
    if (unlikely(cpu.elp == ELP_LP_EXPECTED) && !use_icount_dispatch && s->EHelper != &&exec_nemu_decode) {
      check_decoded_landing_pad(s);
    }
#endif

    goto *(s->EHelper);

#undef s0
#undef s1
#undef s2
#define s0 &ls0
#define s1 &ls1
#define s2 &ls2

#include "isa-exec.h"

    def_EHelper(nemu_decode) {
#ifdef CONFIG_RISCV_JIT
      if (unlikely(tcache_is_jit_icache_next(s))) {
        IFDEF(CONFIG_INSTR_CNT_BY_BB, n_remain -= (s - 1)->idx_in_bb);
        if (unlikely(n_remain <= 0)) {
          save_globals(tcache_park_pc(s->pc));
          return;
        }
        if (likely(cpu.mode < MODE_M && jit_allow)) {
          bool jit_exhausted = false;
          s = cpu_exec_try_jit(s, jit_allow, &jit_exhausted);
          if (jit_exhausted) return;
        } else {
          s = tcache_park_pc(s->pc);
        }
        continue;
      }
#endif
      s = tcache_decode(s);
      continue;
    }

  end_of_bb:
    // Here is per bb action.
    // When jump or branch happens, it will goto here.

    // Exit the execute() loop after certain basic blocks, even if instr count is disabled.
    IFDEF(CONFIG_INSTR_CNT_DISABLED, n_remain -= 1);

#ifndef CONFIG_PERF_OPT_SHARE
    if (unlikely(per_bb_profile_active)) {
      uint64_t abs_inst_count = per_bb_profile(prev_s, s);
      Logtb("prev pc = 0x%lx, pc = 0x%lx", prev_s->pc, s->pc);
      Logtb("Executed %ld instructions in total, pc: 0x%lx\n",
            (int64_t)abs_inst_count, prev_s->pc);
    }
    if (unlikely(per_bb_profile_active && manual_cpt_quit)) {
      Log("unlikely(manual_cpt_quit)=%ld, manual_cpt_quit=%d",
          unlikely(manual_cpt_quit), manual_cpt_quit);
    }

#endif
    if (unlikely(n_remain <= 0)) {
      /* The old is_ctrl flag remained set until end_of_loop, publishing this
       * boundary twice when a control-flow BB exhausted the execute batch. */
      profile_control_exit = per_bb_profile_active;
      // goto end_of_loop;
      break;
    }
    if (unlikely(per_bb_profile_active && manual_cpt_quit)) {
      profile_control_exit = true;
      // goto end_of_loop;
      break;
    }
#ifdef CONFIG_RISCV_JIT
    if (unlikely(cpu.mode < MODE_M && jit_allow)) {
      IFDEF(CONFIG_INSTR_CNT_BY_CATEGORY, instr_stat_count(this_s->instr_stat_category));
      IFDEF(CONFIG_INSTR_CNT_BY_INSTR, g_nr_guest_instr += 1);
      IFDEF(CONFIG_INSTR_CNT_BY_INSTR, n_remain -= 1);
      save_globals(s);
#if defined(CONFIG_PERF_OPT_SHARE) && defined(CONFIG_INSTR_CNT_BY_INSTR)
      if (unlikely(n_remain <= 0)) return;
#endif
      bool jit_exhausted = false;
      s = cpu_exec_try_jit(s, jit_allow, &jit_exhausted);
      if (jit_exhausted) return;
      continue;
    }
#endif

    def_finish();
#if defined(CONFIG_TDATA1_ICOUNT) && (defined(CONFIG_SHARE) || defined(CONFIG_DIFFTEST))
    // The caller and difftest observe the retired count at this boundary.
    trigger_icount_retire(cpu.TM);
#endif
    // Here is per inst action.
    // Most of executed instruction (except some priv instructions) will goto here.
    // Don't put Log here to improve performance

    Logti("prev pc = 0x%lx, pc = 0x%lx", prev_s->pc, s->pc);

    IFDEF(CONFIG_INSTR_CNT_BY_CATEGORY, instr_stat_count(this_s->instr_stat_category));
    IFDEF(CONFIG_INSTR_CNT_BY_INSTR, g_nr_guest_instr += 1);
    IFDEF(CONFIG_INSTR_CNT_BY_INSTR, n_remain -= 1);

    save_globals(s);
    debug_difftest(this_s, s);
#if defined(CONFIG_PERF_OPT_SHARE) && defined(CONFIG_INSTR_CNT_BY_INSTR)
    if (unlikely(n_remain <= 0)) {
      IFDEF(CONFIG_RISCV_JIT,
            if (unlikely(tcache_in_jit_icache(s))) save_globals(tcache_park_pc(s->pc)));
      return;
    }
#endif
#ifdef CONFIG_TDATA1_ICOUNT
    // Return to the dispatch loop at the end of the shared instruction path.
    continue;

    // Generate one target for each instruction in the counting dispatch table.
    // Each target saves the normal helper's address and jumps to icount_begin.
    // Keep these labels after the ordinary path to preserve its code layout.
    const void *icount_helper;
#define ICOUNT_ENTRY(name) \
  concat(icount_exec_, name): IFNDEF(CONFIG_CC_CLANG, __attribute__((cold))); \
  icount_helper = &&concat(exec_, name); \
  goto icount_begin;
    MAP(INSTR_LIST, ICOUNT_ENTRY)
#undef ICOUNT_ENTRY

  icount_exec_nemu_decode:
    // Settle the previous instruction before decode can start a new event.
    if (!icount_started) trigger_icount_retire(cpu.TM);
    s = tcache_decode(s);
    // Fresh decode checks icount before fetching. Carry any snapshot it took
    // into the decoded instruction's counting entry.
    icount_started = cpu.TM->icount_inflight;
    continue;

  icount_begin:
    // Preserve the current snapshot if decode or a cache-full retry already
    // started it. Otherwise settle the previous instruction here.
    if (!icount_started) trigger_icount_retire(cpu.TM);
    icount_started = false;
    // Publish the current PC and decode context for either exception path.
    save_globals(s);
    // Deliver a pending icount breakpoint before checking the landing pad.
    trigger_icount_check(cpu.TM);
    IFDEF(CONFIG_RV_CFI, if (unlikely(cpu.elp == ELP_LP_EXPECTED)) check_decoded_landing_pad(s));
    goto *icount_helper;
#endif
  }

end_of_loop:
  IFDEF(CONFIG_TDATA1_ICOUNT, trigger_icount_retire(cpu.TM));
  // Here is per loop action and some priv instruction action.
  // If end_of_bb and n_remain <= 0, it will goto here.
  // Most of priv instruction (using rtl_priv_jr() or rtl_priv_next()) will goto here.

  // Settle instruction counting for the last instruction:
  // - If it is end_of_bb and n_remain < 0, it will goto here without "per inst action".
  // - If it is priv instruction, it will goto here without "per inst action".
  IFDEF(CONFIG_INSTR_CNT_BY_CATEGORY, instr_stat_count(this_s->instr_stat_category));
  IFDEF(CONFIG_INSTR_CNT_BY_INSTR, g_nr_guest_instr += 1);
  IFDEF(CONFIG_INSTR_CNT_BY_INSTR, n_remain -= 1);
  // g_nr_guest_instr_temp += 1;

  Logti("end_of_loop: prev pc = 0x%lx, pc = 0x%lx", prev_s->pc, s->pc);
  Loge("total insts: %'lu, execute remain: %'d", get_abs_instr_count(), n_remain);

#ifndef CONFIG_PERF_OPT_SHARE
  if (profile_control_exit && unlikely(per_bb_profile_active)) {
    per_bb_profile(prev_s, s);
  }
#endif

  if (unlikely(per_bb_profile_active && manual_cpt_quit)) {
    Log("unlikely(manual_cpt_quit)=%ld, manual_cpt_quit=%d",
        unlikely(manual_cpt_quit), manual_cpt_quit);
  }

  debug_difftest(this_s, s);
  save_globals(s);
}
#else // CONFIG_PERF_OPT || CONFIG_PERF_OPT_SHARE
#define FILL_EXEC_TABLE(name) [concat(EXEC_ID_, name)] = concat(exec_, name),

#define rtl_priv_next(s)
#define rtl_priv_jr(s, target) rtl_jr(s, target)

#include "isa-exec.h"
static const void *g_exec_table[TOTAL_INSTR] = {
    MAP(INSTR_LIST, FILL_EXEC_TABLE)};

#ifdef CONFIG_LIGHTQS

uint64_t stable_log_begin, spec_log_begin;

extern int ifetch_mmu_state;
extern int data_mmu_state;
struct lightqs_reg_ss reg_ss, spec_reg_ss;
void csr_writeback();
void csr_prepare();

void lightqs_take_reg_snapshot() {
  csr_prepare();
  reg_ss.br_cnt = br_log_get_count();
  reg_ss.inst_cnt = g_nr_guest_instr;
#ifdef CONFIG_LIGHTQS_DEBUG
  printf("current g instr cnt = %lu\n", g_nr_guest_instr);
#endif // CONFIG_LIGHTQS_DEBUG
  reg_ss.pc = cpu.pc;
  reg_ss.mstatus = cpu.mstatus;
  reg_ss.mcause = cpu.mcause;
  reg_ss.mepc = cpu.mepc;
  reg_ss.sstatus = cpu.sstatus;
  reg_ss.scause = cpu.scause;
  reg_ss.sepc = cpu.sepc;
  reg_ss.satp = cpu.satp;
  #ifdef CONFIG_RV_MBMC
  reg_ss.mbmc = cpu.mbmc;
  #endif
  #ifdef CONFIG_RV_MPT_CHECK
  reg_ss.mmpt = cpu.mmpt;
  #endif
  reg_ss.mip = cpu.mip;
  reg_ss.mie = cpu.mie;
  reg_ss.mscratch = cpu.mscratch;
  reg_ss.sscratch = cpu.sscratch;
  reg_ss.medeleg = cpu.medeleg;
  reg_ss.mideleg = cpu.mideleg;
  reg_ss.mtval = cpu.mtval;
  reg_ss.stval = cpu.stval;
  reg_ss.mtvec = cpu.mtvec;
  reg_ss.stvec = cpu.stvec;
#ifdef CONFIG_RV_CFI
  reg_ss.ssp = cpu.ssp;
  reg_ss.elp = cpu.elp;
#endif
  reg_ss.mode = cpu.mode;
  reg_ss.lr_addr = cpu.lr_addr;
  reg_ss.lr_valid = cpu.lr_valid;
  reg_ss.ifetch_mmu_state = ifetch_mmu_state;
  reg_ss.data_mmu_state = data_mmu_state;
#ifdef CONFIG_RVV
  reg_ss.vtype = cpu.vtype;
  reg_ss.vstart = cpu.vstart;
  reg_ss.vxsat = cpu.vxsat;
  reg_ss.vxrm = cpu.vxrm;
  reg_ss.vl = cpu.vl;
#endif // CONFIG_RVV
  for (int i = 0; i < 32; i++) {
    reg_ss.gpr[i] = cpu.gpr[i]._64;
    reg_ss.fpr[i] = cpu.fpr[i]._64;
  }
}

void lightqs_take_spec_reg_snapshot() {
  csr_prepare();
  spec_reg_ss.br_cnt = br_log_get_count();
  spec_reg_ss.inst_cnt = g_nr_guest_instr;
  spec_reg_ss.pc = cpu.pc;
  spec_reg_ss.mstatus = cpu.mstatus;
  spec_reg_ss.mcause = cpu.mcause;
  spec_reg_ss.mepc = cpu.mepc;
  spec_reg_ss.sstatus = cpu.sstatus;
  spec_reg_ss.scause = cpu.scause;
  spec_reg_ss.sepc = cpu.sepc;
  spec_reg_ss.satp = cpu.satp;
  #ifdef CONFIG_RV_MBMC
  spec_reg_ss.mbmc = cpu.mbmc;
  #endif
  #ifdef CONFIG_RV_MPT_CHECK
  spec_reg_ss.mmpt = cpu.mmpt;
  #endif
  spec_reg_ss.mip = cpu.mip;
  spec_reg_ss.mie = cpu.mie;
  spec_reg_ss.mscratch = cpu.mscratch;
  spec_reg_ss.sscratch = cpu.sscratch;
  spec_reg_ss.medeleg = cpu.medeleg;
  spec_reg_ss.mideleg = cpu.mideleg;
  spec_reg_ss.mtval = cpu.mtval;
  spec_reg_ss.stval = cpu.stval;
  spec_reg_ss.mtvec = cpu.mtvec;
  spec_reg_ss.stvec = cpu.stvec;
#ifdef CONFIG_RV_CFI
  spec_reg_ss.ssp = cpu.ssp;
  spec_reg_ss.elp = cpu.elp;
#endif
  spec_reg_ss.mode = cpu.mode;
  spec_reg_ss.lr_addr = cpu.lr_addr;
  spec_reg_ss.lr_valid = cpu.lr_valid;
  spec_reg_ss.ifetch_mmu_state = ifetch_mmu_state;
  spec_reg_ss.data_mmu_state = data_mmu_state;
#ifdef CONFIG_RVV
  spec_reg_ss.vtype = cpu.vtype;
  spec_reg_ss.vstart = cpu.vstart;
  spec_reg_ss.vxsat = cpu.vxsat;
  spec_reg_ss.vxrm = cpu.vxrm;
  spec_reg_ss.vl = cpu.vl;
#endif // CONFIG_RVV
  for (int i = 0; i < 32; i++) {
    spec_reg_ss.gpr[i] = cpu.gpr[i]._64;
    spec_reg_ss.fpr[i] = cpu.fpr[i]._64;
  }
}

uint64_t lightqs_restore_reg_snapshot(uint64_t n) {
#ifdef CONFIG_LIGHTQS_DEBUG
  printf("lightqs restore reg n = %lu\n", n);
  printf("lightqs origin reg_ss inst cnt %lu\n", reg_ss.br_cnt);
#endif // CONFIG_LIGHTQS_DEBUG
  if (spec_log_begin <= n) {
#ifdef CONFIG_LIGHTQS_DEBUG
    printf("lightqs using spec snapshot\n");
#endif // CONFIG_LIGHTQS_DEBUG
    memcpy(&reg_ss, &spec_reg_ss, sizeof(reg_ss));
  }
  br_log_set_count(reg_ss.br_cnt);
  g_nr_guest_instr = reg_ss.inst_cnt;
  cpu.pc = reg_ss.pc;
  cpu.mstatus = reg_ss.mstatus;
  cpu.mcause = reg_ss.mcause;
  cpu.mepc = reg_ss.mepc;
  cpu.sstatus = reg_ss.sstatus;
  cpu.scause = reg_ss.scause;
  cpu.sepc = reg_ss.sepc;
  cpu.satp = reg_ss.satp;
  #ifdef CONFIG_RV_MBMC
  cpu.mbmc = reg_ss.mbmc;
  #endif
  #ifdef CONFIG_RV_MPT_CHECK
  cpu.mmpt = reg_ss.mmpt;
  #endif
  cpu.mip = reg_ss.mip;
  cpu.mie = reg_ss.mie;
  cpu.mscratch = reg_ss.mscratch;
  cpu.sscratch = reg_ss.sscratch;
  cpu.medeleg = reg_ss.medeleg;
  cpu.mideleg = reg_ss.mideleg;
  cpu.mtval = reg_ss.mtval;
  cpu.stval = reg_ss.stval;
#ifdef CONFIG_RV_CFI
  cpu.ssp = reg_ss.ssp;
  cpu.elp = reg_ss.elp;
#endif
  cpu.mode = reg_ss.mode;
  cpu.lr_addr = reg_ss.lr_addr;
  cpu.lr_valid = reg_ss.lr_valid;
  ifetch_mmu_state = reg_ss.ifetch_mmu_state;
  data_mmu_state = reg_ss.data_mmu_state;
#ifdef CONFIG_RVV
  cpu.vtype = reg_ss.vtype;
  cpu.vstart = reg_ss.vstart;
  cpu.vxsat = reg_ss.vxsat;
  cpu.vxrm = reg_ss.vxrm;
  cpu.vl = reg_ss.vl;
#endif // CONFIG_RVV
  for (int i = 0; i < 32; i++) {
    cpu.gpr[i]._64 = reg_ss.gpr[i];
    cpu.fpr[i]._64 = reg_ss.fpr[i];
  }
  csr_writeback();
#ifdef CONFIG_LIGHTQS_DEBUG
  printf("lightqs restore inst_cnt %lu\n", reg_ss.inst_cnt);
#endif // CONFIG_LIGHTQS_DEBUG
  return n - reg_ss.inst_cnt;
}

#endif // CONFIG_LIGHTQS

Decode* tcache_lookup_instr(vaddr_t pc);
void tcache_insert_instr(vaddr_t pc, Decode *s);
void tcache_handle_flush();

static void execute(int n) {
  static Decode s;
  prev_s = &s;
  for (n_remain = n; n_remain > 0; n_remain -= 1) {
    IFDEF(CONFIG_RV_CFI_DEBUG, riscv64_cfi_op = NULL);
#ifdef CONFIG_LIGHTQS_DEBUG
    printf("ahead pc %lx %lx\n", g_nr_guest_instr, cpu.pc);
#endif // CONFIG_LIGHTQS_DEBUG
    cpu.amo = false;
#ifdef CONFIG_RV_CFI
    cpu.shadow_stack_access = false;
    cpu.cbo_access = false;
#endif
    cpu.pbmt = 0;

#ifdef CONFIG_TDATA1_ICOUNT
    if (unlikely(trigger_icount_active(cpu.TM))) {
      s.pc = cpu.pc;
      trigger_icount_check(cpu.TM);
    }
#endif

    if (g_sys_state_flag & SYS_STATE_FLUSH_TCACHE) {
      tcache_handle_flush();
      // In the non-PERF_OPT path, a tcache flush request is edge-triggered.
      // Clear only the flush bit after servicing it so we do not re-flush on
      // every following instruction.
      g_sys_state_flag &= ~SYS_STATE_FLUSH_TCACHE;
    }

    Decode *cache_s = tcache_lookup_instr(cpu.pc);

    if (cache_s == NULL) {
      // Missed hit, decode and insert into cache.
      fetch_decode(&s, cpu.pc);
      tcache_insert_instr(cpu.pc, &s);
      cache_s = &s;
    } else {
      s = *cache_s;
    }

    cpu.debug.current_pc = s.pc;
    cpu.pc = s.snpc;
    ref_log_cpu("pc = 0x%lx inst %x", s.pc, s.isa.instr.val);

    IFDEF(CONFIG_RV_CFI, if (unlikely(cpu.elp == ELP_LP_EXPECTED)) check_decoded_landing_pad(&s));

    s.EHelper(&s);
    IFDEF(CONFIG_TDATA1_ICOUNT, trigger_icount_retire(cpu.TM));

    IFDEF(CONFIG_INSTR_CNT_BY_CATEGORY, instr_stat_count(s.instr_stat_category));
    IFDEF(CONFIG_INSTR_CNT_BY_INSTR, g_nr_guest_instr += 1);

    IFDEF(CONFIG_IQUEUE, iqueue_commit(s.pc, (void *)&s.isa.instr.val, s.snpc - s.pc));
    IFDEF(CONFIG_DEBUG, debug_hook(s.pc, s.logbuf));
    IFDEF(CONFIG_DIFFTEST, difftest_step(s.pc, cpu.pc));

#if defined(CONFIG_ISA_riscv64) && defined(CONFIG_DETERMINISTIC) && \
    defined(CONFIG_CLINT_LOCAL_TIMER_INTERRUPT)
    void update_riscv_timer();
    update_riscv_timer();
#endif

    // A shared one-instruction batch reaches the outer interrupt poll before
    // another instruction can execute, so polling here would be redundant.
    if (MUXDEF(CONFIG_SHARE, n != 1, true) &&
        MUXDEF(CONFIG_CLINT_LOCAL_TIMER_INTERRUPT, isa_query_intr(), INTR_EMPTY) != INTR_EMPTY) {
      n_remain -= 1; // manually do this, as it will be skipped after break.
      break;
    }
    if (nemu_state.state == NEMU_STOP) {
      n_remain -= 1; // manually do this, as it will be skipped after break.
      break;
    }
#ifdef CONFIG_RV_SDTRIG
    // ECALL/EBREAK can enter a trap without longjmp. End this batch so the
    // outer loop delivers its trigger before a cached handler can execute.
    if (cpu.TM->trap_action != TRIG_ACTION_NONE) {
      n_remain -= 1;
      break;
    }
#endif
  }
  Loge("total insts: %'lu, execute remain: %'d", get_abs_instr_count(), n_remain);
}
#endif // CONFIG_PERF_OPT || CONFIG_PERF_OPT_SHARE

IFDEF(CONFIG_DEBUG, char log_bytebuf[80] = {};)
// max size is (strlen(str(instr)) + strlen(suffix_char(id_dest->width)) + sizeof(id_dest->str) + sizeof(id_src2->str) + sizeof(id_src1->str))
IFDEF(CONFIG_DEBUG, char log_asmbuf[80 + (sizeof(((Operand*)0)->str) * 3)] = {};)

void fetch_decode(Decode *s, vaddr_t pc) {
  s->pc = pc;
  s->snpc = pc;
  IFDEF(CONFIG_DEBUG, log_bytebuf[0] = '\0');
  int idx = isa_fetch_decode(s);
  IFDEF(CONFIG_INSTR_CNT_BY_CATEGORY,
        s->instr_stat_category = instr_stat_category(idx));
  Logtid(
    "(%s) " FMT_WORD ":   %s%*.s%s",
    isa_get_privilege_mode_str(),
    s->pc, MUXDEF(CONFIG_DEBUG, log_bytebuf, ""),
    16 - (3 * (int)(s->snpc - s->pc)), "",
    MUXDEF(CONFIG_DEBUG, log_asmbuf, "")
  );
  IFDEF(CONFIG_DEBUG, snprintf(
    s->logbuf, sizeof(s->logbuf),
    "(%s)" FMT_WORD ":   %s%*.s%s",
    isa_get_privilege_mode_str(),
    s->pc, log_bytebuf,
    16 - (3 * (int)(s->snpc - s->pc)), "",
    log_asmbuf
  ));
  s->EHelper = g_exec_table[idx];
}

#if defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE)
// Publish the interpreter position after a batch or nonlocal exit.
static void update_global() {
  cpu.pc = prev_s->pc;
}
#endif

/* Simulate how the CPU works. */
void cpu_exec(uint64_t n) {
  // The caller selects the mode between execution requests, never mid-call.
  // execute() uses a signed int counter; larger requests span internal batches.
  // FAST avoids the standalone 64K device/timer polling cadence. Shared
  // callers must still split requests at their exact architectural events.
  const uint64_t batch_limit = ref_is_fast() ? (uint64_t)INT_MAX : BATCH_SIZE;
  #if !defined(CONFIG_LIGHTQS) && defined(CONFIG_SHARE)
    assert(ref_is_fast() || n <= 1);
  #endif
  g_print_step = ISNDEF(CONFIG_SHARE) && (n < MAX_INSTR_TO_PRINT);
  switch (nemu_state.state) {
  case NEMU_END:
  case NEMU_ABORT:
    printf("Program execution has ended. To restart the program, exit NEMU and run again.\n");
    return;
  default:
    nemu_state.state = NEMU_RUNNING;
    Loge("Setting NEMU state to RUNNING");
  }

#ifndef CONFIG_SHARE
  uint64_t timer_start = get_time();
#endif

  n_remain_total = n; // + AHEAD_LENGTH; // deal with setjmp()
  Loge("cpu_exec will exec %lu instrunctions", n_remain_total);

  // Prepare for longjmp
  int cause;
  PUSH_CONTEXT(&cause);
  if (cause) {
    // longjmp happened. Search longjmp_context for details.
    // Here is exception handle.

    // Settle instruction counting for the last BB.
    // When longjmp happened, there is no chance to do instruction counting for bb.
    IFDEF(CONFIG_INSTR_CNT_BY_BB, n_remain -= prev_s->idx_in_bb - 1);
    // No need to update n_remain or g_nr_guest_instr for INSTR_CNT_BY_INSTR:
    // This instruction has not finished executing, while the last instruction has been counted.

    // Record instruction for exception.
    IFDEF(CONFIG_TVAL_EX_II, cpu.instr = prev_s->isa.instr.val);

    // settle instruction counting, as BATCH has ended.
    update_instr_cnt();

#if defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE)
    // Shared END already published the terminal boundary; do not rewind it.
    if (ISNDEF(CONFIG_PERF_OPT_SHARE) || cause != NEMU_EXEC_END) {
      update_global();
    }
#endif

    Loge("Longjmp happened. total insts: %'lu, cpu_exec remain: %'li", get_abs_instr_count(), n_remain_total);
  }

  while (nemu_state.state == NEMU_RUNNING &&
         MUXDEF(CONFIG_ENABLE_INSTR_CNT, n_remain_total > 0, true)) {
    #ifdef CONFIG_DEVICE
      extern void device_update();
      device_update();
    #endif

#if defined(CONFIG_ISA_riscv64) && defined(CONFIG_CLINT_LOCAL_TIMER_INTERRUPT) && \
    (!defined(CONFIG_SHARE) || !defined(CONFIG_DETERMINISTIC) || defined(CONFIG_PERF_OPT_SHARE))
      void update_riscv_timer();
      update_riscv_timer();
#endif

    #ifndef CONFIG_SHARE
      #ifdef LIGHTQS
        extern void pmem_record_reset();
        extern void clint_take_snapshot();
        pmem_record_reset();
        lightqs_take_reg_snapshot();
        clint_take_snapshot();
      #endif // LIGHTQS
    #endif // CONFIG_SHARE

    if (cause == NEMU_EXEC_EXCEPTION) {
      Loge("Handle NEMU_EXEC_EXCEPTION");
      cause = 0;
      IFDEF(CONFIG_RV_CFI_DEBUG, cfi_log_fault(prev_s, g_ex_cause));
      cpu.pc = raise_intr(g_ex_cause, prev_s->pc);
      cpu.amo = false; // clean up
#ifdef CONFIG_RV_CFI
      cpu.shadow_stack_access = false;
      cpu.cbo_access = false;
#endif
      cpu.pbmt = 0;
      cpu.isVldst = false;
#ifdef CONFIG_RVV
      cpu.isVstoreActive = false;
#endif
      cpu.isVecUnitStore = false;
#ifdef CONFIG_RVH
      // HLV/HLVX/HSV set these transient translation controls around the
      // memory operation. A fault leaves through longjmp, bypassing the
      // normal helper epilogue, so clear them before executing the handler.
      extern bool hld_st;
      extern bool hlvx;
      hld_st = false;
      hlvx = false;
#endif

      // No need to settle instruction counting here, as it is done in longjmp handler.
      // It's necessary to flush tcache for exception: addr space may conflict in different priv/mmu mode.
      #if defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE)
        tcache_handle_flush(cpu.pc);
      #else
        tcache_handle_flush();
      #endif

      // End main loop as difftest ref.
      IFDEF(CONFIG_SHARE, break);

    } else {
      // Check interrupt
      word_t intr = MUXDEF(CONFIG_CLINT_LOCAL_TIMER_INTERRUPT, isa_query_intr(), INTR_EMPTY);
      if (intr != INTR_EMPTY) {
        Loge("NEMU raise intr");
        cpu.pc = raise_intr(intr, cpu.pc);

        // Settle instruction counting for not end BB.
        #ifdef CONFIG_INSTR_CNT_BY_BB
          g_nr_guest_instr += instr_count_bb_unsettled;
          instr_count_bb_unsettled = 0;
        #endif
        // No need to update_instr_count(). This is not the end of BATCH.

        // It's necessary to flush tcache for interrupt: addr space may conflict in different priv/mmu mode.
        #if defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE)
          tcache_handle_flush(cpu.pc);
          #else
          tcache_handle_flush();
        #endif

        IFDEF(CONFIG_DIFFTEST, ref_difftest_raise_intr(intr));
      }
    }

#ifdef CONFIG_RV_SDTRIG
    if (unlikely(cpu.TM->trap_action != TRIG_ACTION_NONE)) {
      trigger_take_trap_action(cpu.TM);
    }
#endif
    n_batch = MIN_OF(n_remain_total, batch_limit);
    execute(n_batch);

    // settle instruction counting, as BATCH has ended.
    update_instr_cnt_after_execute();

#if defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE)
    update_global();
#endif

    Loge("total insts: %'lu, cpu_exec remain: %'li", get_abs_instr_count(), n_remain_total);
  }

  // At this point, instruction counting has been settled.
  // g_nr_guest_instr is the exact number of instructions.

  #ifndef CONFIG_SHARE
    #ifdef CONFIG_LIGHTQS
      // restore to expected point
      void pmem_record_restore(uint64_t restore_inst_cnt);
      pmem_record_restore(reg_ss.inst_cnt);
      uint64_t remain_inst_cnt = lightqs_restore_reg_snapshot(n);
      extern void clint_restore_snapshot();
      clint_restore_snapshot();
      execute(remain_inst_cnt);

      extern void dump_pmem();
      extern void dump_regs();
      dump_pmem();
      dump_regs();
    #endif // CONFIG_LIGHTQS
  #endif // CONFIG_SHARE

  // If nemu_state.state is NEMU_RUNNING, n_remain_total should be zero.
  if (nemu_state.state == NEMU_RUNNING) {
    nemu_state.state = NEMU_QUIT;
  }

#ifndef CONFIG_SHARE
  uint64_t timer_end = get_time();
  g_timer += timer_end - timer_start;
#endif

  switch (nemu_state.state) {
  case NEMU_RUNNING:
    nemu_state.state = NEMU_STOP;
    Loge("NEMU stopped when running");
    if (ISDEF(CONFIG_EXITLOG)) {
      monitor_statistic();
    }
    break;

  case NEMU_END:
  case NEMU_ABORT:
    IFDEF(CONFIG_BR_LOG_OUTPUT, br_log_dump());
    Log("nemu: %s\33[0m at pc = " FMT_WORD,
        (nemu_state.state == NEMU_ABORT
             ? "\33[1;31mABORT"
             : (nemu_state.halt_ret == 0 ? "\33[1;32mHIT GOOD TRAP"
                                         : "\33[1;31mHIT BAD TRAP")),
        nemu_state.halt_pc);
    Log("trap code:%d", nemu_state.halt_ret);
    monitor_statistic();
    break;

  case NEMU_QUIT:
    #ifndef CONFIG_SHARE
      monitor_statistic();
      extern char *mapped_cpt_file; // defined in paddr.c
      if (mapped_cpt_file != NULL) {
        extern void serialize_reg_to_mem();
        serialize_reg_to_mem();
      }
      break;
    #else // CONFIG_SHARE
      break;
    #endif // CONFIG_SHARE
  }
  pop_context();
}
