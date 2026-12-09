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
#include <ame/matrix-profile.h>
#include "../local-include/csr.h"
#include "../local-include/intr.h"
#include "../local-include/rtl.h"
#include "../local-include/reg.h"
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include "ame/mstore_queue_wrapper.h"
#endif // CONFIG_AME_MEM_ACCESS_CHECK
#include "mcommon.h"
#include "ame/raw-fp4.h"
#include "ame/mstore.h"
#include "ame/raw-fp4.h"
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
    case MTYPECODE_MXFP4:
    case MTYPECODE_FP2PACK4:
    case MTYPECODE_FP2PACK5:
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

static const char *matrix_mldst_op(bool store, bool transpose, char m_name) {
  static const char *names[2][2][3] = {
    {{"mla", "mlb", "mlc"}, {"mlat", "mlbt", "mlct"}},
    {{"msa", "msb", "msc"}, {"msat", "msbt", "msct"}},
  };
  int idx = m_name == 'a' ? 0 : (m_name == 'b' ? 1 : 2);
  return names[store ? 1 : 0][transpose ? 1 : 0][idx];
}

static bool validate_raw_fp4_access(mcfg_t cfg, uint64_t mreg_id,
                                    char m_name) {
  bool raw_fp4 = is_raw_fp4(cfg) || (cfg.table_set == 0 && mreg_id < 4 &&
                  (cfg.type_code == MTYPECODE_INT4 || cfg.type_code == MTYPECODE_UINT4));
  if (is_raw_fp4_type_code(cfg) && !raw_fp4) {
    longjmp_exception(EX_II);
  }
  if (raw_fp4 && (mreg_id >= 4 || (m_name != 'a' && m_name != 'b'))) {
    longjmp_exception(EX_II);
  }
  return raw_fp4;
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
  uint8_t dsize = get_size(cpu.mcfg[td]);
  bool raw_fp4 = validate_raw_fp4_access(cpu.mcfg[td], td, m_name);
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

  uint64_t reg_rows = rmax_mreg;
  uint64_t reg_columns = cmax_mreg;
  uint64_t reg_row_bytes = raw_fp4 ? raw_fp4_packed_bytes(reg_columns)
                                   : reg_columns << dsize;
  matrix_profile_check_region(s, matrix_mldst_op(false, is_trans, m_name),
                              "dst", (int)td, reg_rows, reg_row_bytes,
                              raw_fp4 ? 0 : (1u << dsize),
                              m_name == 'c' ? "acc" : "ab");
  check_size(s, rmax_mreg, cmax_mreg, m_name, dsize, raw_fp4);
  exec_mld(s, reg_l(s->src1.reg), reg_l(s->src2.reg), td,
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
  uint8_t dsize = get_size(cpu.mcfg[ts3]);
  bool raw_fp4 = validate_raw_fp4_access(cpu.mcfg[ts3], ts3, m_name);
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

  uint64_t reg_rows = rmax_mreg;
  uint64_t reg_columns = cmax_mreg;
  uint64_t reg_row_bytes = raw_fp4 ? raw_fp4_packed_bytes(reg_columns)
                                   : reg_columns << dsize;
  matrix_profile_check_region(s, matrix_mldst_op(true, is_trans, m_name),
                              "src", (int)ts3, reg_rows, reg_row_bytes,
                              raw_fp4 ? 0 : (1u << dsize),
                              m_name == 'c' ? "acc" : "ab");
  check_size(s, rmax_mreg, cmax_mreg, m_name, dsize, raw_fp4);
  exec_mst(s, reg_l(s->src1.reg), reg_l(s->src2.reg), ts3,
    (int)rmax_mreg, (int)cmax_mreg, dsize, is_trans, m_name, raw_fp4);
}

static void matrix_whole_geometry(char m_name, bool raw_fp4,
                                  uint64_t *rows, uint64_t *row_bytes,
                                  uint64_t *row_byte_stride, int dsize) {
  if (matrix_tile_profile.enabled) {
    *rows = matrix_tile_profile.rows;
    *row_bytes = m_name == 'c' ? matrix_tile_profile.acc_row_bytes
                               : matrix_tile_profile.ab_row_bytes;
  } else {
    *rows = ROWNUM;
    *row_bytes = m_name == 'c' ? ARENUM8 : TRENUM8;
  }
  *row_byte_stride = *row_bytes;
  if (raw_fp4) *row_bytes *= 2;
  (void)dsize;
}

void mld_whole(Decode *s, char m_name) {
  uint64_t td = s->dest.reg;
  (void)validate_raw_fp4_access(cpu.mcfg[td], td, m_name);
  uint8_t dsize = m_name == 'c' ? 2 : 0;
  uint64_t rows, row_bytes, row_byte_stride;
  matrix_whole_geometry(m_name, false, &rows, &row_bytes, &row_byte_stride, dsize);
  matrix_profile_check_region(s, m_name == 'a' ? "mla.whole" : m_name == 'b' ? "mlb.whole" : "mlc.whole",
                              "dst", (int)td, rows, row_bytes, 1u << dsize,
                              m_name == 'c' ? "acc" : "ab");
  exec_mld(s, reg_l(s->src1.reg), row_byte_stride, td,
    (int)rows, (int)(row_bytes >> dsize), dsize, false, m_name, false);
}

void mst_whole(Decode *s, char m_name) {
  uint64_t ts3 = s->dest.reg;
  (void)validate_raw_fp4_access(cpu.mcfg[ts3], ts3, m_name);
  uint8_t dsize = m_name == 'c' ? 2 : 0;
  uint64_t rows, row_bytes, row_byte_stride;
  matrix_whole_geometry(m_name, false, &rows, &row_bytes, &row_byte_stride, dsize);
  matrix_profile_check_region(s, m_name == 'a' ? "msa.whole" : m_name == 'b' ? "msb.whole" : "msc.whole",
                              "src", (int)ts3, rows, row_bytes, 1u << dsize,
                              m_name == 'c' ? "acc" : "ab");
  exec_mst(s, reg_l(s->src1.reg), row_byte_stride, ts3,
    (int)rows, (int)(row_bytes >> dsize), dsize, false, m_name, false);
}

#endif // CONFIG_RV_AME
