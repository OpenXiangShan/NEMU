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

#include "cpu/decode.h"
#include "debug.h"
#include "macro.h"
#include "memory/paddr.h"
#include "memory/store_log_hash.h"
#include "rtl/rtl.h"
#include <common.h>
#include <stdint.h>
#include <string.h>
#include <sys/cdefs.h>
#ifdef CONFIG_RVV

#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include <ame/mstore_queue_wrapper.h>
#include <ame/svstore_queue_wrapper.h>
#endif // CONFIG_AME_MEM_ACCESS_CHECK
#include <cpu/cpu.h>
#include <cpu/jit.h>
#include <cpu/ref.h>
#include <cpu/difftest.h>
#include "vldst_impl.h"
#include "vcompute_impl.h"
#include "../local-include/intr.h"
#include "../local-include/trigger.h"

word_t fofvl = 0;
word_t vstvaltmp = 0;
word_t stvaltmp  = 0;
word_t mtvaltmp  = 0;

void isa_vec_misalign_data_addr_check(vaddr_t vaddr, int len, int type);
// reference: v_ext_macros.h in riscv-isa-sim

static inline bool skip_empty_vldst(Decode *s) {
  if (!check_vstart_ignore(s)) {
    return false;
  }

  // predecode_vls() marks the CPU before dispatching to a vector memory helper.
  // An empty vector operation must clear that transient state before returning.
  cpu.isVldst = false;
  cpu.isVecUnitStore = false;
  return true;
}

static void isa_emul_check(int emul, int nfields) {
  if (emul > 3) {
    Loge("vector EMUL > 8 happen: EMUL:%d\n", (1 << emul));
    longjmp_exception(EX_II);
  }
  if (emul < -3) {
    Loge("vector EMUL < 1/8 happen: EMUL:1/%d\n", 1 << (-emul));
    longjmp_exception(EX_II);
  }
  int real_emul = 1 << (emul < 0 ? 0 : emul);
  if (real_emul * nfields > 8) {
    Loge("vector EMUL * NFIELDS > 8 happen: EMUL:%s%d NFIELDS:%d\n",
      emul > 0 ? "" : "1/",
      emul > 0 ? real_emul : (1 << (-emul)),
      nfields
    );
    longjmp_exception(EX_II);
  }
}

static void vstore_check(int mode, Decode *s) {
  int eew = 0;
  switch(s->v_width) {
    case 1: eew = 0; break;
    case 2: eew = 1; break;
    case 4: eew = 2; break;
    case 8: eew = 3; break;
    default: Loge("illegal v_width: %d\n", s->v_width);
    longjmp_exception(EX_II); break;
  }
  uint64_t veew = mode == MODE_MASK ? 1 : 8 << eew;
  uint64_t vsew = 8 << vtype->vsew;
  double vflmul = compute_vflmul();
  float vemul = mode == MODE_MASK ? 1 : ((float)veew / vsew * vflmul);
  uint64_t emul = vemul < 1 ? 1 : vemul;
  if (!(vemul >= 0.125 && vemul <= 8)) {
    Loge("illegal EMUL: %f\n", vemul);
    longjmp_exception(EX_II);
  }
  require_aligned(id_dest->reg, vemul);
  uint64_t nf = s->v_nf + 1;
  if (!((nf * emul <= 8) && (id_dest->reg + nf * emul <= 32))) {
    Loge("illegal NFIELDS: %lu EMUL: %lu\n", nf, emul);
    longjmp_exception(EX_II);
  }
}

static void vload_check(int mode, Decode *s) {
  vstore_check(mode, s);
  require_vm(s);
}

static void index_vstore_check(Decode *s) {
  int eew = vtype->vsew;
  int elt_width = 0;
  switch(s->v_width) {
    case 1: elt_width = 0; break;
    case 2: elt_width = 1; break;
    case 4: elt_width = 2; break;
    case 8: elt_width = 3; break;
    default: break;
  }
  double vflmul = compute_vflmul();
  float vemul = (float)(8 << elt_width) / (8 << eew) * vflmul;
    if (!(vemul >= 0.125 && vemul <= 8)) {
    Loge("illegal EMUL: %f\n", vemul);
    longjmp_exception(EX_II);
  }

  uint64_t flmul = vflmul < 1 ? 1 : vflmul;

  require_aligned(id_dest->reg, vflmul);
  require_aligned(id_src2->reg, vemul);

  uint64_t nf = s->v_nf + 1;
  if (!((nf * flmul <= 8) && (id_dest->reg + nf * flmul <= 32))) {
    Loge("illegal NFIELDS: %lu LMUL: %lu\n", nf, flmul);
    longjmp_exception(EX_II);
  }
}

static void index_vload_check(Decode *s) {
  index_vstore_check(s);
  int eew = vtype->vsew;
  int elt_width = 0;
  switch(s->v_width) {
    case 1: elt_width = 0; break;
    case 2: elt_width = 1; break;
    case 4: elt_width = 2; break;
    case 8: elt_width = 3; break;
    default: break;
  }
  uint64_t nf = s->v_nf + 1;
  double vflmul = compute_vflmul();
  float vemul = (float)(8 << elt_width) / (8 << eew) * vflmul;
  uint64_t flmul = vflmul < 1 ? 1 : vflmul;
  for (uint64_t idx = 0; idx < nf; idx++) {
    uint64_t seg_vd = id_dest->reg + idx * flmul;
    if (elt_width > eew) {
      if (seg_vd != id_src2->reg) {
        require_noover(seg_vd, vflmul, id_src2->reg, vemul);
      }
    } else if (elt_width < eew) {
      if (vemul < 1) {
        require_noover(seg_vd, vflmul, id_src2->reg, vemul);
      } else {
        require_noover_widen(seg_vd, vflmul, id_src2->reg, vemul);
      }
    }
    if (nf >= 2) {
      require_noover(seg_vd, vflmul, id_src2->reg, vemul);
    }
  }
  require_vm(s);
}

#ifndef CONFIG_SHARE
__attribute__((unused))
static inline unsigned gen_mask_for_unit_stride(Decode *s, int eew, vstart_t *vstart, uint64_t vl_val,
    uint8_t * restrict masks) {
  unsigned count = 0;
  switch (eew) {
  case 0: {
    for (word_t i = vstart->val; i < vl_val; i++) {
      masks[i] = (s->vm != 0 || get_mask(0, i)) ? 0xff : 0;
      Logm("masks[%ld] = %x", i, masks[i]);
      count += masks[i] != 0;
    };
    break;
  }
  case 1: {
    uint16_t *x_masks = (uint16_t *)masks;
    for (uint64_t i = vstart->val; i < vl_val; i++) {
      Assert(vl_val <= 64, "vl_val > 64");
      x_masks[i] = (s->vm != 0 || get_mask(0, i)) ? 0xffff : 0;
      Logm("xmasks[%ld] = %x", i, x_masks[i]);
      count += x_masks[i] != 0;
    };
    break;
  }
  case 2: {
    uint32_t *x_masks = (uint32_t *)masks;
    for (uint64_t i = vstart->val; i < vl_val; i++) {
      Assert(vl_val <= 32, "vl_val > 32");
      x_masks[i] = (s->vm != 0 || get_mask(0, i)) ? ~0U : 0;
      Logm("xmasks[%ld] = %x", i, x_masks[i]);
      count += x_masks[i] != 0;
    };
    break;
  }
  case 3: {
    uint64_t *x_masks = (uint64_t *)masks;
    for (uint64_t i = vstart->val; i < vl_val; i++) {
      Assert(vl_val <= 16, "vl_val > 16");
      x_masks[i] = (s->vm != 0 || get_mask(0, i)) ? ~(0UL) : 0;
      Logm("xmasks[%ld] = %lx", i, x_masks[i]);
      count += x_masks[i] != 0;
    }
    break;
  }
  default:
    Assert(0, "eew >= 4 is reserved");
  }
  return count;
}

#endif // CONFIG_SHARE

#ifdef CONFIG_MULTICORE_DIFF
extern bool need_read_golden_mem;

uint32_t vec_laod_mul = 0;
uint64_t vec_read_golden_mem_addr = 0;
uint64_t vec_read_golden_mem_data = 0;

uint64_t vec_load_diffteset_buf[8] = {0};

uint64_t vec_load_difftest_addr_queue[128] = {0};
uint64_t vec_load_difftest_data_queue[128] = {0};
uint8_t  vec_load_difftest_len_queue[128]  = {0};
uint32_t vec_load_difftest_info_queue_cnt = 0;

void init_vec_load_difftest_info(int mul, int vd) {
  vec_laod_mul = mul;
  for (int i = 0; i < mul; i++) {
    set_vec_dual_difftest_reg(i, 0, cpu.vr[vd+i]._64[0], 3);
    set_vec_dual_difftest_reg(i, 1, cpu.vr[vd+i]._64[1], 3);
  }
  vec_load_difftest_info_queue_cnt = 0;
}

void set_vec_load_difftest_info(int fn, int len) {
  vec_load_diffteset_buf[fn] = vec_read_golden_mem_data;
  vec_load_difftest_addr_queue[vec_load_difftest_info_queue_cnt] = vec_read_golden_mem_addr;
  vec_load_difftest_data_queue[vec_load_difftest_info_queue_cnt] = vec_read_golden_mem_data;
  vec_load_difftest_len_queue[vec_load_difftest_info_queue_cnt]  = len;
  vec_load_difftest_info_queue_cnt ++;
}
#endif // CONFIG_MULTICORE_DIFF

#if (defined(CONFIG_PERF_OPT_SHARE) || defined(CONFIG_PERF_OPT)) && defined(CONFIG_RISCV_JIT)
static bool try_vload_ram(Decode *s, unsigned vd, vaddr_t base, uint64_t first, uint64_t size, bool whole);
static bool try_vstore_ram(unsigned vd, vaddr_t base, unsigned first, unsigned size, unsigned width);
#endif

void vld(Decode *s, int mode, int mmu_mode) {
  vload_check(mode, s);
  // All vloads that complete successfully are set to dirtyVS.
  if (vl->val == 0 && vstart->val == 0) {
    vp_set_dirty();
  }
  if (skip_empty_vldst(s)) return;
  uint64_t nf, fn, vl_val, ori_vstart, base_addr, vd, addr, is_unit_stride;
  int64_t stride;
  int eew, emul, vemul;

  // s->v_width is the bytes of a unit
  // eew is the coding like vsew
  eew = 0;
  switch(s->v_width) {
    case 1: eew = 0; break;
    case 2: eew = 1; break;
    case 4: eew = 2; break;
    case 8: eew = 3; break;
    default: break;
  }
  emul = vtype->vlmul > 4 ? vtype->vlmul - 8 + eew - vtype->vsew : vtype->vlmul + eew - vtype->vsew;
  isa_emul_check(mode == MODE_MASK ? 1 : emul, 1);
  emul = emul < 0 ? 0 : emul;
  vemul = emul;
  emul = 1 << emul;

  if (mode == MODE_STRIDED) {
    stride = id_src2->val;
    is_unit_stride = 0;
  } else {
    stride = 0;
    is_unit_stride = 1;
  }
  // previous decode does not load vals for us
  rtl_lr(s, &(s->src1.val), s->src1.reg, 4);
  rtl_mv(s, &(tmp_reg[0]), &(s->src1.val));

  nf = s->v_nf + 1;
  vl_val = mode == MODE_MASK ? (vl->val + 7) / 8 : vl->val;
  ori_vstart = vstart->val;
  base_addr = tmp_reg[0];
  vd = id_dest->reg;

  IFDEF(CONFIG_MULTICORE_DIFF, init_vec_load_difftest_info(emul, vd));

  bool fast_vle = false;
#if (defined(CONFIG_PERF_OPT_SHARE) || defined(CONFIG_PERF_OPT)) && defined(CONFIG_RISCV_JIT)
  if (!ISDEF(CONFIG_MULTICORE_DIFF) && !ISDEF(CONFIG_AME_MEM_ACCESS_CHECK) &&
      mmu_mode == MMU_TRANSLATE && mode == MODE_UNIT && nf == 1 && s->vm &&
      s->v_width == (1u << eew) && vl_val <= ((emul * (VLEN / 8)) >> eew) &&
      vstart->val < vl_val &&
      try_vload_ram(s, vd, base_addr, vstart->val, vl_val, false)) fast_vle = true;
#endif

#if !defined(CONFIG_SHARE) && !defined(CONFIG_TDATA1_MCONTROL6)
  uint64_t start_addr = base_addr + (vstart->val * nf) * s->v_width;
  uint64_t last_addr = base_addr + (vl_val * nf - 1) * s->v_width;
  uint64_t vle_size = last_addr - start_addr + s->v_width;
  __attribute__((unused)) bool cross_page = last_addr / PAGE_SIZE != start_addr / PAGE_SIZE;
  uint8_t masks[VLMAX_8] = {0};

  Logm("vld start_addr: %#lx, v_width: %u, vl_val: %lu, vle size=%lu, vstart->val: %lu, nf=%lu",
      base_addr, s->v_width, vl_val, vle_size, vstart->val, nf);

  if (is_unit_stride && nf == 1 && vl_val > vstart->val && vtype->vlmul < 4 && !cross_page) {
    s->last_access_host_addr = NULL;
    extern void dummy_vaddr_data_read(struct Decode *s, vaddr_t addr, int len, int mmu_mode);
    dummy_vaddr_data_read(s, start_addr, s->v_width, mmu_mode);
    // Now we have the host address of first element in Decode *s->last_access_host_addr
    if (s->last_access_host_addr != NULL) {

      // get address of first element in register file
      void *reg_file_addr = NULL;
      get_vreg_with_addr(vd, vstart->val, &tmp_reg[1], eew, 0, 0, 0, &reg_file_addr);
      Assert(reg_file_addr != NULL, "reg_file_addr is NULL");
      uint8_t * restrict reg_file_addr_8 = reg_file_addr;

      __attribute__((unused)) unsigned count = gen_mask_for_unit_stride(s, eew, vstart, vl_val, masks);

#ifdef CONFIG_AME_MEM_ACCESS_CHECK
      mstore_queue_check_vec_addr_conflict(
          start_addr, masks + vstart->val * s->v_width,
          vl_val - vstart->val, s->v_width);
#endif

      uint8_t invert_masks[VLMAX_8] = {0};
      uint8_t * restrict last_access_host_addr_u8 = s->last_access_host_addr;

#ifdef DEBUG_FAST_VLE
      switch (s->v_width) {
        case 1: for (int i = 0; i < vle_size; i++) {
            Logm("Element %i, mask = %x, inv mask = %x, reg = %x, mem = %x", i,
                 masks[i], invert_masks[i], reg_file_addr_8[i],
                 last_access_host_addr[i]);
          }
          break;
        case 2:
          for (int i = 0; i < vle_size; i += 2) {
            Logm("Element %i, mask = %x, inv mask = %x, reg = %x, mem = %x", i,
                 *(uint16_t *)&masks[i], *(uint16_t *)&invert_masks[i],
                 *(uint16_t *)&reg_file_addr_8[i],
                 *(uint16_t *)&last_access_host_addr[i]);
          }
          break;
        case 4:
          for (int i = 0; i < vle_size; i += 4) {
            Logm("Element %i, mask = %x, inv mask = %x, reg = %x, mem = %x", i,
                 *(uint32_t *)&masks[i], *(uint32_t *)&invert_masks[i],
                 *(uint32_t *)&reg_file_addr_8[i],
                 *(uint32_t *)&last_access_host_addr[i]);
          }
          break;
        case 8:
          for (int i = 0; i < vle_size; i += 8) {
            Logm("Element %i, mask = %lx, inv mask = %lx, reg = %lx, mem = %lx",
                 i, *(uint64_t *)&masks[i], *(uint64_t *)&invert_masks[i],
                 *(uint64_t *)&reg_file_addr_8[i],
                 *(uint64_t *)&last_access_host_addr[i]);
          }
          break;
        default:
                panic("Unexpected vwidth = %d", s->v_width);
      }
# endif // DEBUG_FAST_VLE

      for (int i = 0; i < VLMAX_8; i++) {
        invert_masks[i] = ~masks[i];
        masks[i] &= last_access_host_addr_u8[i];
        if (RVV_AGNOSTIC && vtype->vma) {
          invert_masks[i] = 0xff;
        } else {
          invert_masks[i] &= reg_file_addr_8[i];
        }
        masks[i] |= invert_masks[i];
      }
      memcpy(reg_file_addr, masks, vle_size);
      fast_vle = true;
    }
  }
#endif // !CONFIG_SHARE && !CONFIG_TDATA1_MCONTROL6

  // Store all seg8 intermediate data
  uint64_t vloadBuf[8];

  if (!fast_vle) {  // this block is the original slow path
    for (uint64_t idx = vstart->val; idx < vl_val; idx++, vstart->val++) {
      if (s->vm == 0 && get_mask(0, idx) == 0) {
        if (RVV_AGNOSTIC && vtype->vma) {
          tmp_reg[1] = (uint64_t) -1;
          for (fn = 0; fn < nf; fn++) {
            set_vreg(vd + fn * emul, idx, tmp_reg[1], eew, 0, 0);
            IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * emul, idx, tmp_reg[1], eew));
          }
        }
        continue;
      }
      for (fn = 0; fn < nf; fn++) {
        addr = base_addr + idx * stride + (idx * nf * is_unit_stride + fn) * s->v_width;

        IFDEF(CONFIG_TDATA1_MCONTROL6, if (trigger_mcontrol6_active(cpu.TM)) { \
                                          trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_LOAD, addr, TRIGGER_NO_VALUE); \
                                          trigger_handler(TRIG_TYPE_MCONTROL6, action, addr); \
                                        })

        isa_vec_misalign_data_addr_check(addr, s->v_width, MEM_TYPE_READ);

        IFDEF(CONFIG_MULTICORE_DIFF, need_read_golden_mem = true);
        rtl_lm(s, &vloadBuf[fn], &addr, 0, s->v_width, mmu_mode);
        IFDEF(CONFIG_MULTICORE_DIFF, set_vec_load_difftest_info(fn, s->v_width));
      }
      // set vreg after all segment done with no exception
      for (fn = 0; fn < nf; fn++) {
        set_vreg(vd + fn * emul, idx, vloadBuf[fn], eew, 0, 0);
        IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * emul, idx, vec_load_diffteset_buf[fn], eew));
      }
    }
  }

  // Tail agnostic is not handled in fast path
  if (RVV_AGNOSTIC && (mode == MODE_MASK || vtype->vta) && vl_val > ori_vstart) {   // set tail of vector register to 1
    int vlmax =  mode == MODE_MASK ? VLEN / 8 : get_vlen_max(eew, vemul, 0);
    if (nf == 1 && !ISDEF(CONFIG_MULTICORE_DIFF) && vl_val < (uint64_t)vlmax) {
      uint8_t *dst = (uint8_t *)&cpu.vr + vd * (VLEN / 8);
      memset(dst + vl_val * s->v_width, 0xff, ((uint64_t)vlmax - vl_val) * s->v_width);
    } else {
      for(int idx = vl_val; idx < vlmax; idx++) {
        tmp_reg[1] = (uint64_t) -1;
        for (fn = 0; fn < nf; fn++) {
          set_vreg(vd + fn * emul, idx, tmp_reg[1], eew, 0, 0);
          IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * emul, idx, tmp_reg[1], eew));
        }
      }
    }
  }

  vstart->val = 0;
  cpu.isVldst = false;
  vp_set_dirty();
}

void vldx(Decode *s, int mmu_mode) {
  //v_width 0  ->  8    SEW   0  ->  8
  //        5  ->  16         1  ->  16
  //        6  ->  32         2  ->  32
  //        7  ->  64         3  ->  64
  index_vload_check(s);
  if (vl->val == 0 && vstart->val == 0) {
    vp_set_dirty();
  }
  if (skip_empty_vldst(s)) return;
  uint64_t nf = s->v_nf + 1, fn, vl_val, ori_vstart, base_addr, vd, index, addr;
  int eew, lmul, index_width, data_width;

  index_width = 0;
  eew = vtype->vsew;
  switch(s->v_width) {
    case 1: index_width = 0; break;
    case 2: index_width = 1; break;
    case 4: index_width = 2; break;
    case 8: index_width = 3; break;
    default: break;
  }
  data_width = 1 << eew;
  lmul = vtype->vlmul > 4 ? vtype->vlmul - 8 : vtype->vlmul;
  isa_emul_check(lmul, nf);
  lmul = lmul < 0 ? 0 : lmul;
  lmul = 1 << lmul;

  // previous decode does not load vals for us
  rtl_lr(s, &(s->src1.val), s->src1.reg, 4);
  rtl_mv(s, &(tmp_reg[0]), &(s->src1.val));

  vl_val = vl->val;
  ori_vstart = vstart->val;
  base_addr = tmp_reg[0];
  vd = id_dest->reg;

  IFDEF(CONFIG_MULTICORE_DIFF, init_vec_load_difftest_info(lmul, vd));

  // Store all seg8 intermediate data
  uint64_t vloadBuf[8];

  for (uint64_t idx = vstart->val; idx < vl_val; idx++, vstart->val++) {
    if (s->vm == 0 && get_mask(0, idx) == 0) {
      if (RVV_AGNOSTIC && vtype->vma) {
        tmp_reg[1] = (uint64_t) -1;
        for (fn = 0; fn < nf; fn++) {
          set_vreg(vd + fn * lmul, idx, tmp_reg[1], eew, 0, 0);
          IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * lmul, idx, tmp_reg[1], eew));
        }
      }
      continue;
    }
    for (fn = 0; fn < nf; fn++) {
      // read index
      get_vreg(id_src2->reg, idx, &tmp_reg[2], index_width, 0, 0, 0);
      index = tmp_reg[2];

      // read data in memory
      addr = base_addr + index + fn * data_width;

      IFDEF(CONFIG_TDATA1_MCONTROL6, if (trigger_mcontrol6_active(cpu.TM)) { \
                                        trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_LOAD, addr, TRIGGER_NO_VALUE); \
                                        trigger_handler(TRIG_TYPE_MCONTROL6, action, addr); \
                                      })

      isa_vec_misalign_data_addr_check(addr, data_width, MEM_TYPE_READ);

      IFDEF(CONFIG_MULTICORE_DIFF, need_read_golden_mem = true);
      rtl_lm(s, &vloadBuf[fn], &addr, 0, data_width, mmu_mode);
      IFDEF(CONFIG_MULTICORE_DIFF, set_vec_load_difftest_info(fn, data_width));
    }

    // set vreg after all segment done with no exception
    for (fn = 0; fn < nf; fn++) {
      set_vreg(vd + fn * lmul, idx, vloadBuf[fn], eew, 0, 0);
      IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * lmul, idx, vec_load_diffteset_buf[fn], eew));
    }
  }

  if (RVV_AGNOSTIC && vtype->vta && vl_val > ori_vstart) {   // set tail of vector register to 1
    int vlmax = get_vlen_max(vtype->vsew, vtype->vlmul, 0);
    for(int idx = vl->val; idx < vlmax; idx++) {
      tmp_reg[1] = (uint64_t) -1;
      for (fn = 0; fn < nf; fn++) {
        set_vreg(vd + fn * lmul, idx, tmp_reg[1], eew, 0, 0);
        IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * lmul, idx, tmp_reg[1], eew));
      }
    }
  }

  // TODO: the idx larger than vl need reset to zero.
  vstart->val = 0;
  cpu.isVldst = false;
  vp_set_dirty();
}

extern uint64_t g_nr_vst, g_nr_vst_unit, g_nr_vst_unit_optimized;

void vst(Decode *s, int mode, int mmu_mode) {
  vstore_check(mode, s);
  if (skip_empty_vldst(s)) return;
  g_nr_vst += 1;
  uint64_t idx;
  uint64_t nf, vl_val, base_addr, vd, addr, is_unit_stride;
  int64_t stride;
  int eew, emul;

  eew = 0;
  switch(s->v_width) {
    case 1: eew = 0; break;
    case 2: eew = 1; break;
    case 4: eew = 2; break;
    case 8: eew = 3; break;
    default: break;
  }
  emul = vtype->vlmul > 4 ? vtype->vlmul - 8 + eew - vtype->vsew : vtype->vlmul + eew - vtype->vsew;
  isa_emul_check(mode == MODE_MASK ? 1 : emul, 1);
  emul = emul < 0 ? 0 : emul;
  emul = 1 << emul;

  if (mode == MODE_STRIDED) {
    stride = id_src2->val;
    is_unit_stride = 0;
    cpu.isVecUnitStore = false;
  } else {
    stride = 0;
    is_unit_stride = 1;
    g_nr_vst_unit += 1;
    cpu.isVecUnitStore = s->v_nf == 0;
  }
  cpu.isVstoreActive = true;
  if (vstart->val != 0) vp_set_dirty();

  // previous decode does not load vals for us
  rtl_lr(s, &(s->src1.val), s->src1.reg, 4);
  rtl_mv(s, &(tmp_reg[0]), &(s->src1.val));

  nf = s->v_nf + 1;
  vl_val = mode == MODE_MASK ? (vl->val + 7) / 8 : vl->val;
  base_addr = tmp_reg[0];
  vd = id_dest->reg;

  bool fast_vse = false;
#if (defined(CONFIG_PERF_OPT_SHARE) || defined(CONFIG_PERF_OPT)) && defined(CONFIG_RISCV_JIT)
  if (!ISDEF(DEBUG_FAST_VSE) &&
      (!ISDEF(CONFIG_DIFFTEST_STORE_COMMIT) || ref_is_fast()) &&
      !ISDEF(CONFIG_AME_MEM_ACCESS_CHECK) && mmu_mode == MMU_TRANSLATE &&
      mode == MODE_UNIT && nf == 1 && s->vm &&
      s->v_width == (1u << eew) && vl_val <= ((emul * (VLEN / 8)) >> eew) &&
      vstart->val < vl_val &&
      try_vstore_ram(vd, base_addr, vstart->val, vl_val, s->v_width)) {
    fast_vse = true;
    g_nr_vst_unit_optimized++;
  }
#endif

#if !defined(CONFIG_SHARE) && !defined(CONFIG_TDATA1_MCONTROL6)
  uint64_t start_addr = base_addr + (vstart->val * nf) * s->v_width;
  uint64_t last_addr = base_addr + (vl_val * nf - 1) * s->v_width;
  uint64_t vse_size = last_addr - start_addr + s->v_width;
  __attribute__((unused)) bool cross_page = last_addr / PAGE_SIZE != start_addr / PAGE_SIZE;
  uint8_t masks[VLMAX_8] = {0};

  if (is_unit_stride && nf == 1 && vl_val > vstart->val && vtype->vlmul < 4 && !cross_page) {
    assert(vl_val <= VLEN);
    uint8_t invert_masks[VLMAX_8] = {0};

    // get address of first element in memory; manually trigger isa_mmu_check.
    // if exception happens, it will goto the exception handler.
    s->last_access_host_addr = NULL;
    extern void dummy_vaddr_write(struct Decode *s, vaddr_t addr, int len, int mmu_mode);
    dummy_vaddr_write(s, start_addr, s->v_width, mmu_mode);
    // Now we have the host address of first element in Decode *s->last_access_host_addr
    if (s->last_access_host_addr != NULL) {

      // get address of first element in register file
      void *reg_file_addr = NULL;
      get_vreg_with_addr(vd, vstart->val, &tmp_reg[1], eew, 0, 0, 0, &reg_file_addr);
      Assert(reg_file_addr != NULL, "reg_file_addr is NULL");
      uint8_t * restrict reg_file_addr_8 = reg_file_addr;

      unsigned count = gen_mask_for_unit_stride(s, eew, vstart, vl_val, masks);

      Logm("vst start_addr: %#lx, last_addr: %#lx, v_width: %u, vl_val: %lu, "
          "vstart->val: %lu, v0: %016lx_%016lx, nf=%lu",
          start_addr, last_addr, s->v_width, vl_val, vstart->val, cpu.vr[0]._64[1], cpu.vr[0]._64[0],
          nf);
      Logm("vse size = %lu, valid mask count = %u", vse_size, count);
      Logm("mem base host addr = %p, reg file base host addr = %p", s->last_access_host_addr, reg_file_addr);

      uint8_t * restrict last_access_addr_8 = s->last_access_host_addr;
      for (int i = 0; i < VLMAX_8; i++) {
        invert_masks[i] = ~masks[i];
        masks[i] &= reg_file_addr_8[i];
        invert_masks[i] &= last_access_addr_8[i];
        masks[i] |= invert_masks[i];
      }
#ifdef CONFIG_DIFFTEST_STORE_COMMIT
      extern void store_commit_queue_push(uint64_t addr, uint64_t data,
                                          int len);
      for (int i = 0; i < vse_size; i += s->v_width) {
        // store_commit_queue_push((uint8_t *)s->last_access_host_addr), data, len);
        switch (s->v_width) {
          case 1: store_commit_queue_push(
              host_to_guest((uint8_t *)s->last_access_host_addr + i),
              masks[i], s->v_width, 0); break;
          case 2: store_commit_queue_push(
              host_to_guest((uint8_t *)s->last_access_host_addr + i),
              *(uint16_t *)&masks[i], s->v_width, 0); break;
          case 4: store_commit_queue_push(
              host_to_guest((uint8_t *)s->last_access_host_addr + i),
              *(uint32_t *)&masks[i], s->v_width, 0); break;
          case 8: store_commit_queue_push(
              host_to_guest((uint8_t *)s->last_access_host_addr + i),
              *(uint64_t *)&masks[i], s->v_width, 0); break;
          default: panic("Unexpected vwidth = %d", s->v_width);
        }
      }
#endif
      memcpy(s->last_access_host_addr, masks, vse_size);
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
      // The memcpy also preserves masked-off bytes; record only active stores.
      paddr_t pstart = host_to_guest(s->last_access_host_addr);
      for (uint64_t i = vstart->val; i < vl_val; i++) {
        if (s->vm == 0 && get_mask(0, i) == 0) continue;
        uint64_t offset = (i - vstart->val) * s->v_width;
        svstore_queue_emplace(pstart + offset, s->v_width, s->pc, start_addr + offset);
      }
#endif
      fast_vse = true; // skip all operations
    }
  }

  g_nr_vst_unit_optimized += fast_vse;
#endif // !CONFIG_SHARE && !CONFIG_TDATA1_MCONTROL6

  // We enter this block if we are not able to optimize the store or we are debugging fast VSE
  if (!fast_vse || ISDEF(DEBUG_FAST_VSE)) {  // this block is the original slow path
    for (idx = vstart->val; idx < vl_val; idx++, vstart->val++) {
      if (s->vm == 0 && get_mask(0, idx) == 0) {
#ifdef DEBUG_FAST_VSE
        if (ISNDEF(CONFIG_SHARE) && ISDEF(CONFIG_DIFFTEST_STORE_COMMIT) && simple_vse) {
          uint64_t offset = idx * stride + (idx * nf * is_unit_stride + 0) * s->v_width;
          switch (s->v_width) {
            case 1: assert(masks[offset] == 0); break;
            case 2: assert(*(uint16_t *)&masks[offset] == 0); break;
            case 4: assert(*(uint32_t *)&masks[offset] == 0); break;
            case 8: assert(*(uint64_t *)&masks[offset] == 0); break;
            default: panic("Unexpected vwidth = %d", s->v_width);
          }
        }
#endif
        continue;
      }
      for (unsigned fn = 0; fn < nf; fn++) {
        get_vreg(vd + fn * emul, idx, &tmp_reg[1], eew, 0, 0, 0);
        uint64_t offset = idx * stride + (idx * nf * is_unit_stride + fn) * s->v_width;
        addr = base_addr + offset;
        if (!fast_vse) {
          IFDEF(CONFIG_TDATA1_MCONTROL6, if (trigger_mcontrol6_active(cpu.TM)) { \
                                            trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_STORE, addr, TRIGGER_NO_VALUE); \
                                            trigger_handler(TRIG_TYPE_MCONTROL6, action, addr); \
                                          })

          isa_vec_misalign_data_addr_check(addr, s->v_width, MEM_TYPE_WRITE);

          rtl_sm(s, &tmp_reg[1], &addr, 0, s->v_width, mmu_mode);
        }
#ifdef DEBUG_FAST_VSE
        if (simple_vse) {
          bool match = memcmp(&tmp_reg[1], &masks[offset], s->v_width) == 0;
          if (!match) {
            Logm("Mismatch at idx = %lu, fn = %u, offset = %lu, addr = %lx, "
                "slow version = %lx, fast version = %lx", idx, fn, offset, addr,
                tmp_reg[1], *(uint64_t *)&masks[offset]);
            Assert(false, "Fast and slow version mismatch");
          }
        }
#endif
      }
    }
  }

  vstart->val = 0;
  cpu.isVldst = false;
  cpu.isVecUnitStore = false;
  cpu.isVstoreActive = false;
}

void vstx(Decode *s, int mmu_mode) {
  index_vstore_check(s);
  if (skip_empty_vldst(s)) return;
  uint64_t idx;
  uint64_t nf = s->v_nf + 1, fn, vl_val, base_addr, vd, index, addr;
  int eew, lmul, index_width, data_width;

  index_width = 0;
  eew = vtype->vsew;
  switch(s->v_width) {
    case 1: index_width = 0; break;
    case 2: index_width = 1; break;
    case 4: index_width = 2; break;
    case 8: index_width = 3; break;
    default: break;
  }
  data_width = 1 << eew;
  lmul = vtype->vlmul > 4 ? vtype->vlmul - 8 : vtype->vlmul;
  isa_emul_check(lmul, nf);
  lmul = lmul < 0 ? 0 : lmul;
  lmul = 1 << lmul;

  cpu.isVstoreActive = true;
  if (vstart->val != 0) vp_set_dirty();

  // previous decode does not load vals for us
  rtl_lr(s, &(s->src1.val), s->src1.reg, 4);
  rtl_mv(s, &(tmp_reg[0]), &(s->src1.val));

  vl_val = vl->val;
  base_addr = tmp_reg[0];
  vd = id_dest->reg;
  for (idx = vstart->val; idx < vl_val; idx++, vstart->val++) {
    if (s->vm == 0 && get_mask(0, idx) == 0) {
      continue;
    }
    for (fn = 0; fn < nf; fn++) {
      // read index
      get_vreg(id_src2->reg, idx, &tmp_reg[2], index_width, 0, 0, 0);
      index = tmp_reg[2];

      // read data in vector register
      get_vreg(vd + fn * lmul, idx, &tmp_reg[1], eew, 0, 0, 0);
      addr = base_addr + index + fn * data_width;

      IFDEF(CONFIG_TDATA1_MCONTROL6, if (trigger_mcontrol6_active(cpu.TM)) { \
                                        trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_STORE, addr, TRIGGER_NO_VALUE); \
                                        trigger_handler(TRIG_TYPE_MCONTROL6, action, addr); \
                                      })

      isa_vec_misalign_data_addr_check(addr, data_width, MEM_TYPE_WRITE);

      rtl_sm(s, &tmp_reg[1], &addr, 0, data_width, mmu_mode);
    }
  }

  // TODO: the idx larger than vl need reset to zero.
  vstart->val = 0;
  cpu.isVldst = false;
  cpu.isVstoreActive = false;
}

static void isa_whole_reg_check(uint64_t vd, uint64_t nfields) {
  if (nfields != 1 && nfields != 2 && nfields != 4 && nfields != 8) {
    Loge("illegal NFIELDS for whole register instrs: NFIELDS:%lu", nfields);
    longjmp_exception(EX_II);
  }
  if (vd % nfields) {
    Loge("vector register group misaligned for whole register instrs: NFIELDS:%lu vd:%lu",
      nfields, vd);
    longjmp_exception(EX_II);
  }
}

#if (defined(CONFIG_PERF_OPT_SHARE) || defined(CONFIG_PERF_OPT)) && defined(CONFIG_RISCV_JIT)
extern bool vaddr_read_uses_builtin(void);
extern bool vaddr_write_uses_builtin(void);

static bool try_vload_ram(Decode *s, unsigned vd, vaddr_t base, uint64_t first, uint64_t size, bool whole) {
  const unsigned width = s->v_width;
  if (width != 1 && width != 2 && width != 4 && width != 8) return false;
  const vaddr_t start = base + first * width;
  const uint64_t bytes = (size - first) * width;
  if (bytes == 0 || bytes > PAGE_SIZE) return false;
  const vaddr_t last_elem = base + (size - 1) * width;
  const vaddr_t last_byte = start + bytes - 1;
  if (last_byte < start || !vaddr_read_uses_builtin()) return false;
  if (ISDEF(CONFIG_VECTOR_AC_SOFT) && (start & (width - 1))) return false;

  unsigned char *dest = (unsigned char *)&cpu.vr + vd * (VLEN / 8) + first * width;
  if (likely(((start ^ last_byte) & ~(vaddr_t)PAGE_MASK) == 0)) {
    const uint8_t *src = jit_rvv_load_pointer(start, (unsigned)bytes);
    if (unlikely(src == NULL)) return false;
    memcpy(dest, src, bytes);
  } else if ((last_byte >> PAGE_SHIFT) == (start >> PAGE_SHIFT) + 1) {
    unsigned len1 = (unsigned)(PAGE_SIZE - (start & PAGE_MASK));
    unsigned len2 = (unsigned)(bytes - len1);
    const uint8_t *src1 = jit_rvv_load_pointer(start, len1);
    if (src1 == NULL) return false;
    const uint8_t *src2 = jit_rvv_load_pointer(start + len1, len2);
    if (src2 == NULL) return false;
    memcpy(dest, src1, len1);
    memcpy(dest + len1, src2, len2);
  } else {
    return false;
  }
#ifdef CONFIG_QUERY_REF
  cpu.query_mem_event.pc = cpu.debug.current_pc;
  cpu.query_mem_event.mem_access = true;
  cpu.query_mem_event.mem_access_is_load = true;
  cpu.query_mem_event.mem_access_vaddr = last_elem;
#else
  (void)last_elem;
#endif
  if (whole) {
    tmp_reg[1] = 0;
    memcpy(&tmp_reg[1], dest + bytes - width, width);
  }
  return true;
}

static inline __attribute__((always_inline))
void write_vec_lanes(uint8_t *dest, const uint8_t *src, unsigned count, unsigned width, paddr_t pa) {
  for (unsigned i = 0; i < count; i++) {
    const unsigned offset = i * width;
    uint64_t data = 0;
    memcpy(&data, src + offset, width);
#if defined(CONFIG_STORE_LOG) || defined(CONFIG_STORE_LOG_HASH)
    pmem_record_store_effect(pa + offset, width, data);
#else
    (void)pa;
#endif
    memcpy(dest + offset, &data, width);
    vstart->val++;
  }
}

static bool try_vstore_ram(unsigned vd, vaddr_t base, unsigned first, unsigned size, unsigned width) {
  if (width != 1 && width != 2 && width != 4 && width != 8) return false;
  const vaddr_t start = base + first * width;
  const unsigned bytes = (size - first) * width;
  if (bytes == 0 || bytes > PAGE_SIZE) return false;
  const vaddr_t last_elem = base + (size - 1) * width;
  const vaddr_t last_byte = start + bytes - 1;
  if (last_byte < start || !vaddr_write_uses_builtin()) return false;
  if (ISDEF(CONFIG_VECTOR_AC_SOFT) && (start & (width - 1))) return false;
  const uint8_t *src = (const unsigned char *)&cpu.vr + vd * (VLEN / 8) + first * width;

#ifndef CONFIG_SHARE
  if (likely(((start ^ last_byte) & ~(vaddr_t)PAGE_MASK) == 0)) {
    uint8_t *dest = jit_rvv_store_pointer(start, bytes);
    if (unlikely(!dest)) return false;
    memcpy(dest, src, bytes);
  } else if ((last_byte >> PAGE_SHIFT) == (start >> PAGE_SHIFT) + 1) {
    unsigned len1 = (unsigned)(PAGE_SIZE - (start & PAGE_MASK));
    unsigned len2 = bytes - len1;
    uint8_t *dest1 = jit_rvv_store_pointer(start, len1);
    if (!dest1) return false;
    uint8_t *dest2 = jit_rvv_store_pointer(start + len1, len2);
    if (!dest2) return false;
    memcpy(dest1, src, len1);
    memcpy(dest2, src + len1, len2);
  } else {
    return false;
  }
  (void)last_elem;
#else
  if ((start & (width - 1)) || ((start ^ last_byte) & ~(vaddr_t)PAGE_MASK)) {
    if (width == 1 && (last_byte >> PAGE_SHIFT) == (start >> PAGE_SHIFT) + 1) {
      unsigned len1 = (unsigned)(PAGE_SIZE - (start & PAGE_MASK));
      unsigned len2 = bytes - len1;
      uint8_t *dest1 = jit_rvv_store_pointer(start, len1);
      if (!dest1) return false;
      uint8_t *dest2 = jit_rvv_store_pointer(start + len1, len2);
      if (!dest2) return false;
      const paddr_t pa1 = host_to_guest(dest1);
      const paddr_t pa2 = host_to_guest(dest2);
      const bool rollback = MUXDEF(CONFIG_STORE_LOG, dynamic_config.enable_store_log, false);
      if (!ISDEF(CONFIG_LIGHTQS) && !rollback) {
        IFDEF(CONFIG_STORE_LOG_HASH, store_log_hash_update_unit(pa1, src, len1, 1));
        IFDEF(CONFIG_STORE_LOG_HASH, store_log_hash_update_unit(pa2, src + len1, len2, 1));
        memcpy(dest1, src, len1);
        memcpy(dest2, src + len1, len2);
      } else {
        write_vec_lanes(dest1, src, len1, 1, pa1);
        write_vec_lanes(dest2, src + len1, len2, 1, pa2);
      }
      goto done_share_store;
    }
    return false;
  }
  uint8_t *dest = jit_rvv_store_pointer(start, bytes);
  if (!dest) return false;
#if defined(CONFIG_STORE_LOG) || defined(CONFIG_STORE_LOG_HASH)
  const paddr_t pa = host_to_guest(dest);
  const bool rollback = MUXDEF(CONFIG_STORE_LOG, dynamic_config.enable_store_log, false);
#else
  const paddr_t pa = 0;
  const bool rollback = false;
#endif
  if (!ISDEF(CONFIG_LIGHTQS) && !rollback && !(pa & (width - 1))) {
    IFDEF(CONFIG_STORE_LOG_HASH, store_log_hash_update_unit(pa, src, size - first, width));
    memcpy(dest, src, bytes);
  } else {
    switch (width) {
      case 1: write_vec_lanes(dest, src, size - first, 1, pa); break;
      case 2: write_vec_lanes(dest, src, size - first, 2, pa); break;
      case 4: write_vec_lanes(dest, src, size - first, 4, pa); break;
      case 8: write_vec_lanes(dest, src, size - first, 8, pa); break;
      default: return false;
    }
  }
done_share_store:
#ifdef CONFIG_QUERY_REF
  cpu.query_mem_event.pc = cpu.debug.current_pc;
  cpu.query_mem_event.mem_access = true;
  cpu.query_mem_event.mem_access_is_load = false;
  cpu.query_mem_event.mem_access_vaddr = last_elem;
#endif
#endif
  tmp_reg[1] = 0;
  memcpy(&tmp_reg[1], src + bytes - width, width);
  return true;
}
#endif

void vlr(Decode *s, int mmu_mode) {
  uint64_t idx, vreg_idx, offset, pos;
  uint64_t len, base_addr, vd, addr, elt_per_reg, size;
  int eew;

  eew = 0;
  switch(s->v_width) {
    case 1: eew = 0; break;
    case 2: eew = 1; break;
    case 4: eew = 2; break;
    case 8: eew = 3; break;
    default: break;
  }

  // previous decode does not load vals for us
  rtl_lr(s, &(s->src1.val), s->src1.reg, 4);
  rtl_mv(s, &(tmp_reg[0]), &(s->src1.val));

  len = s->v_nf + 1;
  elt_per_reg = VLEN / (8*s->v_width);
  size = len * elt_per_reg;
  base_addr = tmp_reg[0];
  vd = id_dest->reg;
  idx = vstart->val;

  IFDEF(CONFIG_MULTICORE_DIFF, init_vec_load_difftest_info(len, vd));
  isa_whole_reg_check(vd, len);

#if (defined(CONFIG_PERF_OPT_SHARE) || defined(CONFIG_PERF_OPT)) && defined(CONFIG_RISCV_JIT)
  if (!ISDEF(CONFIG_MULTICORE_DIFF) && mmu_mode == MMU_TRANSLATE && vstart->val < size &&
      try_vload_ram(s, vd, base_addr, vstart->val, size, true)) {
    vstart->val = 0;
    cpu.isVldst = false;
    vp_set_dirty();
    return;
  }
#endif

  if (vstart->val < size) {
    vreg_idx = vstart->val / elt_per_reg;
    offset = vstart->val % elt_per_reg;
    if (offset) {
      // first vreg
      for (pos = offset; pos < elt_per_reg; pos++, vstart->val++) {
        addr = base_addr + idx * s->v_width;

        IFDEF(CONFIG_TDATA1_MCONTROL6, if (trigger_mcontrol6_active(cpu.TM)) { \
                                          trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_LOAD, addr, TRIGGER_NO_VALUE); \
                                          trigger_handler(TRIG_TYPE_MCONTROL6, action, addr); \
                                        })

        isa_vec_misalign_data_addr_check(addr, s->v_width, MEM_TYPE_READ);

        IFDEF(CONFIG_MULTICORE_DIFF, need_read_golden_mem = true);

        rtl_lm(s, &tmp_reg[1], &addr, 0, s->v_width, mmu_mode);
        IFDEF(CONFIG_MULTICORE_DIFF, set_vec_load_difftest_info(0, s->v_width));
        set_vreg(vd + vreg_idx, pos, tmp_reg[1], eew, 0, 1);
        IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(vreg_idx, pos, vec_load_diffteset_buf[0], eew));
        idx++;
      }
      vreg_idx++;
    }
    for (; vreg_idx < len; vreg_idx++) {
      for (pos = 0; pos < elt_per_reg; pos++, vstart->val++) {
        addr = base_addr + idx * s->v_width;

        IFDEF(CONFIG_TDATA1_MCONTROL6, if (trigger_mcontrol6_active(cpu.TM)) { \
                                          trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_LOAD, addr, TRIGGER_NO_VALUE); \
                                          trigger_handler(TRIG_TYPE_MCONTROL6, action, addr); \
                                        })

        isa_vec_misalign_data_addr_check(addr, s->v_width, MEM_TYPE_READ);

        IFDEF(CONFIG_MULTICORE_DIFF, need_read_golden_mem = true);

        rtl_lm(s, &tmp_reg[1], &addr, 0, s->v_width, mmu_mode);
        IFDEF(CONFIG_MULTICORE_DIFF, set_vec_load_difftest_info(0, s->v_width));
        set_vreg(vd + vreg_idx, pos, tmp_reg[1], eew, 0, 1);
        IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(vreg_idx, pos, vec_load_diffteset_buf[0], eew));
        idx++;
      }
    }
  }

  vstart->val = 0;
  cpu.isVldst = false;
  vp_set_dirty();
}

void vsr(Decode *s, int mmu_mode) {
  uint64_t idx, vreg_idx, offset, pos;
  uint64_t len, base_addr, vd, addr, elt_per_reg, size;

  // previous decode does not load vals for us
  rtl_lr(s, &(s->src1.val), s->src1.reg, 4);
  rtl_mv(s, &(tmp_reg[0]), &(s->src1.val));

  len = s->v_nf + 1;
  elt_per_reg = vlenb->val;
  size = len * elt_per_reg;
  base_addr = tmp_reg[0];
  vd = id_dest->reg;
  idx = vstart->val;

  isa_whole_reg_check(vd, len);

  cpu.isVstoreActive = true;
  if (vstart->val != 0) vp_set_dirty();

  cpu.isVecUnitStore = true;
#if (defined(CONFIG_PERF_OPT_SHARE) || defined(CONFIG_PERF_OPT)) && defined(CONFIG_RISCV_JIT)
  if ((!ISDEF(CONFIG_DIFFTEST_STORE_COMMIT) || ref_is_fast()) &&
      !ISDEF(CONFIG_AME_MEM_ACCESS_CHECK) &&
      mmu_mode == MMU_TRANSLATE && vstart->val < size &&
      try_vstore_ram(vd, base_addr, vstart->val, size, 1)) goto finish;
#endif
  if (vstart->val < size) {
    vreg_idx = vstart->val / elt_per_reg;
    offset = vstart->val % elt_per_reg;
    if (offset) {
      // first vreg
      for (pos = offset; pos < elt_per_reg; pos++, vstart->val++) {
        // read 1 byte and store 1 byte to memory
        get_vreg(vd + vreg_idx, pos, &tmp_reg[1], 0, 0, 0, 1);
        addr = base_addr + idx;

        IFDEF(CONFIG_TDATA1_MCONTROL6, if (trigger_mcontrol6_active(cpu.TM)) { \
                                          trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_STORE, addr, TRIGGER_NO_VALUE); \
                                          trigger_handler(TRIG_TYPE_MCONTROL6, action, addr); \
                                        })

        isa_vec_misalign_data_addr_check(addr, 1, MEM_TYPE_WRITE);

        rtl_sm(s, &tmp_reg[1], &addr, 0, 1, mmu_mode);
        idx++;
      }
      vreg_idx++;
    }
    for (; vreg_idx < len; vreg_idx++) {
      for (pos = 0; pos < elt_per_reg; pos++, vstart->val++) {
        // read 1 byte and store 1 byte to memory
        get_vreg(vd + vreg_idx, pos, &tmp_reg[1], 0, 0, 0, 1);
        addr = base_addr + idx;

        IFDEF(CONFIG_TDATA1_MCONTROL6, if (trigger_mcontrol6_active(cpu.TM)) { \
                                          trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_STORE, addr, TRIGGER_NO_VALUE); \
                                          trigger_handler(TRIG_TYPE_MCONTROL6, action, addr); \
                                        })

        isa_vec_misalign_data_addr_check(addr, 1, MEM_TYPE_WRITE);

        rtl_sm(s, &tmp_reg[1], &addr, 0, 1, mmu_mode);
        idx++;
      }
    }
  }

#if (defined(CONFIG_PERF_OPT_SHARE) || defined(CONFIG_PERF_OPT)) && defined(CONFIG_RISCV_JIT)
finish:
#endif
  vstart->val = 0;
  cpu.isVldst = false;
  cpu.isVecUnitStore = false;
  cpu.isVstoreActive = false;
}


void vldff(Decode *s, int mode, int mmu_mode) {
  fofvl = 0;
  vload_check(mode, s);
  if (vl->val == 0 && vstart->val == 0) {
    vp_set_dirty();
  }
  if (skip_empty_vldst(s)) return;
  uint64_t nf, fn, vl_val, ori_vstart, base_addr, vd, addr, is_unit_stride;
  int64_t stride;
  int eew, emul, vemul;

  // s->v_width is the bytes of a unit
  // eew is the coding like vsew
  eew = 0;
  switch(s->v_width) {
    case 1: eew = 0; break;
    case 2: eew = 1; break;
    case 4: eew = 2; break;
    case 8: eew = 3; break;
    default: break;
  }
  emul = vtype->vlmul > 4 ? vtype->vlmul - 8 + eew - vtype->vsew : vtype->vlmul + eew - vtype->vsew;
  isa_emul_check(mode == MODE_MASK ? 1 : emul, 1);
  emul = emul < 0 ? 0 : emul;
  vemul = emul;
  emul = 1 << emul;

  if (mode == MODE_STRIDED) {
    stride = id_src2->val;
    is_unit_stride = 0;
  } else {
    stride = 0;
    is_unit_stride = 1;
  }
  // previous decode does not load vals for us
  rtl_lr(s, &(s->src1.val), s->src1.reg, 4);
  rtl_mv(s, &(tmp_reg[0]), &(s->src1.val));

  nf = s->v_nf + 1;
  vl_val = mode == MODE_MASK ? (vl->val + 7) / 8 : vl->val;
  ori_vstart = vstart->val;
  base_addr = tmp_reg[0];
  vd = id_dest->reg;

  IFDEF(CONFIG_MULTICORE_DIFF, init_vec_load_difftest_info(emul, vd));

  bool fast_vle = false;
#if (defined(CONFIG_PERF_OPT_SHARE) || defined(CONFIG_PERF_OPT)) && defined(CONFIG_RISCV_JIT)
  if (!ISDEF(CONFIG_MULTICORE_DIFF) && !ISDEF(CONFIG_AME_MEM_ACCESS_CHECK) &&
      mmu_mode == MMU_TRANSLATE && mode == MODE_UNIT && nf == 1 && s->vm &&
      s->v_width == (1u << eew) && vl_val <= ((emul * (VLEN / 8)) >> eew) &&
      vstart->val < vl_val &&
      try_vload_ram(s, vd, base_addr, vstart->val, vl_val, false)) {
    if (RVV_AGNOSTIC && vtype->vta && vl_val > ori_vstart) {
      int vlmax = get_vlen_max(eew, vemul, 0);
      if (vl_val < (uint64_t)vlmax) {
        uint8_t *dst = (uint8_t *)&cpu.vr + vd * (VLEN / 8);
        memset(dst + vl_val * s->v_width, 0xff, ((uint64_t)vlmax - vl_val) * s->v_width);
      }
    }
    vstart->val = 0;
    fofvl = 0;
    cpu.isVldst = false;
    vp_set_dirty();
    return;
  }
#endif

  int cause;
  PUSH_CONTEXT(&cause);
  if (cause) {
    if (fofvl) {
      vl->val = fofvl;
      #ifdef CONFIG_RVH
      vstval->val = vstvaltmp;
      #endif // CONFIG_RVH
      stval->val = stvaltmp;
      mtval->val = mtvaltmp;
      cpu.isVldst = false;
    } else {
      pop_context();
      longjmp_exception(cause);
    }
  } else {
  #if !defined(CONFIG_SHARE) && !defined(CONFIG_TDATA1_MCONTROL6)
    uint64_t start_addr = base_addr + (vstart->val * nf) * s->v_width;
    uint64_t last_addr = base_addr + (vl_val * nf - 1) * s->v_width;
    uint64_t vle_size = last_addr - start_addr + s->v_width;
    __attribute__((unused)) bool cross_page = last_addr / PAGE_SIZE != start_addr / PAGE_SIZE;
    uint8_t masks[VLMAX_8] = {0};

    Logm("vld start_addr: %#lx, v_width: %u, vl_val: %lu, vle size=%lu, vstart->val: %lu, nf=%lu",
        base_addr, s->v_width, vl_val, vle_size, vstart->val, nf);

    if (is_unit_stride && nf == 1 && vl_val > vstart->val && vtype->vlmul < 4 && !cross_page) {
      s->last_access_host_addr = NULL;
      extern void dummy_vaddr_data_read(struct Decode *s, vaddr_t addr, int len, int mmu_mode);
      dummy_vaddr_data_read(s, start_addr, s->v_width, mmu_mode);
      // Now we have the host address of first element in Decode *s->last_access_host_addr
      if (s->last_access_host_addr != NULL) {

        // get address of first element in register file
        void *reg_file_addr = NULL;
        get_vreg_with_addr(vd, vstart->val, &tmp_reg[1], eew, 0, 0, 0, &reg_file_addr);
        Assert(reg_file_addr != NULL, "reg_file_addr is NULL");
        uint8_t * restrict reg_file_addr_8 = reg_file_addr;

        __attribute__((unused)) unsigned count = gen_mask_for_unit_stride(s, eew, vstart, vl_val, masks);

#ifdef CONFIG_AME_MEM_ACCESS_CHECK
        mstore_queue_check_vec_addr_conflict(
            start_addr, masks + vstart->val * s->v_width,
            vl_val - vstart->val, s->v_width);
#endif

        uint8_t invert_masks[VLMAX_8] = {0};
        uint8_t * restrict last_access_host_addr_u8 = s->last_access_host_addr;

  #ifdef DEBUG_FAST_VLE
        switch (s->v_width) {
          case 1: for (int i = 0; i < vle_size; i++) {
              Logm("Element %i, mask = %x, inv mask = %x, reg = %x, mem = %x", i,
                   masks[i], invert_masks[i], reg_file_addr_8[i],
                   last_access_host_addr[i]);
            }
            break;
          case 2:
            for (int i = 0; i < vle_size; i += 2) {
              Logm("Element %i, mask = %x, inv mask = %x, reg = %x, mem = %x", i,
                   *(uint16_t *)&masks[i], *(uint16_t *)&invert_masks[i],
                   *(uint16_t *)&reg_file_addr_8[i],
                   *(uint16_t *)&last_access_host_addr[i]);
            }
            break;
          case 4:
            for (int i = 0; i < vle_size; i += 4) {
              Logm("Element %i, mask = %x, inv mask = %x, reg = %x, mem = %x", i,
                   *(uint32_t *)&masks[i], *(uint32_t *)&invert_masks[i],
                   *(uint32_t *)&reg_file_addr_8[i],
                   *(uint32_t *)&last_access_host_addr[i]);
            }
            break;
          case 8:
            for (int i = 0; i < vle_size; i += 8) {
              Logm("Element %i, mask = %lx, inv mask = %lx, reg = %lx, mem = %lx",
                   i, *(uint64_t *)&masks[i], *(uint64_t *)&invert_masks[i],
                   *(uint64_t *)&reg_file_addr_8[i],
                   *(uint64_t *)&last_access_host_addr[i]);
            }
            break;
          default:
                  panic("Unexpected vwidth = %d", s->v_width);
        }
  # endif // DEBUG_FAST_VLE

        for (int i = 0; i < VLMAX_8; i++) {
          invert_masks[i] = ~masks[i];
          masks[i] &= last_access_host_addr_u8[i];
          if (RVV_AGNOSTIC && vtype->vma) {
            invert_masks[i] = 0xff;
          } else {
            invert_masks[i] &= reg_file_addr_8[i];
          }
          masks[i] |= invert_masks[i];
        }
        memcpy(reg_file_addr, masks, vle_size);
        fast_vle = true;
      }
    }
  #endif // !CONFIG_SHARE && !CONFIG_TDATA1_MCONTROL6

    // Store all seg8 intermediate data
    uint64_t vloadBuf[8];

    if (!fast_vle) {  // this block is the original slow path
      for (uint64_t idx = vstart->val; idx < vl_val; idx++) {
        fofvl = idx;
        #ifdef CONFIG_RVH
        vstvaltmp = vstval->val;
        #endif // CONFIG_RVH
        stvaltmp  = stval->val;
        mtvaltmp  = mtval->val;

        if (s->vm == 0 && get_mask(0, idx) == 0) {
          if (RVV_AGNOSTIC && vtype->vma) {
            tmp_reg[1] = (uint64_t) -1;
            for (fn = 0; fn < nf; fn++) {
              set_vreg(vd + fn * emul, idx, tmp_reg[1], eew, 0, 0);
              IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * emul, idx, tmp_reg[1], eew));
            }
          }
          continue;
        }
        for (fn = 0; fn < nf; fn++) {
          addr = base_addr + idx * stride + (idx * nf * is_unit_stride + fn) * s->v_width;

          IFDEF(CONFIG_TDATA1_MCONTROL6, if (trigger_mcontrol6_active(cpu.TM)) { \
                                            trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_LOAD, addr, TRIGGER_NO_VALUE); \
                                            trigger_handler(TRIG_TYPE_MCONTROL6, action, addr); \
                                          })
          isa_vec_misalign_data_addr_check(addr, s->v_width, MEM_TYPE_READ);

          IFDEF(CONFIG_MULTICORE_DIFF, need_read_golden_mem = true);
          if (fofvl == 0) {
            rtl_lm(s, &vloadBuf[fn], &addr, 0, s->v_width, mmu_mode);
            IFDEF(CONFIG_MULTICORE_DIFF, set_vec_load_difftest_info(fn, s->v_width));
          } else {
            rtl_lm(s, &tmp_reg[1], &addr, 0, s->v_width, mmu_mode);
            IFDEF(CONFIG_MULTICORE_DIFF, set_vec_load_difftest_info(fn, s->v_width));
            set_vreg(vd + fn * emul, idx, tmp_reg[1], eew, 0, 0);
            IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * emul, idx, vec_load_diffteset_buf[fn], eew));
          }

        }
        if (fofvl == 0) {
          for (fn = 0; fn < nf; fn++) {
            set_vreg(vd + fn * emul, idx, vloadBuf[fn], eew, 0, 0);
            IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * emul, idx, vec_load_diffteset_buf[fn], eew));
          }
        }

      }
    }
  }

  // Mask agnostic, align to dut
  /**
  * when exception was raised at no-zero index element, it's not a real exception,
  * in this situation, only need to modify vl, the vector tail and vector mask
  * can keep old value or according to agnostic/undisturbed policy to set 1/old value.
  *
  * we choice to according to agnostic/undisturbed policy to set 1/old value.
  */
  if(fofvl < (vl_val - 1)){ // set mask of vector element to 1
    for (uint64_t idx = fofvl; idx < vl_val; idx++) {
      if (s->vm == 0 && get_mask(0, idx) == 0) {
        if (RVV_AGNOSTIC && vtype->vma) {
          tmp_reg[1] = (uint64_t) -1;
          for (fn = 0; fn < nf; fn++) {
            set_vreg(vd + fn * emul, idx, tmp_reg[1], eew, 0, 0);
            IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * emul, idx, tmp_reg[1], eew));
          }
        }
      }
    }
  }

  // Tail agnostic is not handled in fast path
  if (RVV_AGNOSTIC && (mode == MODE_MASK || vtype->vta) && vl_val > ori_vstart) {   // set tail of vector register to 1
    int vlmax =  mode == MODE_MASK ? VLEN / 8 : get_vlen_max(eew, vemul, 0);
    if (nf == 1 && !ISDEF(CONFIG_MULTICORE_DIFF) && vl_val < (uint64_t)vlmax) {
      uint8_t *dst = (uint8_t *)&cpu.vr + vd * (VLEN / 8);
      memset(dst + vl_val * s->v_width, 0xff, ((uint64_t)vlmax - vl_val) * s->v_width);
    } else {
      for(int idx = vl_val; idx < vlmax; idx++) {
        tmp_reg[1] = (uint64_t) -1;
        for (fn = 0; fn < nf; fn++) {
          set_vreg(vd + fn * emul, idx, tmp_reg[1], eew, 0, 0);
          IFDEF(CONFIG_MULTICORE_DIFF, set_vec_dual_difftest_reg_idx(fn * emul, idx, tmp_reg[1], eew));
        }
      }
    }
  }

  pop_context();

  vstart->val = 0;
  fofvl = 0;
  cpu.isVldst = false;
  vp_set_dirty();
}

#endif // CONFIG_RVV
