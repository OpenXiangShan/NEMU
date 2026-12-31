/***************************************************************************************
* Copyright (c) 2014-2021 Zihao Yu, Nanjing University
* Copyright (c) 2020-2022 Institute of Computing Technology, Chinese Academy of Sciences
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

#include <isa.h>
#include <cpu/cpu.h>
#include <cpu/exec.h>
#include <difftest.h>
#include "../local-include/intr.h"
#include "../local-include/csr.h"
#include "../local-include/trigger.h"
#include <generated/autoconf.h>
#include <stdlib.h>
#include <stddef.h>  // for offsetof

const unsigned DIFFTEST_REG_SIZE =
  offsetof(riscv64_CPU_state, difftest_state_end) - offsetof(riscv64_CPU_state, gpr);

void ramcmp() {
  printf("ram cmp called\n");
  uint64_t *ahead_ram = (uint64_t *)(0x1100000000ul);
  uint64_t *normal_ram = (uint64_t *)(0x100000000ul);
  for (uint64_t i = 0; i < CONFIG_MSIZE / 8; i++) {
    if (ahead_ram[i] != normal_ram[i]) {
      printf("Memory diff at 0x%lx\n", i);
      exit(1);
    }
  }
}

// csr_prepare() & csr_writeback() are used to maintain
// a compact mirror of critical CSRs
// For processor difftest only

static bool csr_difftest_dirty = true;
static bool csr_trigger_dirty = false;

void csr_difftest_mark_dirty(void) {
  csr_difftest_dirty = true;
}

void csr_difftest_mark_trigger_dirty(void) {
#ifdef CONFIG_DIFFTEST_CHECK_SDTRIG
  if (tselect->val == 0) csr_trigger_dirty = true;
#endif
}

static void csr_difftest_mark_clean(void) {
  csr_difftest_dirty = false;
  csr_trigger_dirty = false;
}

void csr_prepare() {
  cpu.mstatus = mstatus_read();
  cpu.mcause  = mcause->val;
  cpu.mepc    = mepc->val;

  cpu.sstatus = sstatus_read(false, true);
  cpu.scause  = scause->val;
  cpu.sepc    = sepc->val;

  cpu.satp     = satp->val;
  cpu.mip      = get_mip();
  cpu.mie      = mie->val;
  cpu.mscratch = mscratch->val;
  cpu.sscratch = sscratch->val;
  cpu.mideleg  = mideleg->val;
  cpu.medeleg  = medeleg->val;
  cpu.mtval    = mtval->val;
  cpu.stval    = stval->val;
  cpu.mtvec    = mtvec->val;
  cpu.stvec    = stvec->val;
#ifdef CONFIG_RV_CFI
  cpu.ssp      = ssp->val & SSP_MASK;
#endif

#ifdef CONFIG_DIFFTEST_CHECK_VCSR
  cpu.vstart  = vstart->val;
  cpu.vxsat   = vxsat->val;
  cpu.vxrm    = vxrm->val;
  cpu.vcsr    = vcsr->val;
  cpu.vl      = vl->val;
  cpu.vtype   = vtype->val;
  cpu.vlenb   = vlenb->val;
#endif // CONFIG_DIFFTEST_CHECK_VCSR

#ifdef CONFIG_RV_AME
  cpu.tlenb   = tlenb->val;
  cpu.trlenb  = trlenb->val;
  cpu.alenb   = alenb->val;
  cpu.msync   = mnsync->val;
  cpu.mtilem  = mtilem->val;
  cpu.mtilen  = mtilen->val;
  cpu.mtilek  = mtilek->val;
  cpu.mcsr    = mcsr->val;
  cpu.mxrm    = mxrm->val;
  cpu.msat    = msat->val;
  cpu.mfflags = mfflags->val;
  cpu.mfrm    = mfrm->val;
  cpu.msaten  = msaten->val;
#endif // CONFIG_RV_AME

#ifdef CONFIG_RVH
  cpu.mtval2  = mtval2->val;
  cpu.mtinst  = mtinst->val;
  cpu.hstatus = hstatus->val;
  cpu.hideleg = get_hideleg();
  cpu.hedeleg = hedeleg->val;
  cpu.hcounteren = hcounteren->val;
  cpu.htval   = htval->val;
  cpu.htinst  = htinst->val;
  cpu.hgatp   = hgatp->val;
  cpu.vsstatus= sstatus_read(true, false);
  cpu.vstvec  = vstvec->val;
  cpu.vsepc   = vsepc->val;
  cpu.vscause = vscause->val;
  cpu.vstval  = vstval->val;
  cpu.vsatp   = vsatp->val;
  cpu.vsscratch = vsscratch->val;
#endif // CONFIG_RVH

#ifdef CONFIG_DIFFTEST_CHECK_SDTRIG
  cpu.tselect  = tselect->val;
  cpu.tdata1   = get_tdata1(cpu.TM);
  cpu.tinfo    = get_tinfo();
#endif // CONFIG_DIFFTEST_CHECK_SDTRIG

#ifdef CONFIG_DIFFTEST_CHECK_FCSR
  cpu.fcsr     = fcsr->val;
#endif // CONFIG_DIFFTEST_CHECK_FCSR
  csr_difftest_mark_clean();
}

static inline void csr_prepare_if_dirty() {
  if (csr_difftest_dirty) {
    csr_prepare();
  } else if (csr_trigger_dirty) {
#ifdef CONFIG_DIFFTEST_CHECK_SDTRIG
    cpu.tdata1 = get_tdata1(cpu.TM);
#endif
    csr_trigger_dirty = false;
  }
}

void csr_writeback() {
  mstatus->val = cpu.mstatus;
  // Keep the value of mstatus->sd always zero
  // The value used to diff with REF/DUT will set mstatus->sd with fs or vs is dirty.
  mstatus->sd  = 0;
  mcause ->val = cpu.mcause ;
  mepc   ->val = cpu.mepc   ;
  //sstatus->val = cpu.sstatus;  // sstatus is a shadow of mstatus
  scause ->val = cpu.scause ;
  sepc   ->val = cpu.sepc   ;

  satp->val     = cpu.satp;
#if defined(CONFIG_SHARE) && defined(CONFIG_RV_SSTC)
  // STCE selects the timer signal, not the software STIP bit.
  mip->val = menvcfg->stce ? (mip->val & MIP_STIP) | (cpu.mip & ~MIP_STIP) : cpu.mip;
#else
  mip->val      = cpu.mip;
#endif
  mie->val      = cpu.mie;
  mscratch->val = cpu.mscratch;
  sscratch->val = cpu.sscratch;
  mideleg->val  = cpu.mideleg;
  medeleg->val  = cpu.medeleg;
  mtval->val    = cpu.mtval;
  stval->val    = cpu.stval;
  mtvec->val    = cpu.mtvec;
  stvec->val    = cpu.stvec;
#ifdef CONFIG_RV_CFI
  ssp->val      = cpu.ssp & SSP_MASK;
#endif

#ifdef CONFIG_DIFFTEST_CHECK_VCSR
  vstart->val  = cpu.vstart;
  vxsat->val   = cpu.vxsat;
  vxrm->val    = cpu.vxrm;
  vcsr->val    = cpu.vcsr;
  vl->val      = cpu.vl;
  vtype->val   = cpu.vtype;
  vlenb->val   = cpu.vlenb;
#endif // CONFIG_DIFFTEST_CHECK_VCSR

#ifdef CONFIG_RV_AME
  tlenb->val   = cpu.tlenb;
  trlenb->val  = cpu.trlenb;
  alenb->val   = cpu.alenb;
  mnsync->val  = cpu.msync;
  mtilem->val  = cpu.mtilem;
  mtilen->val  = cpu.mtilen;
  mtilek->val  = cpu.mtilek;
  mcsr->val    = cpu.mcsr;
  mxrm->val    = cpu.mxrm;
  msat->val    = cpu.msat;
  mfflags->val = cpu.mfflags;
  mfrm->val    = cpu.mfrm;
  msaten->val  = cpu.msaten;
#endif

#ifdef CONFIG_RVH
  mtval2->val  = cpu.mtval2;
  mtinst->val  = cpu.mtinst;
  hstatus->val = cpu.hstatus;
  hideleg->val = cpu.hideleg;
  hedeleg->val = cpu.hedeleg;
  hcounteren->val = cpu.hcounteren;
  htval->val   = cpu.htval;
  htinst->val  = cpu.htinst;
  hgatp->val   = cpu.hgatp;
  vsstatus->val= cpu.vsstatus;
  // Keep the value of vsstatus->sd always zero
  // The value used to diff with REF/DUT will set vsstatus->sd with fs or vs is dirty.
  vsstatus->sd = 0;
  vstvec->val  = cpu.vstvec;
  vsepc->val   = cpu.vsepc;
  vscause->val = cpu.vscause;
  vstval->val  = cpu.vstval;
  vsatp->val   = cpu.vsatp;
  vsscratch->val = cpu.vsscratch;
#endif // CONFIG_RVH

#ifdef CONFIG_DIFFTEST_CHECK_SDTRIG
  tselect->val  = cpu.tselect;
  uint64_t old_type = cpu.TM->triggers[tselect->val].tdata1.common.type;
  cpu.TM->triggers[tselect->val].tdata1.val = cpu.tdata1; // update alias tdata1 to trigger module
  if (old_type != cpu.TM->triggers[tselect->val].tdata1.common.type) trigger_mark_state_dirty(cpu.TM);
  // A restored CSR/mode snapshot may change cached execute-trigger matching.
  set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
  // tinfo is read-only and varies by slot; do not replace the capability
  // bitmap with the selected slot's difftest mirror.
#endif // CONFIG_DIFFTEST_CHECK_SDTRIG

#ifdef CONFIG_DIFFTEST_CHECK_FCSR
  fcsr->val     = cpu.fcsr;
#endif // CONFIG_DIFFTEST_CHECK_FCSR
}

#ifdef CONFIG_LIGHTQS
extern uint64_t stable_log_begin, spec_log_begin;

extern struct lightqs_reg_ss reg_ss;
extern uint64_t g_nr_guest_instr;
void isa_difftest_regcpy(void *dut, bool direction, bool restore, uint64_t restore_count) {
  if (restore) {
    uint64_t left_exec = lightqs_restore_reg_snapshot(restore_count);
    #ifdef CONFIG_LIGHTQS_DEBUG
    printf("restore count %lu\n", restore_count);
    printf("left exec = %lx\n", left_exec);
    #endif // CONFIG_LIGHTQS_DEBUG
    pmem_record_restore(reg_ss.inst_cnt);
    // clint_restore_snapshot(restore_count);

    if (spec_log_begin <= restore_count) {
      // must have restored using spec snapshot
      stable_log_begin = spec_log_begin;
    }
    cpu_exec(left_exec);
  }
#else
void isa_difftest_regcpy(void *dut, bool direction) {
#endif // CONFIG_LIGHTQS
  //ramcmp();
  if (direction == DIFFTEST_TO_REF) {
    memcpy(&cpu, dut, DIFFTEST_REG_SIZE);
    csr_writeback();
    csr_difftest_mark_clean();
    // need to clear the cached mmu states as well
    extern void update_mmu_state();
    update_mmu_state();
  } else {
    csr_prepare_if_dirty();
#if defined(CONFIG_SHARE_REF) && defined(__x86_64__) && \
    defined(__GNUC__) && !defined(__clang__)
    memmove(dut, &cpu, DIFFTEST_REG_SIZE);
#else
    memcpy(dut, &cpu, DIFFTEST_REG_SIZE);
#endif
  }
#ifdef CONFIG_LIGHTQS
  // after processing, take another snapshot
  // FIXME: update spec_log_begin
  if (restore) {
    ++g_nr_guest_instr; // must sync with RTL
    lightqs_take_reg_snapshot();
    // clint_take_snapshot();
    // pmem ops are logged automatically
    stable_log_begin = restore_count + 1;
    spec_log_begin = restore_count + AHEAD_LENGTH + 1;
    cpu_exec(AHEAD_LENGTH);
    lightqs_take_spec_reg_snapshot();
    // clint_take_spec_snapshot();
  }
#endif // CO
}

void isa_difftest_csrcpy(void *dut, bool direction) {
  if (direction == DIFFTEST_TO_REF) {
    memcpy(csr_array, dut, 4096 * sizeof(rtlreg_t));
    mmu_refresh_pmp_cache();
    mmu_refresh_pma_cache();
  } else {
    memcpy(dut, csr_array, 4096 * sizeof(rtlreg_t));
  }
}
#ifdef CONFIG_LIGHTQS
void isa_difftest_uarchstatus_cpy(void *dut, bool direction, uint64_t restore_count) {
  uint64_t left_exec = lightqs_restore_reg_snapshot(restore_count);
  pmem_record_restore(reg_ss.inst_cnt);
  // clint_restore_snapshot(restore_count);

  if (spec_log_begin <= restore_count) {
    // must have restored using spec snapshot
    stable_log_begin = spec_log_begin;
  }
  cpu_exec(left_exec);
#else
void isa_difftest_uarchstatus_cpy(void *dut, bool direction) {
#endif // CONFIG_LIGHTQS
  //ramcmp();

  if (direction == DIFFTEST_TO_REF) {
    struct SyncState* ms = (struct SyncState*)dut;
#if CONFIG_DIFFTEST_REF_FOR_GEM5
    cpu.lr_valid = ms->lrscValid;
#else
    if (ms->lrscValid) { // this is actually sc_failed
      cpu.lr_valid = 0;
    }
#endif
  } else {
    struct SyncState ms;
    ms.lrscValid = cpu.lr_valid;
    ms.lrscAddr = cpu.lr_addr;
    memcpy(dut, &ms, sizeof(struct SyncState));
  }

#ifdef CONFIG_LIGHTQS
  // after processing, take another snapshot
  lightqs_take_reg_snapshot();
  // clint_take_snapshot();
  // pmem ops are logged automatically
  stable_log_begin = restore_count;
  spec_log_begin = restore_count + AHEAD_LENGTH;
  cpu_exec(AHEAD_LENGTH);

  lightqs_take_spec_reg_snapshot();
  // clint_take_spec_snapshot();
#endif // CONFIG_LIGHTQS
}
extern bool difftest_in_raise_intr;

#ifdef CONFIG_LIGHTQS
void isa_difftest_raise_intr(word_t NO, uint64_t restore_count) {

  uint64_t left_exec = lightqs_restore_reg_snapshot(restore_count);
  pmem_record_restore(reg_ss.inst_cnt);
  // clint_restore_snapshot(restore_count);

  if (spec_log_begin <= restore_count) {
    // must have restored using spec snapshot
    stable_log_begin = spec_log_begin;
  }
  cpu_exec(left_exec);
#else
void isa_difftest_raise_intr(word_t NO) {
#endif // CONFIG_LIGHTQS
  //ramcmp();
  csr_difftest_mark_dirty();
  IFDEF(CONFIG_TDATA1_ITRIGGER, difftest_in_raise_intr = true);
  IFDEF(CONFIG_TDATA1_ITRIGGER, trig_action_t itrigger_action = check_triggers_itrigger(cpu.TM, NO));

  cpu.pc = raise_intr(NO, cpu.pc);
  set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);

  IFDEF(CONFIG_TDATA1_ITRIGGER, trigger_handler(TRIG_TYPE_ITRIG, itrigger_action, 0));
  IFDEF(CONFIG_TDATA1_ITRIGGER, difftest_in_raise_intr = false);

#ifdef CONFIG_LIGHTQS
  // after processing, take another snapshot
  // FIXME: update spec_log_begin
  lightqs_take_reg_snapshot();
  // clint_take_snapshot();
  // pmem ops are logged automatically
  stable_log_begin = restore_count;
  spec_log_begin = restore_count + AHEAD_LENGTH;
  cpu_exec(AHEAD_LENGTH);

  lightqs_take_spec_reg_snapshot();
  // clint_take_spec_snapshot();
#endif // CONFIG_LIGHTQS
}

#ifdef CONFIG_GUIDED_EXEC

#ifdef CONFIG_LIGHTQS
void isa_difftest_guided_exec(void * guide, uint64_t restore_count) {

  uint64_t left_exec = lightqs_restore_reg_snapshot(restore_count);
  pmem_record_restore(reg_ss.inst_cnt);
  // clint_restore_snapshot(restore_count);

  if (spec_log_begin <= restore_count) {
    // must have restored using spec snapshot
    stable_log_begin = spec_log_begin;
  }
  cpu_exec(left_exec);
#else
void isa_difftest_guided_exec(void * guide) {
#endif // CONFIG_LIGHTQS
  memcpy(&cpu.execution_guide, guide, sizeof(struct ExecutionGuide));

  cpu.guided_exec = true;
  cpu_exec(1);
  cpu.guided_exec = false;

  // guided exec may affect ram content, in this case, normal so have finished guided exec
  //ramcmp();

#ifdef CONFIG_LIGHTQS
  // after processing, take another snapshot
  // FIXME: update spec_log_begin
  lightqs_take_reg_snapshot();
  // clint_take_snapshot();
  // pmem ops are logged automatically
  stable_log_begin = restore_count + 1;
  spec_log_begin = restore_count + 1 + AHEAD_LENGTH;
  cpu_exec(AHEAD_LENGTH);
  lightqs_take_spec_reg_snapshot();
  // clint_take_spec_snapshot();
#endif // CONFIG_LIGHTQS
}
#endif

#ifdef CONFIG_QUERY_REF
void isa_difftest_query_ref(void *result_buffer, uint64_t type) {
  size_t size;
  switch(type) {
    case REF_QUERY_MEM_EVENT:
      cpu.query_mem_event.pc = cpu.debug.current_pc; // update pc
      size = sizeof(cpu.query_mem_event);
      memcpy(result_buffer, &cpu.query_mem_event, size);
      // nemu result buffer will be flushed after query
      // printf_with_pid("mem_access %x\n", cpu.query_mem_event.mem_access);
      // printf_with_pid("mem_access_is_load %x\n", cpu.query_mem_event.mem_access_is_load);
      // printf_with_pid("mem_access_vaddr %lx\n", cpu.query_mem_event.mem_access_vaddr);
      memset(&cpu.query_mem_event, 0, size);
      break;
    default:
      panic("Invalid ref query type");
  }
}
#endif

char *reg_dump_file = NULL;

void dump_regs() {
  if (reg_dump_file == NULL) {
    printf("No register dump file is specified, register dump skipped.\n");
    return ;
  }
  FILE *fp = fopen(reg_dump_file, "w");
  if (fp == NULL) {
    printf("Cannot open file %s, register dump skipped.\n", reg_dump_file);
    return ;
  }
  fprintf(fp, "mstatus %lx\n", cpu.mstatus);
  fprintf(fp, "mcause %lx\n", cpu.mcause);
  fprintf(fp, "mepc %lx\n", cpu.mepc);
  fprintf(fp, "sstatus %lx\n", cpu.sstatus);
  fprintf(fp, "scause %lx\n", cpu.scause);
  fprintf(fp, "sepc %lx\n", cpu.sepc);
  fprintf(fp, "satp %lx\n", cpu.satp);
  fprintf(fp, "mip %lx\n", cpu.mip);
  fprintf(fp, "mie %lx\n", cpu.mie);
  fprintf(fp, "mscratch %lx\n", cpu.mscratch);
  fprintf(fp, "sscratch %lx\n", cpu.sscratch);
  fprintf(fp, "mideleg %lx\n", cpu.mideleg);
  fprintf(fp, "medeleg %lx\n", cpu.medeleg);
  fprintf(fp, "mtval %lx\n", cpu.mtval);
  fprintf(fp, "stval %lx\n", cpu.stval);
  fprintf(fp, "mtvec %lx\n", cpu.mtvec);
  fprintf(fp, "stvec %lx\n", cpu.stvec);
#ifdef CONFIG_RVV
  fprintf(fp, "vtype %lx\n", vtype->val);
  fprintf(fp, "vstart %lx\n", vstart->val);
  fprintf(fp, "vxsat %lx\n", vxsat->val);
  fprintf(fp, "vxrm %lx\n", vxrm->val);
  fprintf(fp, "vl %lx\n", vl->val);
#endif // CONFIG_RVV
#ifdef CONFIG_RV_AME
  fprintf(fp, "tlenb %lx\n", tlenb->val);
  fprintf(fp, "trlenb %lx\n", trlenb->val);
  fprintf(fp, "alenb %lx\n", alenb->val);
  fprintf(fp, "msync %lx\n", mnsync->val);
  fprintf(fp, "mtilem %lx\n", mtilem->val);
  fprintf(fp, "mtilen %lx\n", mtilen->val);
  fprintf(fp, "mtilek %lx\n", mtilek->val);
  fprintf(fp, "mcsr %lx\n", mcsr->val);
  fprintf(fp, "mxrm %lx\n", mxrm->val);
  fprintf(fp, "msat %lx\n", msat->val);
  fprintf(fp, "mfflags %lx\n", mfflags->val);
  fprintf(fp, "mfrm %lx\n", mfrm->val);
  fprintf(fp, "msaten %lx\n", msaten->val);
#endif
  for (int i = 0; i < 32; i++) {
    fprintf(fp, "gpr %d %lx\n", i, cpu.gpr[i]._64);
  }
#ifndef CONFIG_FPU_NONE
  for (int i = 0; i < 32; i++) {
    fprintf(fp, "fpr %d %lx\n", i, cpu.fpr[i]._64);
  }
#endif // CONFIG_FPU_NONE
}

#ifdef CONFIG_MULTICORE_DIFF
void isa_difftest_set_mhartid(int n) {
  mhartid->val = n;
}
#endif

void isa_update_mip(unsigned lcofip) {
  mip->lcofip = lcofip;
  csr_difftest_mark_dirty();
}

void isa_update_mhpmcounter_overflow(uint64_t mhpmeventOverflowVec) {
#ifdef CONFIG_RV_SSCOFPMF
  csr_difftest_mark_dirty();
  scountovf_t* scountovf = (scountovf_t*)&csr_array[CSR_SCOUNTOVF];
  scountovf->ofvec = mhpmeventOverflowVec;
  for (int i = 0; i < 29; i++) {
    mhpmevent3_t* current_hpm = (mhpmevent3_t*)&csr_array[CSR_MHPMEVENT_BASE + i];
    current_hpm->of = (mhpmeventOverflowVec >> i) & 0x1;
  }
#endif
}

#ifdef CONFIG_RV_IMSIC
void isa_update_external_interrupt_select() {
  if (cpu.non_reg_interrupt_pending.from_aia_meip || cpu.non_reg_interrupt_pending.from_aia_seip) {
    cpu.external_interrupt_select = true;
  } else {
    cpu.external_interrupt_select = false;
  }
}

void isa_update_mtopi() {
  update_mtopi();
}

void isa_update_stopi() {
  update_stopi();
}

void isa_update_vstopi() {
  update_vstopi();
}

void isa_update_hgeip() {
  hgeip->val = cpu.fromaia.hgeip;
}
#endif

void isa_sync_custom_mflushpwr(bool l2FlushDone) {
  mflushpwr->l2flushed = l2FlushDone;
}
