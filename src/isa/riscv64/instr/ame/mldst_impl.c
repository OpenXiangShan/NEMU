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

#include <common.h>

#if defined(CONFIG_RV_AME)

#include <limits.h>
#include <stdint.h>

#include "cpu/cpu.h"
#include "cpu/exec.h"
#include "mldst_impl.h"
#include "mreg.h"
#include "../local-include/csr.h"
#include "../local-include/intr.h"
#include "../local-include/rtl.h"
#include "../local-include/reg.h"
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include "ame/mstore_queue_wrapper.h"
#endif // CONFIG_AME_MEM_ACCESS_CHECK
#include "mcommon.h"
#include "ame/raw-fp4.h"
#include <ame/matrix-memory.h>
#include "ame/mstore.h"

#ifdef PRINT_AMUCTRLIO
#include <stdio.h>
#endif

uint8_t get_size(mcfg_t cfg) {
  uint8_t dsize = 0;
  switch (cfg.type_code) {
    case MTYPECODE_INT8:
    case MTYPECODE_UINT8:
    case MTYPECODE_FP8E5M2:
    case MTYPECODE_FP8E4M3:
    case MTYPECODE_INT4:
    case MTYPECODE_UINT4:
    case MTYPECODE_NVFP4:
    case MTYPECODE_MXFP8E5M2:
    case MTYPECODE_MXFP8E4M3:
    case MTYPECODE_MXINT4:
    case MTYPECODE_MXFP4:
      dsize = 0;
      break;
    case MTYPECODE_FP16:
    case MTYPECODE_BF16:
      dsize = 1;
      break;
    case MTYPECODE_INT32:
    case MTYPECODE_TF32:
    case MTYPECODE_FP32:
      dsize = 2;
      break;
    default:
      longjmp_exception(EX_II);
      break;
  }
  return dsize;
}

void check_size(Decode *s, uint64_t rmax_mreg, uint64_t cmax_mreg,
                char m_name, uint8_t dsize, bool raw_fp4) {
  // Validate CSR values before narrowing them for the int-based memory API.
  bool valid = rmax_mreg <= ROWNUM && rmax_mreg <= INT_MAX &&
               cmax_mreg <= INT_MAX;
  switch (m_name) {
    case 'a': case 'b':
      if (cmax_mreg > (raw_fp4 ? TRENUM8 * 2 : TRENUM8 / (1 << dsize))) {
        valid = false;
      }
      break;
    case 'c':
      if (raw_fp4 || cmax_mreg > ARENUM8 / (1 << dsize)) {
        valid = false;
      }
      break;
    case 'm':
      break;
    default:
      valid = false;
      break;
  }
  if (!valid) {
    longjmp_exception(EX_II);
  }
}

static bool packed_tr_access(mcfg_t cfg, unsigned reg) {
  if (reg >= 4 && scale_group_size(cfg)) longjmp_exception(EX_II);
  return reg < 4 && is_supported_mcfg(cfg) && get_pack(cfg) == 2;
}

void exec_mld(Decode *s, uint64_t base_addr, uint64_t row_byte_stride,
              uint64_t td, int row, int column, uint8_t dsize,
              bool is_trans, char m_name, bool raw_fp4) {

#ifdef PRINT_AMUCTRLIO
  fprintf(stderr,
    "[AmuCtrlIO] op=1 \n"
    "            ms=%ld, ls=0, transpose=%d, baseVAddr=%#lx, stride=%#lx\n"
    "            row=%d, col=%d, width=%#x, m_name=%c\n",
    td, is_trans, base_addr, row_byte_stride, row, column, dsize, m_name);
#endif

  if (raw_fp4) {
    if (raw_fp4_matrix_access(s, base_addr, row_byte_stride, row, column,
                              is_trans, false, m_name, td)) {
      mp_set_dirty();
#ifdef CONFIG_AME_TILEREG_UB_CHECK
      // UB tracking uses the byte containing the final written element.
      ame_matrix_region_mark_write(td, row, ((uint64_t)column + 1) / 2,
                                  s->pc);
#endif // CONFIG_AME_TILEREG_UB_CHECK
    }
    return;
  }

  mp_set_dirty();

  rtl_lmm(s, &base_addr, &row_byte_stride,
    row, column, dsize, is_trans,
    MMU_TRANSLATE, m_name, td);
#ifdef CONFIG_AME_TILEREG_UB_CHECK
  // Track the register rectangle in instruction order, including deferred REF loads.
  ame_matrix_region_mark_write(td, row, (uint64_t)column << dsize,
                              s->pc);
#endif // CONFIG_AME_TILEREG_UB_CHECK
}

void exec_mst(Decode *s, uint64_t base_addr, uint64_t row_byte_stride,
              uint64_t ts3, int row, int column, uint8_t dsize,
              bool is_trans, char m_name, bool raw_fp4) {
#ifdef PRINT_AMUCTRLIO
  fprintf(stderr,
    "[AmuCtrlIO] op=1 \n"
    "            ms=%ld, ls=1, transpose=%d, baseVAddr=%#lx, stride=%#lx\n"
    "            row=%d, col=%d, width=%#x, m_name=%c\n",
    ts3, is_trans, base_addr, row_byte_stride, row, column, dsize, m_name);
#endif

  if (raw_fp4) {
#ifdef CONFIG_AME_TILEREG_UB_CHECK
    ame_matrix_region_check_read(ts3, row, ((uint64_t)column + 1) / 2, s->pc);
#endif // CONFIG_AME_TILEREG_UB_CHECK
    if (raw_fp4_matrix_access(s, base_addr, row_byte_stride, row, column,
                              is_trans, true, m_name, ts3)) {
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
      mstore_queue_emplace(base_addr, row_byte_stride, row, column,
                           MSEW_FP4, is_trans);
#endif // CONFIG_AME_MEM_ACCESS_CHECK
    }
    return;
  }

#ifdef CONFIG_AME_TILEREG_UB_CHECK
  ame_matrix_region_check_read(ts3, row, (uint64_t)column << dsize, s->pc);
#endif // CONFIG_AME_TILEREG_UB_CHECK
  rtl_smm(s, &base_addr, &row_byte_stride,
    row, column, dsize, is_trans,
    MMU_TRANSLATE, m_name, ts3);

#ifdef CONFIG_AME_MEM_ACCESS_CHECK
  mstore_queue_emplace(base_addr, row_byte_stride, row, column, dsize, is_trans);
#endif // CONFIG_AME_MEM_ACCESS_CHECK
}

static void mld_whole(Decode *s, char m_name);
static void mst_whole(Decode *s, char m_name);

void mld(Decode *s, bool is_trans, char m_name) {
  uint64_t td = s->dest.reg;

  // Matrix load/store instructions encode an operand class (A/B/C) that
  // determines the register class: A/B accesses use tr0-tr3 and C accesses
  // use acc0-acc3. A mismatch is an illegal instruction (load-store.adoc).
  if (m_name == 'a' || m_name == 'b') {
    if (td > 3) { longjmp_exception(EX_II); }
  } else if (m_name == 'c') {
    if (td < 4) { longjmp_exception(EX_II); }
  }
  uint64_t row_byte_stride = reg_l(s->src2.reg);
  if (!is_trans && row_byte_stride == 0) {
    mld_whole(s, m_name);
    return;
  }
  uint8_t dsize = get_size(cpu.mcfg[td]);
  bool raw_fp4 = packed_tr_access(cpu.mcfg[td], td);
  uint64_t rmax_mreg = 0, cmax_mreg = 0;

  switch (m_name) {
    case 'a':
      rmax_mreg = mtilem->val;
      cmax_mreg = mtilek->val;
      break;
    case 'b':
      rmax_mreg = mtilen->val;
      cmax_mreg = mtilek->val;
      break;
    case 'c':
      rmax_mreg = mtilem->val;
      cmax_mreg = mtilen->val;
      break;
    default:
      Assert(false, "mld %c: invalid matrix selection!\n", m_name);
      break;
  }

  check_size(s, rmax_mreg, cmax_mreg, m_name, dsize, raw_fp4);
  exec_mld(s, reg_l(s->src1.reg), row_byte_stride, td,
    (int)rmax_mreg, (int)cmax_mreg, dsize, is_trans, m_name, raw_fp4);
}

void mst(Decode *s, bool is_trans, char m_name) {
  uint64_t ts3 = s->dest.reg;

  // Mirror of mld(): enforce the A/B/C register class on stores.
  if (m_name == 'a' || m_name == 'b') {
    if (ts3 > 3) { longjmp_exception(EX_II); }
  } else if (m_name == 'c') {
    if (ts3 < 4) { longjmp_exception(EX_II); }
  }
  uint64_t row_byte_stride = reg_l(s->src2.reg);
  if (!is_trans && row_byte_stride == 0) {
    mst_whole(s, m_name);
    return;
  }
  uint8_t dsize = get_size(cpu.mcfg[ts3]);
  bool raw_fp4 = packed_tr_access(cpu.mcfg[ts3], ts3);
  uint64_t rmax_mreg = 0, cmax_mreg = 0;

  switch (m_name) {
    case 'a':
      rmax_mreg = mtilem->val;
      cmax_mreg = mtilek->val;
      break;
    case 'b':
      rmax_mreg = mtilen->val;
      cmax_mreg = mtilek->val;
      break;
    case 'c':
      rmax_mreg = mtilem->val;
      cmax_mreg = mtilen->val;
      break;
    default:
      Assert(false, "mst %c: invalid matrix selection!\n", m_name);
      break;
  }

  check_size(s, rmax_mreg, cmax_mreg, m_name, dsize, raw_fp4);
  exec_mst(s, reg_l(s->src1.reg), row_byte_stride, ts3,
    (int)rmax_mreg, (int)cmax_mreg, dsize, is_trans, m_name, raw_fp4);
}

static void mld_whole(Decode *s, char m_name) {
  uint64_t td = s->dest.reg;
  uint8_t dsize = m_name == 'c' ? 2 : 0;
  uint64_t row_byte_stride = m_name == 'c' ? ARENUM8 : TRENUM8;

  exec_mld(s, reg_l(s->src1.reg), row_byte_stride, td,
    ROWNUM, m_name == 'c' ? ARENUM32 : TRENUM8,
    dsize, false, m_name, false);
}

static void mst_whole(Decode *s, char m_name) {
  uint64_t ts3 = s->dest.reg;
  uint8_t dsize = m_name == 'c' ? 2 : 0;
  uint64_t row_byte_stride = m_name == 'c' ? ARENUM8 : TRENUM8;

  exec_mst(s, reg_l(s->src1.reg), row_byte_stride, ts3,
    ROWNUM, m_name == 'c' ? ARENUM32 : TRENUM8,
    dsize, false, m_name, false);
}

void scale_ldst(Decode *s, bool is_b, bool transpose, bool store) {
  unsigned reg = s->dest.reg;
  if (reg >= 4) longjmp_exception(EX_II);
  uint64_t stride = reg_l(s->src2.reg);
  uint64_t base = reg_l(s->src1.reg);
  unsigned rows = ROWNUM, groups = SCALE_ROW_BYTES;
  if (!transpose && stride == 0) {
    stride = SCALE_ROW_BYTES;
  } else {
    mcfg_t cfg = cpu.mcfg[reg];
    unsigned group = scale_group_size(cfg);
    if (!group) longjmp_exception(EX_II);
    uint64_t r = is_b ? mtilen->val : mtilem->val;
    uint64_t k = mtilek->val;
    if (r > ROWNUM || k > TRENUM8 * get_pack(cfg)) longjmp_exception(EX_II);
    rows = r;
    groups = (k + group - 1) / group;
  }
  if (!rows || !groups) return;
  if (scale_matrix_access(s, base, stride, rows, groups, transpose, store,
                          is_b ? 'b' : 'a', reg)) {
    if (!store) mp_set_dirty();
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
    if (store) mstore_queue_emplace(base, stride, rows, groups, MSEW_SCALE, transpose);
#endif
  }
}

#endif // CONFIG_RV_AME
