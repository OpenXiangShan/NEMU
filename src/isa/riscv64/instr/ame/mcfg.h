/***************************************************************************************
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

#include <common.h>

#ifdef CONFIG_RV_AME

#include "cpu/exec.h"
#include "cpu/difftest/ame/amu_ctrl_queue_wrapper.h"
#include <ctrl/ame/cutest.h>
#ifdef CONFIG_SHARE_REF
#include "cpu/difftest/ame/msync_queue_wrapper.h"
#endif // CONFIG_SHARE_REF
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include "ame/mstore_queue_wrapper.h"
#include "ame/svstore_queue_wrapper.h"
#endif // CONFIG_AME_MEM_ACCESS_CHECK
#include "mcommon.h"
#include "../local-include/csr.h"
#include "../local-include/intr.h"
#include "../local-include/rtl.h"
#include "../local-include/reg.h"
#include <stdio.h>
#include "mcompute_impl.h"

def_EHelper(minit) {
  require_matrix();
  mstatus->ms = EXT_CONTEXT_INITIAL;
#ifdef CONFIG_RVH
  if (cpu.v) {
    vsstatus->ms = EXT_CONTEXT_INITIAL;
  }
#endif
  IFDEF(CONFIG_SHARE, csr_difftest_mark_dirty());
}

def_EHelper(msettilem) {
  require_matrix();
  mtilem->val = reg_l(s->src1.reg);
  mp_set_dirty();
}

def_EHelper(msettilemi) {
  require_matrix();
  mtilem->val = s->src2.imm;
  mp_set_dirty();
}

def_EHelper(msettilek) {
  require_matrix();
  mtilek->val = reg_l(s->src1.reg);
  mp_set_dirty();
}

def_EHelper(msettileki) {
  require_matrix();
  mtilek->val = s->src2.imm;
  mp_set_dirty();
}

def_EHelper(msettilen) {
  require_matrix();
  mtilen->val = reg_l(s->src1.reg);
  mp_set_dirty();
}

def_EHelper(msettileni) {
  require_matrix();
  mtilen->val = s->src2.imm;
  mp_set_dirty();
}

def_EHelper(msetcfg) {
  require_matrix();
  int idx = s->dest.reg;
  if (idx >= 8) {
    longjmp_exception(EX_II);
  }
  mcfg_t cfg;
  cfg.val = reg_l(s->src1.reg);
  if (!is_supported_mcfg(cfg)) {
    longjmp_exception(EX_II);
  }
  cpu.mcfg[idx].val = cfg.val;
  mp_set_dirty();
}

def_EHelper(mgetcfg) {
  require_matrix();
  int idx = s->src1.reg;
  if (idx >= 8) {
    longjmp_exception(EX_II);
  }
  if (s->dest.reg != 0) {
    reg_l(s->dest.reg) = cpu.mcfg[idx].val;
  }
}

def_EHelper(msyncreset) {
  require_matrix();
  int sync_idx = (int)s->src2.imm;
  if (sync_idx < 0 || sync_idx >= MSYNC) {
    longjmp_exception(EX_II);
  }
  cpu.msyncr[sync_idx] = 0;
#ifdef CONFIG_SHARE_REF
  msync_queue_emplace(0, sync_idx);
#endif // CONFIG_SHARE_REF
  mp_set_dirty();
}

def_EHelper(mrelease) {
  require_matrix();
  int sync_idx = (int)s->src2.imm;
  if (sync_idx < 0 || sync_idx >= MSYNC) {
    longjmp_exception(EX_II);
  }
#ifndef CONFIG_SHARE
  cpu.msyncr[sync_idx]++;
#endif
#ifdef CONFIG_DIFFTEST_AMU_CTRL
  amu_ctrl_queue_mrelease_emplace(sync_idx);
#endif // CONFIG_DIFFTEST_AMU_CTRL
#ifdef CONFIG_SHARE_CTRL
  cutest_mrelease_emplace(sync_idx);
#endif // CONFIG_SHARE_CTRL
#if !defined(CONFIG_SHARE) && defined(CONFIG_AME_MEM_ACCESS_CHECK)
  mstore_queue_update_mrelease(sync_idx, cpu.msyncr[sync_idx]);
#endif // !CONFIG_SHARE && CONFIG_AME_MEM_ACCESS_CHECK
  mp_set_dirty();
}

def_EHelper(macquire) {
  require_matrix();
  int sync_idx = (int)s->src2.imm;
  if (sync_idx < 0 || sync_idx >= MSYNC) {
    longjmp_exception(EX_II);
  }
  // Do nothing in NEMU.
#ifndef CONFIG_SHARE
  Assert(cpu.msyncr[sync_idx] >= reg_l(s->src1.reg),
    "Value(%ld) in msync register %d is not enough.", reg_l(s->src1.reg), sync_idx);
#elif defined(CONFIG_SHARE_REF)
  if (cpu.msyncr[sync_idx] < reg_l(s->src1.reg)) {
    Log("Value(%ld) in msync register %d is not enough.", reg_l(s->src1.reg), sync_idx);
  }
#else // controller mode
  nemu_state.state = NEMU_WAIT;
  nemu_state.wait_r = sync_idx;
  nemu_state.wait_val = reg_l(s->src1.reg);
#endif
#ifdef CONFIG_SHARE_REF
  msync_queue_emplace(1, sync_idx);
#endif // CONFIG_SHARE_REF
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
  mstore_queue_update_acquire(sync_idx, reg_l(s->src1.reg));
#endif // CONFIG_AME_MEM_ACCESS_CHECK
}

def_EHelper(mfence)  {
  require_matrix();
  IFDEF(CONFIG_AME_MEM_ACCESS_CHECK, svstore_queue_update_fence(SVSTORE_FENCE_W | SVSTORE_FENCE_O));
#ifdef CONFIG_SHARE_REF
  msync_queue_emplace(2, 0);
#endif // CONFIG_SHARE_REF
}

#endif // CONFIG_RV_AME
