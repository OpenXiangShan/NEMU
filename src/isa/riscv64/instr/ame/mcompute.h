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
#include "mreg.h"
#include "../local-include/csr.h"
#include "../local-include/intr.h"
#include "../local-include/rtl.h"
#include "../local-include/reg.h"
#include <cpu/cpu.h>
#include <cpu/difftest/ame/amu_ctrl_queue_wrapper.h>
#include <ctrl/ame/cutest.h>
#include "mcommon.h"
#include "mcompute_impl.h"
#include "rtl/fp.h"

// #define PRINT_AMUCTRLIO

#ifdef PRINT_AMUCTRLIO
#include <stdio.h>
#endif // PRINT_AMUCTRLIO

def_EHelper(mmacc) {
  // Check MS
  require_matrix();
  uint64_t tile_m = mtilem->val;
  uint64_t tile_k = mtilek->val;
  uint64_t tile_n = mtilen->val;
  uint64_t ts1 = s->src1.reg;
  uint64_t ts2 = s->src2.reg;
  uint64_t td = s->dest.reg;
  mcfg_t dmcfg = cpu.mcfg[td];
  mcfg_t s1mcfg = cpu.mcfg[ts1];
  mcfg_t s2mcfg = cpu.mcfg[ts2];
  uint8_t dsize = get_size(dmcfg);
  uint8_t s1size = get_size(s1mcfg);
  uint8_t s2size = get_size(s2mcfg);
  // Check validity of tile size
  bool tilem_valid = tile_m <= ROWNUM;
  bool tilen_valid = tile_n <= ROWNUM &&
                     tile_n <= (ARENUM8 >> dsize);
  bool tilek_valid = tile_k <= (TRENUM8 >> s1size) * get_pack(s1mcfg) &&
                     tile_k <= (TRENUM8 >> s2size) * get_pack(s2mcfg);
  if (!tilem_valid || !tilen_valid || !tilek_valid) {
    longjmp_exception(EX_II);
  }
  mmacc_type_t mmacc_type = get_mmacc_type(s1mcfg, s2mcfg, dmcfg);
  if (mmacc_type == MMACC_TYPE_INVALID) {
    longjmp_exception(EX_II);
  }
  bool scaled = scale_group_size(s1mcfg) != 0;
  if ((scaled && ISDEF(CONFIG_FPU_NONE)) ||
      (mmacc_type == MMACC_TYPE_FLOAT && mfrm->val > FPCALL_RM_RMM)) {
    longjmp_exception(EX_II);
  }
  mp_set_dirty();
#ifdef CONFIG_AME_TILEREG_UB_CHECK
  if (tile_m != 0 && tile_n != 0 && tile_k != 0) {
    ame_matrix_region_check_read(ts1, tile_m, ((tile_k + get_pack(s1mcfg) - 1) / get_pack(s1mcfg)) << s1size, s->pc);
    ame_matrix_region_check_read(ts2, tile_n, ((tile_k + get_pack(s2mcfg) - 1) / get_pack(s2mcfg)) << s2size, s->pc);
    ame_matrix_region_check_read(td, tile_m, tile_n << dsize, s->pc);
  }
#endif // CONFIG_AME_TILEREG_UB_CHECK
#ifndef CONFIG_SHARE_REF
  // When NEMU is not used as a reference model, execute MMA here directly.
  if (mmacc_type == MMACC_TYPE_INTEGER) {
#ifdef CONFIG_AME_MMACC_VECTORIZE
    bool auto_vectorized = try_auto_vectorized_int8_mmacc(
      td, ts1, ts2, tile_m, tile_n, tile_k,
      dmcfg.type_code, s1mcfg.type_code, s2mcfg.type_code,
      msaten->val
    );
    if (!auto_vectorized) {
#endif
      scalar_int_mmacc(td, ts1, ts2, tile_m, tile_n, tile_k,
                       s1mcfg, s2mcfg, dsize);
#ifdef CONFIG_AME_MMACC_VECTORIZE
    }
#endif
    // Sticky saturation flag, mirrored into mcsr the same way mfflags is.
    mcsr->msat = msat->val;
  } else if (scaled) {
    mfflags->val |= scaled_mmacc(td, ts1, ts2, tile_m, tile_n, tile_k, s1mcfg, mfrm->val);
    mcsr->mfflags = mfflags->val;
  } else /* MMACC_TYPE_FLOAT */ {
#ifndef CONFIG_FPU_NONE
    unsigned rm = mfrm->val;
    float_mmacc_type_t float_mmacc_type = get_float_mmacc_type(
      dmcfg.type_code, s1mcfg.type_code, s2mcfg.type_code
    );
#ifdef CONFIG_AME_MMACC_VECTORIZE
    ame_fp_matrix_begin(rm);
    bool auto_vectorized = try_auto_vectorized_float_mmacc(
      td, ts1, ts2, tile_m, tile_n, tile_k,
      float_mmacc_type, rm
    );
    uint32_t flags = ame_fp_matrix_end();
    if (!auto_vectorized) {
#endif // CONFIG_AME_MMACC_VECTORIZE
      scalar_float_mmacc(td, ts1, ts2, tile_m, tile_n, tile_k, float_mmacc_type, rm);
#ifdef CONFIG_AME_MMACC_VECTORIZE
    } else {
      const uint32_t matrix_fp_mask = FPCALL_EX_NX | FPCALL_EX_UF |
                                      FPCALL_EX_OF | FPCALL_EX_NV;
      mfflags->val |= flags & matrix_fp_mask;
      mcsr->mfflags = mfflags->val;
    }
#endif // CONFIG_AME_MMACC_VECTORIZE
#else // CONFIG_FPU_NONE
    longjmp_exception(EX_II);
#endif // CONFIG_FPU_NONE
  }
#endif // CONFIG_SHARE_REF
#ifdef CONFIG_AME_TILEREG_UB_CHECK
  if (tile_m != 0 && tile_n != 0 && tile_k != 0) {
    ame_matrix_region_mark_write(td, tile_m, tile_n << dsize, s->pc);
  }
#endif // CONFIG_AME_TILEREG_UB_CHECK
#if defined(CONFIG_DIFFTEST_AMU_CTRL) || defined(CONFIG_SHARE_CTRL) || defined(PRINT_AMUCTRLIO)
  uint8_t event_s1 = get_mma_op_amuctrl(s1mcfg.type_code);
  uint8_t event_s2 = get_mma_op_amuctrl(s2mcfg.type_code);
  uint8_t event_d = get_mma_op_amuctrl(dmcfg.type_code);
  bool is_float_mmacc = mmacc_type == MMACC_TYPE_FLOAT;
  uint8_t event_rm = is_float_mmacc ? mfrm->val : mxrm->val;
#endif
#ifdef CONFIG_DIFFTEST_AMU_CTRL
  amu_ctrl_queue_mma_emplace(
    td, event_rm, msaten->val, is_float_mmacc, scaled, ts1, ts2,
    mtilem->val, mtilen->val, mtilek->val,
    event_s1, event_s2, event_d
  );
#endif // CONFIG_DIFFTEST_AMU_CTRL
#ifdef CONFIG_SHARE_CTRL
  cutest_mma_emplace(
    td, event_rm, msaten->val, is_float_mmacc, scaled, ts1, ts2,
    mtilem->val, mtilen->val, mtilek->val,
    event_s1, event_s2, event_d
  );
#endif // CONFIG_SHARE_CTRL
#ifdef PRINT_AMUCTRLIO
  fprintf(stderr,
    "[AmuCtrlIO] op=0 \n"
    "            md=%ld, sat=%ld, isfp=%d, block_scaled=%d, ms1=%ld, ms2=%ld\n"
    "            mtilem=%ld, mtilen=%ld, mtilek=%ld, types1=%#x, types2=%#x, typed=%#x\n",
    td, msaten->val, is_float_mmacc, scaled, ts1, ts2,
    mtilem->val, mtilen->val, mtilek->val,
    event_s1, event_s2, event_d);
#endif // PRINT_AMUCTRLIO
}

def_EHelper(mzero) {
  require_matrix();
  mp_set_dirty();
#ifndef CONFIG_SHARE_REF
  if (s->dest.reg >= 4) {
    for (int i = 0; i < ROWNUM; i++) {
      for (int j = 0; j < ARENUM64; j++) {
        set_mreg(s->dest.reg, i, j, 0, 3);
      }
    }
  } else {
    memset(cpu.mscale[s->dest.reg], 0, sizeof(cpu.mscale[0]));
    for (int i = 0; i < ROWNUM; i++) {
      for (int j = 0; j < TRENUM64; j++) {
        set_mreg(s->dest.reg, i, j, 0, 3);
      }
    }
  }
#endif // CONFIG_SHARE_REF
#ifdef CONFIG_AME_TILEREG_UB_CHECK
  ame_matrix_region_mark_write(s->dest.reg, ROWNUM,
                              s->dest.reg >= 4 ? ARENUM8 : TRENUM8,
                              s->pc);
#endif // CONFIG_AME_TILEREG_UB_CHECK
#ifdef CONFIG_DIFFTEST_AMU_CTRL
  amu_ctrl_queue_mzero_emplace(true, s->dest.reg);
#endif // CONFIG_DIFFTEST_AMU_CTRL
#ifdef CONFIG_SHARE_CTRL
  cutest_mzero_emplace(true, s->dest.reg);
#endif // CONFIG_SHARE_CTRL
}

#endif // CONFIG_RV_AME
