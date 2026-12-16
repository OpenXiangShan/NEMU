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
#include <memory/paddr.h>
#include "../local-include/rtl.h"
#include "../local-include/trigger.h"
#include "../local-include/intr.h"
#include "cpu/difftest.h"
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include <ame/svstore_queue_wrapper.h>
#endif // CONFIG_AME_MEM_ACCESS_CHECK

static inline uint64_t amo_unsigned_operand(rtlreg_t value, int width) {
  switch (width) {
    case 1: return (uint8_t)value;
    case 2: return (uint16_t)value;
    case 4: return (uint32_t)value;
    case 8: return (uint64_t)value;
    default: assert(0);
  }
  return 0;
}

static inline int64_t amo_signed_operand(rtlreg_t value, int width) {
  switch (width) {
    case 1: return (int8_t)value;
    case 2: return (int16_t)value;
    case 4: return (int32_t)value;
    case 8: return (int64_t)value;
    default: assert(0);
  }
  return 0;
}

#ifdef CONFIG_RV_CFI
static inline void ssamoswap_check_enabled(void) {
  // Instruction enablement uses the current privilege mode. The MMU checks
  // the effective access mode separately, including MPRV accesses from M.
  if (cpu.mode == MODE_M) return;

  if (!menvcfg->sse) {
    longjmp_exception(EX_II);
  }

#ifdef CONFIG_RVH
  if (cpu.v) {
    if ((cpu.mode == MODE_S && !henvcfg->sse) ||
        (cpu.mode == MODE_U && (!henvcfg->sse || !senvcfg->sse))) {
      longjmp_exception(EX_VI);
    }
    return;
  }
#endif // CONFIG_RVH

  if (cpu.mode == MODE_U && !senvcfg->sse) {
    longjmp_exception(EX_II);
  }
}
#endif // CONFIG_RV_CFI

__attribute__((cold))
def_rtl(amo_slow_path, rtlreg_t *dest, const rtlreg_t *src1, const rtlreg_t *src2) {
  uint32_t funct5 = s->isa.instr.r.funct7 >> 2;
  uint32_t funct3 = s->isa.instr.r.funct3;
  int rd = s->isa.instr.r.rd;
  int rs2 = s->isa.instr.r.rs2;
  bool is_ssamoswap = false;
#ifdef CONFIG_RV_CFI
  is_ssamoswap = funct5 == 0b01001;
  bool old_amo = cpu.amo;
  bool old_shadow_stack_access = cpu.shadow_stack_access;
#endif
  int width = 0;
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
  // Both annotations are needed to order prior stores before subsequent loads.
  bool aqrl = BITS(s->isa.instr.val, 26, 25) == 3;
#endif

  switch (funct3) {
#ifdef CONFIG_RV_ZABHA
    case 0b000: width = 1; break;
    case 0b001: width = 2; break;
#endif // CONFIG_RV_ZABHA
    case 0b010: width = 4; break;
    case 0b011: width = 8; break;
#ifdef CONFIG_RV_ZACAS
    case 0b100: width = 16; break;
#endif // CONFIG_RV_ZACAS
    default: longjmp_exception(EX_II);
  }

  switch (funct5) {
    case 0b00000: // amoadd
    case 0b00001: // amoswap
    case 0b00100: // amoxor
    case 0b01000: // amoor
    case 0b01100: // amoand
    case 0b10000: // amomin
    case 0b10100: // amomax
    case 0b11000: // amominu
    case 0b11100: // amomaxu
      if (width == 16) longjmp_exception(EX_II);
      break;
    case 0b00010: // lr
      if (rs2 != 0) longjmp_exception(EX_II);
      // fall through
    case 0b00011: // sc
      if (width < 4 || width == 16) longjmp_exception(EX_II);
      break;
#ifdef CONFIG_RV_CFI
    case 0b01001: // ssamoswap
      if (width != 4 && width != 8) longjmp_exception(EX_II);
      break;
#endif // CONFIG_RV_CFI
    case 0b00101: // amocas
#ifndef CONFIG_RV_ZACAS
      longjmp_exception(EX_II);
#endif // CONFIG_RV_ZACAS
      break;
    default: longjmp_exception(EX_II);
  }

#ifdef CONFIG_RV_CFI
  if (is_ssamoswap) { // ssamoswap
    if (s->isa.instr.r.funct3 != 2 && s->isa.instr.r.funct3 != 3) {
      longjmp_exception(EX_II);
    }
    CFI_LOG_SHADOW_STACK(s, width == 4 ? "ssamoswap.w" : "ssamoswap.d",
        "addr=" FMT_WORD " value=" FMT_WORD, *src1, *src2);
    ssamoswap_check_enabled();
    cpu.shadow_stack_access = true;
    cpu.amo = true;
  }
#endif // CONFIG_RV_CFI

  if (funct5 == 0b00101) { // amocas
    if (width == 16 && ((rd % 2 == 1) || (rs2 % 2 == 1))) { // amocas.q 128-bit
      longjmp_exception(EX_II);
    }
  }

#ifdef CONFIG_TDATA1_MCONTROL6
  trig_action_t action = TRIG_ACTION_NONE;
  if (trigger_mcontrol6_active(cpu.TM)) {
    if (funct5 == 0b00010) { // lr
      action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_LOAD, *src1, TRIGGER_NO_VALUE); trigger_handler(TRIG_TYPE_MCONTROL6, action, *src1);
    } else if(funct5 == 0b00011) { // sc
      action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_STORE, *src1, TRIGGER_NO_VALUE); trigger_handler(TRIG_TYPE_MCONTROL6, action, *src1);
    } else { // amo
      action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_LOAD, *src1, TRIGGER_NO_VALUE); trigger_handler(TRIG_TYPE_MCONTROL6, action, *src1);
      action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_STORE, *src1, TRIGGER_NO_VALUE); trigger_handler(TRIG_TYPE_MCONTROL6, action, *src1);
    }
  }
#endif // CONFIG_TDATA1_MCONTROL6

  int type = (funct5 == 0b00010) ? MEM_TYPE_READ : MEM_TYPE_WRITE;

  void isa_amo_misalign_data_addr_check(vaddr_t vaddr, int len, int type);

  // AMO/lr/sc do not support access MMIO space
  // So check MMIO before real access
  extern bool is_in_mmio(paddr_t addr);

  paddr_t paddr = *dsrc1;
#ifdef CONFIG_RV_CFI
  if (is_ssamoswap) {
    // Capture both operands before writing rd: it may alias rs1 or rs2.
    vaddr_t vaddr = get_effective_address(*src1, MEM_TYPE_WRITE);
    word_t new_value = *src2;
    isa_amo_misalign_data_addr_check(vaddr, width, MEM_TYPE_WRITE);
    paddr = vaddr;
    // SSAMOSWAP is one virtual-memory operation. Translate its address once,
    // then perform the read-modify-write using the resulting physical address.
    int mmu_mode = isa_mmu_check(vaddr, width, MEM_TYPE_WRITE);
    if (mmu_mode == MMU_TRANSLATE) {
      paddr_t pg_base = isa_mmu_translate(vaddr, width, MEM_TYPE_WRITE);
      int ret = pg_base & PAGE_MASK;
      if (ret != MEM_RET_OK) {
        cpu.shadow_stack_access = old_shadow_stack_access;
        cpu.amo = old_amo;
        return;
      }
      paddr = pg_base | (vaddr & PAGE_MASK);
    }

    word_t old_value = paddr_read(paddr, width, MEM_TYPE_READ,
        MEM_TYPE_WRITE, cpu.mode, vaddr);
    paddr_write(paddr, width, new_value, cpu.mode, vaddr);
    // A fault must leave rd unchanged.
    if (width == 4) {
      *dest = (sword_t)(int32_t)old_value;
    } else {
      *dest = old_value;
    }

    cpu.shadow_stack_access = old_shadow_stack_access;
    cpu.amo = old_amo;
    return;
  }
#endif // CONFIG_RV_CFI

  // AMO does not support misaligned accesses.
  isa_amo_misalign_data_addr_check(*src1, width, type);

  if (!is_ssamoswap) {
    // LR/SC uses this precheck to establish its reservation address. The
    // remaining AMOs perform their memory accesses through RTL below.
    vaddr_t vaddr = *dsrc1;
    if (isa_mmu_check(vaddr, width, type) == MMU_TRANSLATE) {
      paddr_t pg_base = isa_mmu_translate(vaddr, width, type);
      int ret = pg_base & PAGE_MASK;
      if (ret == MEM_RET_OK) {
        paddr = pg_base | (vaddr & PAGE_MASK);
      }
    }

    bool memory_ok = cpu.pbmt == 0 && !is_in_mmio(paddr) && in_pmem(paddr) &&
        isa_pmp_check_permission(paddr, width, type, cpu.mode) &&
        isa_pma_check_permission(paddr, width, type) &&
        (funct5 != 0b00010 ||
          isa_pma_check_permission(paddr, width, MEM_TYPE_READ_ATOMIC));
    if (!memory_ok) {
      int ex = (type == MEM_TYPE_WRITE) ? EX_SAF : EX_LAF;
      cpu.trapInfo.tval = *src1;
      if (funct5 == 0b00011) {
        cpu.lr_valid = 0;
      }
      longjmp_exception(ex);
    }
  }

  if (funct5 == 0b00010) { // lr
    assert(!cpu.amo);
    rtl_lms(s, dest, src1, 0, width, MMU_DYNAMIC);
    cpu.lr_addr = paddr;
    cpu.lr_valid = 1;
    Logti("set lr vaild");
    IFDEF(CONFIG_AME_MEM_ACCESS_CHECK, if (aqrl) svstore_queue_update_fence(SVSTORE_FENCE_W));
    return;
  } else if (funct5 == 0b00011) { // sc
#ifdef CONFIG_DIFFTEST_STORE_COMMIT
    // cpu.amo for sc instructions is set to true when store difftest is enabled.
    // Atomic instructions don't commit through store queue and need to be skipped.
    // Store difftest uses cpu.amo to skip atomic store instructions.
    cpu.amo = true;
#endif
    // should check overlapping instead of equality
    int success = ((cpu.lr_addr ^ paddr) >> CONFIG_RESERVATION_SET_WIDTH == 0) && cpu.lr_valid;
    Logti("cpu sc addr=%lx scr1=%lx vaild=%ld success=%d", cpu.lr_addr,*src1, cpu.lr_valid,success);
    cpu.lr_valid = 0;
    if (success) {
      rtl_sm(s, src2, src1, 0, width, MMU_DYNAMIC);
    } else {
      // Because spike skipped some exception or interrupt
      // the atomic operation would fail after handling the exception
      // so we need to make spike fail as well
      IFDEF(CONFIG_DIFFTEST_REF_SPIKE,difftest_skip_ref());
    }
    rtl_li(s, dest, !success);
    IFDEF(CONFIG_AME_MEM_ACCESS_CHECK, if (aqrl && success) svstore_queue_update_fence(SVSTORE_FENCE_W));
#ifdef CONFIG_DIFFTEST_STORE_COMMIT
    cpu.amo = false;
#endif
    return;
  }

#ifdef CONFIG_RV_ZACAS
  if (funct5 == 0b00101) { // amocas
    uint64_t compare_lo = rd == 0 ? 0 : *dest;
    cpu.amo = true;
    switch (width) {
      case 1:
      case 2:
      case 4:
      case 8:
        rtl_lms(s, s0, src1, 0, width, MMU_DYNAMIC);
        if (amo_unsigned_operand(compare_lo, width) == amo_unsigned_operand(*s0, width)) {
          *s1 = *src2;
          rtl_sm(s, s1, src1, 0, width, MMU_DYNAMIC);
          IFDEF(CONFIG_AME_MEM_ACCESS_CHECK, if (aqrl) svstore_queue_update_fence(SVSTORE_FENCE_W));
        }
        rtl_mv(s, dest, s0);
        break;
      case 16:
        rtl_lms(s, s0, src1, 0, 8, MMU_DYNAMIC);
        rtl_lms(s, s1, src1, 8, 8, MMU_DYNAMIC);
        *t0 = rd == 0 ? 0 : *(dest + 1);
        if (compare_lo == *s0 && *t0 == *s1) {
          *s2 = *src2;
          *t0 = rs2 == 0 ? 0 : *(src2 + 1);
          rtl_sm(s, s2, src1, 0, 8, MMU_DYNAMIC);
          rtl_sm(s, t0, src1, 8, 8, MMU_DYNAMIC);
          IFDEF(CONFIG_AME_MEM_ACCESS_CHECK, if (aqrl) svstore_queue_update_fence(SVSTORE_FENCE_W));
        }
        if (rd) {
          rtl_mv(s, dest, s0);
          rtl_mv(s, dest + 1, s1);
        }
        break;
      default : assert(0);
    }
    cpu.amo = false;
    return ;
  }
#endif // CONFIG_RV_ZACAS

  cpu.amo = true;
  rtl_lms(s, s0, src1, 0, width, MMU_DYNAMIC);
  switch (funct5) {
    case 0b00001: rtl_mv (s, s1, src2); break;
    case 0b00000: rtl_add(s, s1, s0, src2); break;
    case 0b01000: rtl_or (s, s1, s0, src2); break;
    case 0b01100: rtl_and(s, s1, s0, src2); break;
    case 0b00100: rtl_xor(s, s1, s0, src2); break;
    case 0b10000: // amomin
      *s1 = amo_signed_operand(*s0, width) < amo_signed_operand(*src2, width) ? *s0 : *src2;
      break;
    case 0b10100: // amomax
      *s1 = amo_signed_operand(*s0, width) > amo_signed_operand(*src2, width) ? *s0 : *src2;
      break;
    case 0b11000: // amominu
      *s1 = amo_unsigned_operand(*s0, width) < amo_unsigned_operand(*src2, width) ? *s0 : *src2;
      break;
    case 0b11100: // amomaxu
      *s1 = amo_unsigned_operand(*s0, width) > amo_unsigned_operand(*src2, width) ? *s0 : *src2;
      break;
  }
  rtl_sm(s, s1, src1, 0, width, MMU_DYNAMIC);
  rtl_mv(s, dest, s0);
  cpu.amo = false;
  IFDEF(CONFIG_AME_MEM_ACCESS_CHECK, if (aqrl) svstore_queue_update_fence(SVSTORE_FENCE_W));
}
