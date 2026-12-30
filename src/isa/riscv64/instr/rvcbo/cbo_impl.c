/***************************************************************************************
* Copyright (c) 2020-2025 Institute of Computing Technology, Chinese Academy of Sciences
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

#include "cbo_impl.h"
#include "../local-include/intr.h"
#include "../local-include/trigger.h"
#include <common.h>
#include <rtl/rtl.h>
#include <device/mmio.h>
#include <cpu/decode.h>
#include <cpu/difftest.h>
#include <cpu/cpu.h>
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include <ame/svstore_queue_wrapper.h>
#endif // CONFIG_AME_MEM_ACCESS_CHECK

#define CACHE_BLOCK_SHIFT        6
#define CACHE_BLOCK_SIZE         (1UL << CACHE_BLOCK_SHIFT)
#define CACHE_BLOCK_MASK         (CACHE_BLOCK_SIZE - 1)

#define CACHE_OP_SPLIT_SIZE      8
#define CACHE_BLOCK_OPS          (CACHE_BLOCK_SIZE / CACHE_OP_SPLIT_SIZE)


#ifdef CONFIG_AME_MEM_ACCESS_CHECK
// In NEMU's cacheless memory model, invalidate and flush have the same data effect.
// The AME checker must distinguish them: only a CBIE-forced flush publishes same-block stores.
static bool inval_as_flush(void) {
  return (cpu.mode != MODE_M && menvcfg->cbie == 1) ||
         (cpu.mode == MODE_U && senvcfg->cbie == 1) ||
         MUXDEF(CONFIG_RVH, cpu.v && henvcfg->cbie == 1, false);
}
#endif

// CBIE permits invalidation when nonzero. CBZE and CBCFE are single bits.
static inline void check_cbo_permission(bool machine, bool supervisor, bool hypervisor) {
  bool virt = MUXDEF(CONFIG_RVH, cpu.v, false);
  if ((cpu.mode != MODE_M && !machine) || (!virt && cpu.mode == MODE_U && !supervisor)) {
    longjmp_exception(EX_II);
  }
  if (virt && ((cpu.mode == MODE_S && !hypervisor) ||
               (cpu.mode == MODE_U && !(hypervisor && supervisor)))) {
    longjmp_exception(EX_VI);
  }
}

static void paddr_check(paddr_t paddr, vaddr_t vaddr, int type) {
  check_paddr(paddr, 8, type, MEM_TYPE_WRITE, cpu.mode, vaddr);
  if (!in_pmem(paddr)) {
    cpu.trapInfo.tval = vaddr;
    cpu.amo = false;
    longjmp_exception(EX_SAF);
  }
}

// CMO/LR-SC interaction: an operation that touches the reservation set
// invalidates the local reservation, as required by the RISC-V LR/SC rules.
static void invalidate_lr_on_cmo(paddr_t paddr) {
  const uint64_t mask = (1UL << CONFIG_RESERVATION_SET_WIDTH) - 1;
  if (cpu.lr_valid && (((cpu.lr_addr ^ paddr) & ~mask) == 0)) {
    cpu.lr_valid = 0;
  }
}

static void trigger_check(vaddr_t vaddr){
#ifdef CONFIG_TDATA1_MCONTROL6
  vaddr_t block_addr = vaddr & ~CACHE_BLOCK_MASK;
  if (trigger_mcontrol6_active(cpu.TM)) {
    for (uint64_t offset = 0; offset < CACHE_BLOCK_SIZE; offset++) {
      trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_STORE, block_addr + offset, TRIGGER_NO_VALUE);
      trigger_handler(TRIG_TYPE_MCONTROL6, action, vaddr);
    }
  }
#endif // CONFIG_TDATA1_MCONTROL6
}

static paddr_t translate_and_check(vaddr_t vaddr, int type) {
  Logm("Checking mmu when MMU_DYN");
  trigger_check(vaddr);
  int mmu_ret = isa_mmu_check(vaddr, 8, type);
  paddr_t paddr = vaddr;
  if (mmu_ret == MMU_TRANSLATE) {
#ifdef CONFIG_RV_CFI
    // Clean/inval/flush use load permissions, but no CBO may access an SS page.
    bool old_cbo_access = cpu.cbo_access;
    cpu.cbo_access = true;
#endif
    paddr_t pg_base = isa_mmu_translate(vaddr, 8, type);
#ifdef CONFIG_RV_CFI
    cpu.cbo_access = old_cbo_access;
#endif
    int ret = pg_base & PAGE_MASK;
    if (ret == MEM_RET_OK) {
      paddr = pg_base | (vaddr & PAGE_MASK);
    }
    if (cpu.pbmt != 0 && ISDEF(CONFIG_RV_CBO_PBMT_CHECK)) {
      cpu.trapInfo.tval = vaddr;
      cpu.amo = false;
      longjmp_exception(EX_SAF);
    }
  }
  paddr_check(paddr, vaddr, type);
  return paddr;
}

static void not_translate_check(vaddr_t vaddr, int type) {
  trigger_check(vaddr);
  paddr_check(vaddr, vaddr, type);
}


static int convert_load_to_store_exception(int ori_cause) {
  switch (ori_cause) {
    case EX_LAF: case EX_LPF: case EX_LGPF: return  ori_cause + 2;
    default: return ori_cause;
  }
}


void cbo_zero(Decode *s){
  check_cbo_permission(menvcfg->cbze, senvcfg->cbze, MUXDEF(CONFIG_RVH, henvcfg->cbze, false));
  rtlreg_t* addr_p = dsrc1;

  not_translate_check(*addr_p, MEM_TYPE_WRITE);
  invalidate_lr_on_cmo(*addr_p);

  rtlreg_t block_addr = *addr_p & ~CACHE_BLOCK_MASK;
  for (uint64_t i = 0; i < CACHE_BLOCK_OPS; i++) {
    // write zero to block_addr
    rtl_sm(s, rz, &block_addr, 0, CACHE_OP_SPLIT_SIZE, MMU_DIRECT);
    block_addr += CACHE_OP_SPLIT_SIZE;
  }
}

void cbo_inval(Decode *s){
  check_cbo_permission(menvcfg->cbie, senvcfg->cbie, MUXDEF(CONFIG_RVH, henvcfg->cbie, false));
  int cause;
  PUSH_CONTEXT(&cause);
  if (cause) {
    pop_context();
    longjmp_exception(convert_load_to_store_exception(cause));
  } else {
    rtlreg_t* addr_p = dsrc1;

    not_translate_check(*addr_p, MEM_TYPE_READ);
    invalidate_lr_on_cmo(*addr_p);
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
    if (inval_as_flush()) {
      svstore_queue_update_cbo(*addr_p & ~CACHE_BLOCK_MASK, CACHE_BLOCK_SIZE);
    }
#endif

    // do nothing
    IFNDEF(CONFIG_DIFFTEST_REF_NEMU, difftest_skip_dut(1, 2));
    pop_context();
  }
}

void cbo_flush(Decode *s){
  check_cbo_permission(menvcfg->cbcfe, senvcfg->cbcfe, MUXDEF(CONFIG_RVH, henvcfg->cbcfe, false));
  int cause;
  PUSH_CONTEXT(&cause);
  if (cause) {
    pop_context();
    longjmp_exception(convert_load_to_store_exception(cause));
  } else {
    rtlreg_t *addr_p = dsrc1;

    not_translate_check(*addr_p, MEM_TYPE_READ);
    invalidate_lr_on_cmo(*addr_p);
    IFDEF(CONFIG_AME_MEM_ACCESS_CHECK, svstore_queue_update_cbo(*addr_p & ~CACHE_BLOCK_MASK, CACHE_BLOCK_SIZE));

    // do nothing
    IFNDEF(CONFIG_DIFFTEST_REF_NEMU, difftest_skip_dut(1, 2));
    pop_context();
  }
}

void cbo_clean(Decode *s){
  check_cbo_permission(menvcfg->cbcfe, senvcfg->cbcfe, MUXDEF(CONFIG_RVH, henvcfg->cbcfe, false));
  int cause;
  PUSH_CONTEXT(&cause);
  if (cause) {
    pop_context();
    longjmp_exception(convert_load_to_store_exception(cause));
  } else {
    rtlreg_t *addr_p = dsrc1;

    not_translate_check(*addr_p, MEM_TYPE_READ);
    invalidate_lr_on_cmo(*addr_p);
    IFDEF(CONFIG_AME_MEM_ACCESS_CHECK, svstore_queue_update_cbo(*addr_p & ~CACHE_BLOCK_MASK, CACHE_BLOCK_SIZE));

    // do nothing
    IFNDEF(CONFIG_DIFFTEST_REF_NEMU, difftest_skip_dut(1, 2));
    pop_context();
  }
}

/*
 * MMU impl
 */
void cbo_zero_mmu(Decode *s){
  check_cbo_permission(menvcfg->cbze, senvcfg->cbze, MUXDEF(CONFIG_RVH, henvcfg->cbze, false));
  rtlreg_t *addr_p = dsrc1;

  paddr_t base_addr_p = translate_and_check(*addr_p, MEM_TYPE_WRITE);
  invalidate_lr_on_cmo(base_addr_p);

  rtlreg_t block_addr = base_addr_p & ~CACHE_BLOCK_MASK;
  for (uint64_t i = 0; i < CACHE_BLOCK_OPS; i++) {
    // write zero to block_addr
    rtl_sm(s, rz, &block_addr, 0, CACHE_OP_SPLIT_SIZE, MMU_DIRECT);
    block_addr += CACHE_OP_SPLIT_SIZE;
  }
}

void cbo_inval_mmu(Decode *s){
  check_cbo_permission(menvcfg->cbie, senvcfg->cbie, MUXDEF(CONFIG_RVH, henvcfg->cbie, false));
  int cause;
  PUSH_CONTEXT(&cause);
  if (cause) {
    pop_context();
    longjmp_exception(convert_load_to_store_exception(cause));
  } else {

    rtlreg_t *addr_p = dsrc1;

    paddr_t paddr = translate_and_check(*addr_p, MEM_TYPE_READ);
    invalidate_lr_on_cmo(paddr);
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
    if (inval_as_flush()) {
      svstore_queue_update_cbo(paddr & ~CACHE_BLOCK_MASK, CACHE_BLOCK_SIZE);
    }
#endif

    IFNDEF(CONFIG_DIFFTEST_REF_NEMU, difftest_skip_dut(1, 2));
    pop_context();
  }
}

void cbo_flush_mmu(Decode *s){
  check_cbo_permission(menvcfg->cbcfe, senvcfg->cbcfe, MUXDEF(CONFIG_RVH, henvcfg->cbcfe, false));
  int cause;
  PUSH_CONTEXT(&cause);
  if (cause) {
    pop_context();
    longjmp_exception(convert_load_to_store_exception(cause));
  } else {
    rtlreg_t *addr_p = dsrc1;

    paddr_t paddr = translate_and_check(*addr_p, MEM_TYPE_READ);
    invalidate_lr_on_cmo(paddr);
    IFDEF(CONFIG_AME_MEM_ACCESS_CHECK, svstore_queue_update_cbo(paddr & ~CACHE_BLOCK_MASK, CACHE_BLOCK_SIZE));

    // do nothing
    IFNDEF(CONFIG_DIFFTEST_REF_NEMU, difftest_skip_dut(1, 2));
    pop_context();
  }
}

void cbo_clean_mmu(Decode *s){
  check_cbo_permission(menvcfg->cbcfe, senvcfg->cbcfe, MUXDEF(CONFIG_RVH, henvcfg->cbcfe, false));
  int cause;
  PUSH_CONTEXT(&cause);
  if (cause) {
    pop_context();
    longjmp_exception(convert_load_to_store_exception(cause));
  } else {

    rtlreg_t *addr_p = dsrc1;

    paddr_t paddr = translate_and_check(*addr_p, MEM_TYPE_READ);
    invalidate_lr_on_cmo(paddr);
    IFDEF(CONFIG_AME_MEM_ACCESS_CHECK, svstore_queue_update_cbo(paddr & ~CACHE_BLOCK_MASK, CACHE_BLOCK_SIZE));

    // do nothing
    IFNDEF(CONFIG_DIFFTEST_REF_NEMU, difftest_skip_dut(1, 2));
    pop_context();
  }
}
