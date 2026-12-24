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

#include <cpu/cpu.h>
#include <cpu/difftest.h>
#include "../local-include/trigger.h"
#include "../local-include/csr.h"
#include "../local-include/intr.h"
#include "../local-include/aia.h"

void update_mmu_state();
#ifdef CONFIG_RVV
void vp_set_dirty();
#endif


#ifdef CONFIG_RVH
word_t gen_gva(word_t NO, bool is_hls, bool is_mem_access_virtual) {
#ifdef CONFIG_RV_SDTRIG
  // i/e/icount breakpoint actions carry no address in tval.
  if (NO == EX_BP && cpu.TM->breakpoint_no_address) return 0;
#endif
  return ((NO == EX_IAM || NO == EX_IAF || NO == EX_IPF) && cpu.v) ||
         (NO == EX_BP && (cpu.v || is_hls)) ||
         ((NO == EX_LAM || NO == EX_LAF || NO == EX_SAM || NO == EX_SAF || NO == EX_LPF || NO == EX_SPF || NO == EX_HWE) && (is_hls || cpu.v || is_mem_access_virtual)) ||
         (NO == EX_IGPF || NO == EX_LGPF || NO == EX_SGPF);
}

bool intr_deleg_S(word_t exceptionNO) {
  bool isNMI = MUXDEF(CONFIG_RV_SMRNMI, cpu.hasNMI && (exceptionNO & INTR_BIT), false);
  word_t deleg = (exceptionNO & INTR_BIT ? mideleg->val : medeleg->val);
  word_t cause = exceptionNO & ~INTR_BIT;
  bool delegS = cause < 64 && ((deleg >> cause) & 1) && (cpu.mode < MODE_M) && !isNMI;
  return delegS;
}
bool intr_deleg_VS(word_t exceptionNO){
  bool isNMI = MUXDEF(CONFIG_RV_SMRNMI, cpu.hasNMI && (exceptionNO & INTR_BIT), false);
  bool delegS = intr_deleg_S(exceptionNO);
  word_t deleg = (exceptionNO & INTR_BIT ? get_hideleg() : hedeleg->val);
  word_t cause = exceptionNO & ~INTR_BIT;
  bool delegVS = cpu.v && cause < 64 && ((deleg >> cause) & 1) && (cpu.mode < MODE_M) && !isNMI;
  return delegS && delegVS;
}

#else
bool intr_deleg_S(word_t exceptionNO) {
  bool isNMI = MUXDEF(CONFIG_RV_SMRNMI, cpu.hasNMI && (exceptionNO & INTR_BIT), false);
  word_t deleg = (exceptionNO & INTR_BIT ? mideleg->val : medeleg->val);
  word_t cause = exceptionNO & ~INTR_BIT;
  bool delegS = cause < 64 && ((deleg >> cause) & 1) && (cpu.mode < MODE_M) && !isNMI;
  return delegS;
}
#endif

void clear_trapinfo(){
  memset(&cpu.trapInfo, 0, sizeof(trap_info_t));
}

static word_t get_trap_pc(word_t xtvec, word_t xcause) {
  word_t base = (xtvec >> 2) << 2;
  word_t mode = (xtvec & 0x1); // bit 1 is reserved, dont care here.
  bool is_intr = (xcause & INTR_BIT) != 0;
  word_t cause_no = xcause & (~INTR_BIT);
  return (is_intr && mode == 1) ? (base + (cause_no << 2)) : base;
}

static word_t take_trap(word_t NO, vaddr_t epc) {
  IFDEF(CONFIG_SHARE, csr_difftest_mark_dirty());
  IFDEF(CONFIG_TDATA1_ICOUNT, trigger_icount_trap(cpu.TM));
#ifdef CONFIG_RV_SDTRIG
  trig_action_t trap_action = TRIG_ACTION_NONE;
  cpu.TM->trap_action = TRIG_ACTION_NONE;
#endif
#ifdef CONFIG_RVV
  // A faulting vector load bypasses the helper's normal Dirty update.
  bool is_vload_fault = NO == EX_LAM || NO == EX_LAF || NO == EX_LPF ||
                        NO == EX_BP || NO == EX_HWE ||
                        MUXDEF(CONFIG_RVH, NO == EX_LGPF, false);
  if (cpu.isVldst && !cpu.isVstoreActive && is_vload_fault && vstart->val != 0) {
    vp_set_dirty();
  }
  // A vector-store fault can leave vstart at the faulting element.
  if (cpu.isVstoreActive) {
    if (vstart->val != 0) vp_set_dirty();
    cpu.isVstoreActive = false;
  }
#endif
  Logti("raise intr cause NO: %lx, epc: %lx\n", NO, epc);
#ifdef CONFIG_DIFFTEST_REF_SPIKE
  switch (NO) {
    // ecall and ebreak are handled normally
#ifdef CONFIG_RVH
    // case EX_ECVS:
    case EX_IGPF:
    case EX_LGPF:
    case EX_VI:
    case EX_SGPF:
#endif
    case EX_IAM:
    case EX_IAF:
    case EX_II:
    // case EX_BP:
    case EX_LAM:
    case EX_LAF:
    case EX_SAM:
    case EX_SAF:
    // case EX_ECU:
    // case EX_ECS:
    // case EX_ECM:
    case EX_IPF:
    case EX_LPF:
    case EX_SPF: difftest_skip_dut(1, 0); break;
  }
#else
  switch (NO) {
#ifdef CONFIG_RVH
    case EX_VI:
    case EX_IGPF:
    case EX_LGPF:
    case EX_SGPF:
#endif
    case EX_II:
    case EX_IPF:
    case EX_LPF:
    case EX_SPF: difftest_skip_dut(1, 2); break;
  }
#endif
#ifdef CONFIG_RV_SMRNMI
  if (!mnstatus->nmie){
#ifdef CONFIG_SHARE
    IFDEF(CONFIG_RV_SMDBLTRP, cpu.critical_error = true);// this will compare in difftest
#else
    printf("\33[1;31mHIT CRITICAL ERROR\33[0m: trap when mnstatus.nmie close, please check if software cause a double trap. cause NO: %ld, epc: " FMT_WORD "\n", NO, epc);
    nemu_state.state = NEMU_END;
    nemu_state.halt_pc = epc;
    nemu_state.halt_ret = 0;
#endif // CONFIG_SHARE
    return 0;
  }
#endif // CONFIG_RV_SMRNMI
  bool isNMI = MUXDEF(CONFIG_RV_SMRNMI, cpu.hasNMI && (NO & INTR_BIT), false);
  bool delegS = intr_deleg_S(NO);
  bool delegM = !delegS && !isNMI;
  bool s_EX_DT = MUXDEF(CONFIG_RV_SSDBLTRP,
    delegS && (sstatus_read(false, true) & SSTATUS_SDT) != 0, false);
  bool m_EX_DT = MUXDEF(CONFIG_RV_SMDBLTRP, delegM && mstatus->mdt, false);
  word_t trap_pc = 0;
#ifdef CONFIG_RVH
#ifdef CONFIG_RV_IMSIC
  bool virtualInterruptIsHvictlInject = (NO & INTR_BIT) && cpu.virtualInterruptIsHvictlInject;
  cpu.virtualInterruptIsHvictlInject = 0;
#endif
  extern bool hld_st;
  int hld_st_temp = hld_st;
  hld_st = 0;
  bool delegVS = intr_deleg_VS(NO);
  delegM = !delegS && !delegVS && !isNMI;
  delegS &= !delegVS;
#ifdef CONFIG_RV_IMSIC
  if (NO & INTR_BIT) {
    delegS  = cpu.interrupt_delegate.interrupt_to_hs;
    delegVS = cpu.interrupt_delegate.interrupt_to_vs;
    if (virtualInterruptIsHvictlInject && !isNMI) {
      delegVS = true;
      delegS  = false;
    }
    delegM = !delegS && !delegVS && !isNMI;
  }
#endif
  bool vs_EX_DT = MUXDEF(CONFIG_RV_SSDBLTRP,
    delegVS && vsstatus->sdt && menvcfg->dte && henvcfg->dte, false);
  m_EX_DT = MUXDEF(CONFIG_RV_SMDBLTRP, delegM && mstatus->mdt, false);
  if (delegVS && !vs_EX_DT) {
#ifdef CONFIG_RV_IMSIC
    word_t vs_guest_no = NO & (~INTR_BIT);
    bool vs_host_no = (vs_guest_no == IRQ_VSSIP) || (vs_guest_no == IRQ_VSTIP) || (vs_guest_no == IRQ_VSEIP);
    if (virtualInterruptIsHvictlInject) {
      vscause->val = NO | INTR_BIT;
    } else if ((NO & INTR_BIT) && vs_host_no) {
      vscause->val = ((NO & (~INTR_BIT)) - 1) | INTR_BIT;
    } else {
      vscause->val = NO;
    }
#else
    vscause->val = NO & INTR_BIT ? ((NO & (~INTR_BIT)) - 1) | INTR_BIT : NO;
#endif // CONFIG_RV_IMSIC
    IFDEF(CONFIG_RV_SDTRIG, trap_action = check_triggers_trap(cpu.TM, vscause->val));
    vsepc->val = epc;
    vsstatus->spp = cpu.mode;
    vsstatus->spie = vsstatus->sie;
    vsstatus->sie = 0;
#ifdef CONFIG_RV_CFI
    vsstatus->spelp = cpu.elp;
    cpu.elp = 0;
#endif
    vsstatus->sdt = MUXDEF(CONFIG_RV_SSDBLTRP, henvcfg->dte && menvcfg->dte, 0);
    vstval->val = cpu.trapInfo.tval;
    switch (NO) {
      case EX_IPF: case EX_LPF: case EX_SPF:
      case EX_LAM: case EX_SAM:
      case EX_IAF: case EX_LAF: case EX_SAF:
      case EX_HWE:
        break;
      case EX_BP :
#ifdef CONFIG_RV_SDTRIG
        switch (trigger_action) {
          case TRIG_ACTION_NONE: vstval->val = epc; break;
          case TRIG_ACTION_BKPT_EXCPT:
            vstval->val = triggered_tval;
            trigger_action = TRIG_ACTION_NONE;
            break;
          default: panic("Unsupported trigger action %d", trigger_action);  break;
        }
#else
        vstval->val = epc;
#endif // CONFIG_RV_SDTRIG
        break;
      case EX_II:
        vstval->val = MUXDEF(CONFIG_TVAL_EX_II, cpu.instr, 0);
        break;
#ifdef CONFIG_RV_CFI
      case EX_SWC:
        vstval->val = cpu.trapInfo.tval;
        break;
#endif
      default: vstval->val = 0;
    }
    cpu.v = 1;
    cpu.mode = MODE_S;
    trap_pc = get_trap_pc(vstvec->val, vscause->val);
  }
  else if(delegS && !s_EX_DT){
    IFDEF(CONFIG_RV_SDTRIG, trap_action = check_triggers_trap(cpu.TM, NO));
    hstatus->gva = gen_gva(NO, hld_st_temp, false);
    hstatus->spv = cpu.v;
    if(cpu.v){
      hstatus->spvp = cpu.mode;
    }
    cpu.v = 0;
#else
  bool vs_EX_DT = false;
  if (delegS && !s_EX_DT) {
    IFDEF(CONFIG_RV_SDTRIG, trap_action = check_triggers_trap(cpu.TM, NO));
#endif
    scause->val = NO;
    sepc->val = epc;
    mstatus->spp = cpu.mode;
    mstatus->spie = mstatus->sie;
    mstatus->sie = 0;
#ifdef CONFIG_RV_CFI
    mstatus->spelp = cpu.elp;
    cpu.elp = 0;
#endif
    mstatus->sdt = MUXDEF(CONFIG_RV_SSDBLTRP, menvcfg->dte, 0);
    IFDEF(CONFIG_RVH, htval->val = cpu.trapInfo.tval2);
    IFDEF(CONFIG_RVH, htinst->val = cpu.trapInfo.tinst);
    stval->val = cpu.trapInfo.tval;
    switch (NO) {
      case EX_IPF: case EX_LPF: case EX_SPF:
      case EX_LAM: case EX_SAM:
      case EX_IAF: case EX_LAF: case EX_SAF:
      case EX_HWE:
        IFDEF(CONFIG_RVH, htval->val = 0);
        IFDEF(CONFIG_RVH, htinst->val = 0);
        break;
      case EX_IGPF: case EX_LGPF: case EX_SGPF:
        break;
      case EX_II: case EX_VI:
        stval->val = MUXDEF(CONFIG_TVAL_EX_II, cpu.instr, 0);
        IFDEF(CONFIG_RVH, htval->val = 0);
        IFDEF(CONFIG_RVH, htinst->val = 0);
        break;
      case EX_BP :
#ifdef CONFIG_RV_SDTRIG
        switch (trigger_action) {
          case TRIG_ACTION_NONE: stval->val = epc; break;
          case TRIG_ACTION_BKPT_EXCPT:
            stval->val = triggered_tval;
            trigger_action = TRIG_ACTION_NONE;
            break;
          default: panic("Unsupported trigger action %d", trigger_action);  break;
        }
#else
        stval->val = epc;
#endif // CONFIG_RV_SDTRIG
        IFDEF(CONFIG_RVH, htval->val = 0);
        IFDEF(CONFIG_RVH, htinst->val = 0);
        break;
#ifdef CONFIG_RV_CFI
      case EX_SWC:
        stval->val = cpu.trapInfo.tval;
        IFDEF(CONFIG_RVH, htval->val = 0);
        IFDEF(CONFIG_RVH, htinst->val = 0);
        break;
#endif
      default:
        stval->val = 0;
        IFDEF(CONFIG_RVH, htval->val = 0);
        IFDEF(CONFIG_RVH, htinst->val = 0);
    }
    // When a trap (except GPF) is taken into HS-mode, htinst is written with 0.
    // Todo: support tinst encoding descriped in section
    // 18.6.3. Transformed Instruction or Pseudoinstruction for mtinst or htinst.
    cpu.mode = MODE_S;
    trap_pc = get_trap_pc(stvec->val, scause->val);
  } else if((delegM || vs_EX_DT || s_EX_DT) && !m_EX_DT){
    IFDEF(CONFIG_RV_SDTRIG, trap_action = check_triggers_trap(cpu.TM, (vs_EX_DT || s_EX_DT) ? EX_DT : NO));
#ifdef CONFIG_RVH
    bool is_mem_access_virtual = IFDEF(CONFIG_RV_SMRNMI, mnstatus->nmie &&) mstatus->mprv && mstatus->mpv && (mstatus->mpp != MODE_M);
    mstatus->gva = gen_gva(NO, hld_st_temp, is_mem_access_virtual);
    mstatus->mpv = cpu.v;
    cpu.v = 0;
#endif
    mcause->val = (vs_EX_DT || s_EX_DT) ? EX_DT : NO;
    mepc->val = epc;
    mstatus->mpp = cpu.mode;
    mstatus->mpie = mstatus->mie;
    mstatus->mie = 0;
#ifdef CONFIG_RV_CFI
    mstatus->mpelp = cpu.elp;
    cpu.elp = 0;
#endif
    mtval->val = cpu.trapInfo.tval;
    IFDEF(CONFIG_RVH, mtval2->val = cpu.trapInfo.tval2);
    IFDEF(CONFIG_RVH, mtinst->val = cpu.trapInfo.tinst);
    switch (NO) {
      case EX_IPF: case EX_LPF: case EX_SPF:
      case EX_LAM: case EX_SAM:
      case EX_IAF: case EX_LAF: case EX_SAF:
      case EX_HWE:
        IFDEF(CONFIG_RVH, mtval2->val = 0);
        IFDEF(CONFIG_RVH, mtinst->val = 0);
        break;
      case EX_IGPF: case EX_LGPF: case EX_SGPF:
        break;
      case EX_II: case EX_VI:
        mtval->val = MUXDEF(CONFIG_TVAL_EX_II, cpu.instr, 0);
        IFDEF(CONFIG_RVH, mtval2->val = 0);
        IFDEF(CONFIG_RVH, mtinst->val = 0);
        break;
      case EX_BP:
#ifdef CONFIG_RV_SDTRIG
        switch (trigger_action) {
          case TRIG_ACTION_NONE: mtval->val = epc; break;
          case TRIG_ACTION_BKPT_EXCPT:
            mtval->val = triggered_tval;
            trigger_action = TRIG_ACTION_NONE;
            break;
          default: panic("Unsupported trigger action %d", trigger_action);  break;
        }
#else
        mtval->val = epc;
#endif // CONFIG_RV_SDTRIG
        IFDEF(CONFIG_RVH, mtval2->val = 0);
        IFDEF(CONFIG_RVH, mtinst->val = 0);
        break;
#ifdef CONFIG_RV_CFI
      case EX_SWC:
        mtval->val = cpu.trapInfo.tval;
        IFDEF(CONFIG_RVH, mtval2->val = 0);
        IFDEF(CONFIG_RVH, mtinst->val = 0);
        break;
#endif
      default:
        mtval->val = 0;
        IFDEF(CONFIG_RVH, mtval2->val = 0);
        IFDEF(CONFIG_RVH, mtinst->val = 0);
    }
#ifdef CONFIG_RV_SSDBLTRP
    bool hasEX_DT = vs_EX_DT || s_EX_DT;
    mstatus->mdt = 1;
    mcause->val = (hasEX_DT ? EX_DT : mcause->val);
    mtval2->val = (hasEX_DT ? NO : mtval2->val);
#endif //CONFIG_RV_SSDBLTRP
    cpu.mode = MODE_M;
    trap_pc = get_trap_pc(mtvec->val, mcause->val);
  }
#ifdef CONFIG_RV_SMRNMI
  else if ((m_EX_DT || isNMI) && mnstatus->nmie) {
    IFDEF(CONFIG_RV_SDTRIG, trap_action = check_triggers_trap(cpu.TM, NO));
    mnstatus->mnpp = cpu.mode;
#ifdef CONFIG_RVH
    mnstatus->mnpv = cpu.v;
    cpu.v = false;
#endif //CONFIG_RVH
    mnstatus->nmie = 0;
#ifdef CONFIG_RV_CFI
    mnstatus->mnpelp = cpu.elp;
    cpu.elp = 0;
#endif
    mnepc->val = epc;
    mncause->val = NO;
    cpu.mode = MODE_M;
    trap_pc = get_trap_pc(mtvec->val, mncause->val);
  }
#endif //CONFIG_RV_SMRNMI
  IFDEF(CONFIG_RV_SDTRIG, trigger_schedule_trap(cpu.TM, trap_action));
  IFDEF(CONFIG_RV_SDTRIG, cpu.TM->breakpoint_no_address = false);
  update_mmu_state();
  clear_trapinfo();
#if defined(CONFIG_DIFFTEST_REF_SPIKE) && !defined(CONFIG_SHARE) && defined(CONFIG_RV_SDTRIG)
  // Spike delivers an itrigger/etrigger action together with the original
  // trap. Settle both traps before comparing ECALL/EBREAK or a handler insn.
  if (cpu.TM->trap_action != TRIG_ACTION_NONE) {
    trigger_action = cpu.TM->trap_action;
    cpu.TM->trap_action = TRIG_ACTION_NONE;
    triggered_tval = 0;
    cpu.TM->breakpoint_no_address = true;
    return take_trap(EX_BP, trap_pc);
  }
#endif
  return trap_pc;
}

word_t raise_intr(word_t NO, vaddr_t epc) {
  // Interrupts and longjmp exceptions arrive after the previous instructions
  // have been accounted for. The trap itself does not consume another step.
  if (ISDEF(CONFIG_RV_SMCNTRPMF)) {
    word_t instr_count = get_abs_instr_count();
    counter_inhibit_t old = riscv64_counter_inhibit();
    word_t trap_pc = take_trap(NO, epc);
    riscv64_rebase_counters(old, instr_count);
    return trap_pc;
  }
  return take_trap(NO, epc);
}

word_t riscv64_raise_instr_trap(word_t cause, vaddr_t epc) {
  // ECALL and EBREAK consume an execution step but do not retire.
  IFDEF(CONFIG_RV_SMCNTRPMF, word_t instr_count = get_abs_instr_count_csr());
  counter_inhibit_t old = riscv64_counter_inhibit();
  word_t trap_pc = take_trap(cause, epc);
  if (ISDEF(CONFIG_ENABLE_INSTR_CNT)) {
    if (!old.ir) minstret->val--;
    IFDEF(CONFIG_RV_SMCNTRPMF, riscv64_rebase_counters(old, instr_count + 1));
  }
  return trap_pc;
}

word_t isa_query_intr() {
  word_t enabled_intr = mie->val;
#ifdef CONFIG_RV_IMSIC
#if defined(CONFIG_CLINT_LOCAL_TIMER_INTERRUPT) && !defined(CONFIG_SHARE)
  // A local timer can become pending without a CSR write or DUT AIA event.
  // Refresh TOPI before its zero fast path so standalone Linux sees it.
  update_mtopi();
  update_stopi();
  update_vstopi();
#endif
  bool pending = (mtopi->val != 0) || (stopi->val != 0) || (vstopi->val != 0);
#endif
  if (MUXDEF(CONFIG_RV_IMSIC, !pending, !enabled_intr) ||
      MUXDEF(CONFIG_RV_SMRNMI, !mnstatus->nmie, false)) return INTR_EMPTY;
  if (cpu.mode == MODE_M && !mstatus->mie && MUXDEF(CONFIG_RVH, !cpu.v, true)) return INTR_EMPTY;

  word_t intr_vec = enabled_intr & get_mip();
  if (!intr_vec) return INTR_EMPTY;

#ifdef CONFIG_RVH
  word_t deleg = mideleg->val;
  word_t global_enabled_intr;
  if (!cpu.v && cpu.mode == MODE_M) {
    global_enabled_intr = ~deleg;
  } else {
    word_t hdeleg = get_hideleg();
    global_enabled_intr = 0;
    if (cpu.v && (((cpu.mode == MODE_S) && vsstatus->sie) || (cpu.mode < MODE_S))) global_enabled_intr |= deleg & hdeleg;
    if (((cpu.mode == MODE_S) && mstatus->sie) || (cpu.mode < MODE_S) || cpu.v) global_enabled_intr |= deleg & ~hdeleg;
    if (cpu.mode < MODE_M) global_enabled_intr |= ~deleg;
  }
#else
  word_t deleg = mideleg->val;
  word_t global_enabled_intr;
  if (cpu.mode == MODE_M) {
    global_enabled_intr = ~deleg;
  } else {
    global_enabled_intr = 0;
    if (((cpu.mode == MODE_S) && mstatus->sie) || (cpu.mode < MODE_S)) global_enabled_intr |= deleg;
    if (cpu.mode < MODE_M) global_enabled_intr |= ~deleg;
  }
#endif // CONFIG_RVH

  intr_vec &= global_enabled_intr;
  if (!intr_vec) return INTR_EMPTY;

  static const uint8_t priority[] = {
    IRQ_MEIP, IRQ_MSIP, IRQ_MTIP,
    IRQ_SEIP, IRQ_SSIP, IRQ_STIP,
    IRQ_UEIP, IRQ_USIP, IRQ_UTIP,
#ifdef CONFIG_RVH
    IRQ_SGEI,
    IRQ_VSEIP, IRQ_VSSIP, IRQ_VSTIP,
#ifdef CONFIG_RV_SSCOFPMF
    IRQ_LCOFI,
#endif // CONFIG_RV_SSCOFPMF
#endif // CONFIG_RVH
  };

  for (int i = 0; i < ARRLEN(priority); i++) {
    int irq = priority[i];
    if (intr_vec & (1ULL << irq)) {
      word_t cause = irq | INTR_BIT;
#ifdef CONFIG_RV_IMSIC
      // Standalone interrupt polling must publish the same delegation hints
      // that the DUT supplies through the difftest interrupt interface.
      cpu.interrupt_delegate.interrupt_to_vs = intr_deleg_VS(cause);
      cpu.interrupt_delegate.interrupt_to_hs = intr_deleg_S(cause) &&
        !cpu.interrupt_delegate.interrupt_to_vs;
#endif
      return cause;
    }
  }
  return INTR_EMPTY;
}
