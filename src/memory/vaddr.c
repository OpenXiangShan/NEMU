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

#include "common.h"
#include <isa.h>
//#include <profiling/betapoint-ext.h>
#include <profiling/profiling_control.h>
#include "../local-include/intr.h"

#if defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE)
#define ENABLE_HOSTTLB 1
#endif

#include <memory/paddr.h>
#include <memory/vaddr.h>
#include <memory/host-tlb.h>
#include <cpu/decode.h>
#include <cpu/cpu.h>
#ifdef CONFIG_AME_MATRIX_PAGE_CHECK
#include <ame/matrix_page_check.h>
#endif // CONFIG_AME_MATRIX_PAGE_CHECK

void isa_mmio_misalign_data_addr_check(paddr_t paddr, vaddr_t vaddr, int len, int type, int is_cross_page);

static paddr_t vaddr_trans_and_check_exception(vaddr_t vaddr, int len, int type, bool* exp) {
  paddr_t mmu_ret = isa_mmu_translate(vaddr, len, type);
  *exp = (mmu_ret & PAGE_MASK) != MEM_RET_OK;
  paddr_t paddr = (mmu_ret & ~PAGE_MASK) | (vaddr & PAGE_MASK);
  if (*exp) {
    return 0;
  }
  if (cpu.pbmt != 0) {
    isa_mmio_misalign_data_addr_check(paddr, vaddr, len, type, true);
  }
  *exp = !check_paddr(paddr, len, type, type, cpu.mode, vaddr);
  return paddr;
}

static word_t vaddr_read_cross_page(vaddr_t addr, int len, int type, int trap_type, bool needTranslate) {
  vaddr_t vaddr = addr;
  word_t data = 0;
  int i;
  for (i = 0; i < len; i ++, vaddr ++) {
    paddr_t paddr = vaddr;
    if (needTranslate) {
      paddr_t mmu_ret = isa_mmu_translate(vaddr, 1, trap_type);
      int ret = mmu_ret & PAGE_MASK;
      if (ret != MEM_RET_OK) return 0;
      paddr = (mmu_ret & ~PAGE_MASK) | (vaddr & PAGE_MASK);
    }

#ifdef CONFIG_MULTICORE_DIFF
    if (trap_type == MEM_TYPE_IFETCH) {
      if (!isa_pmp_check_permission(paddr, 1, MEM_TYPE_IFETCH, cpu.mode) ||
          !isa_pma_check_permission(paddr, 1, MEM_TYPE_IFETCH)) {
        Log("pmp or pma check failed when ifetch");

        cpu.trapInfo.tval = vaddr;
        longjmp_exception(EX_IAF);
      }
    }
    word_t byte = (trap_type == MEM_TYPE_IFETCH ? golden_pmem_read(paddr, 1) : paddr_read(paddr, 1, type, trap_type, cpu.mode | CROSS_PAGE_LD_FLAG, vaddr));
#else
    word_t byte = paddr_read(paddr, 1, type, trap_type, cpu.mode | CROSS_PAGE_LD_FLAG, vaddr);
#endif
    data |= byte << (i << 3);
  }
  return data;
}

static void vaddr_write_cross_page(vaddr_t addr, int len, word_t data, bool needTranslate) {
  // (unaligned & cross page) store, align with dut(xs)
  //                  4KB|
  // +---+---+---+---+---+---+---+---+---+---+---+---+
  // |   sd    *   *   *   *   *   *   *   *         |
  // +---+---+---+---+---+---+---+---+---+---+---+---+
  //  split to:
  //                  4KB|
  // +---+---+---+---+---+---+---+---+---+---+---+---+
  // | store1              *   *   *   *   *         | current page
  // +---+---+---+---+---+---+---+---+---+---+---+---+
  // +---+---+---+---+---+---+---+---+---+---+---+---+
  // | store2  *   *   *                             | next page
  // +---+---+---+---+---+---+---+---+---+---+---+---+

  vaddr_t cur_pg_st_vaddr = addr;
  vaddr_t next_pg_st_vaddr = (addr & ~PAGE_MASK) + PAGE_SIZE;
  int cur_pg_st_len = next_pg_st_vaddr - cur_pg_st_vaddr;
  int next_pg_st_len = len - cur_pg_st_len;
  word_t cur_pg_st_mask = 0;
  int i = 0;
  for (; i < cur_pg_st_len; i++) {
    cur_pg_st_mask = (cur_pg_st_mask << 8) | 0xffUL;
  }
  word_t cur_pg_st_data = data & cur_pg_st_mask;
  word_t next_pg_st_data = data >> (cur_pg_st_len << 3);
  bool partial_vector_store = false;
#ifdef CONFIG_RVV
  // Non-segment unit-stride vector stores can write the first page before
  // the next page faults. Keep both-page checks for other store types.
  partial_vector_store = cpu.isVecUnitStore;
#endif
  if (needTranslate) {
    Logm("vaddr_write_cross_page!");
    bool cur_pg_st_exp = false;
    bool next_pg_st_exp = false;
    paddr_t cur_pg_st_paddr = vaddr_trans_and_check_exception(cur_pg_st_vaddr, cur_pg_st_len, MEM_TYPE_WRITE, &cur_pg_st_exp);
    if (partial_vector_store) {
      if (cur_pg_st_exp) return;
      paddr_write(cur_pg_st_paddr, cur_pg_st_len, cur_pg_st_data, cpu.mode | CROSS_PAGE_ST_FLAG, cur_pg_st_vaddr);
    }
    paddr_t next_pg_st_paddr = vaddr_trans_and_check_exception(next_pg_st_vaddr, next_pg_st_len, MEM_TYPE_WRITE, &next_pg_st_exp);

    if (!cur_pg_st_exp && !next_pg_st_exp) {
      if (!partial_vector_store) {
        paddr_write(cur_pg_st_paddr, cur_pg_st_len, cur_pg_st_data, cpu.mode | CROSS_PAGE_ST_FLAG, cur_pg_st_vaddr);
      }
      paddr_write(next_pg_st_paddr, next_pg_st_len, next_pg_st_data, cpu.mode | CROSS_PAGE_ST_FLAG, next_pg_st_vaddr);
    }
  } else {
    bool cur_pg_st_exp = !check_paddr(cur_pg_st_vaddr, cur_pg_st_len, MEM_TYPE_WRITE, MEM_TYPE_WRITE, cpu.mode, cur_pg_st_vaddr);
    if (partial_vector_store) {
      if (cur_pg_st_exp) return;
      paddr_write(cur_pg_st_vaddr, cur_pg_st_len, cur_pg_st_data, cpu.mode | CROSS_PAGE_ST_FLAG, cur_pg_st_vaddr);
    }
    bool next_pg_st_exp = !check_paddr(next_pg_st_vaddr, next_pg_st_len, MEM_TYPE_WRITE, MEM_TYPE_WRITE, cpu.mode, next_pg_st_vaddr);
    if (!cur_pg_st_exp && !next_pg_st_exp) {
      if (!partial_vector_store) {
        paddr_write(cur_pg_st_vaddr, cur_pg_st_len, cur_pg_st_data, cpu.mode | CROSS_PAGE_ST_FLAG, cur_pg_st_vaddr);
      }
      paddr_write(next_pg_st_vaddr, next_pg_st_len, next_pg_st_data, cpu.mode | CROSS_PAGE_ST_FLAG, next_pg_st_vaddr);
    }
  }

}


#ifndef ENABLE_HOSTTLB

__attribute__((noinline))
static word_t vaddr_mmu_read(struct Decode *s, vaddr_t addr, int len, int type, int trap_type) {
  vaddr_t vaddr = addr;
  paddr_t pg_base = isa_mmu_translate(addr, len, trap_type);
  int ret = pg_base & PAGE_MASK;
  if (ret == MEM_RET_OK) {
    addr = pg_base | (addr & PAGE_MASK);
#ifdef CONFIG_MULTICORE_DIFF
    if (trap_type == MEM_TYPE_IFETCH) {
      if (!isa_pmp_check_permission(addr, len, MEM_TYPE_IFETCH, cpu.mode) ||
          !isa_pma_check_permission(addr, len, MEM_TYPE_IFETCH)) {
        Log("pmp or pma check failed when ifetch");

        cpu.trapInfo.tval = vaddr;
        longjmp_exception(EX_IAF);
      }
    }
    word_t rdata = (trap_type == MEM_TYPE_IFETCH ? golden_pmem_read(addr, len) : paddr_read(addr, len, type, trap_type, cpu.mode, vaddr));
#else
    word_t rdata = paddr_read(addr, len, type, trap_type, cpu.mode, vaddr);
#endif // CONFIG_MULTICORE_DIFF
    ref_log_cpu("mmu_read: vaddr 0x%lx, paddr 0x%lx, rdata 0x%lx",
        vaddr, addr, rdata);
    return rdata;
  }
  return 0;
}

#ifdef CONFIG_RV_AME
__attribute__((noinline))
static void vaddr_mmu_read_matrix(struct Decode *s, vaddr_t base, vaddr_t stride,
                                 int row, int column, int msew, bool transpose,
                                 char m_name, int mreg_id) {
  vaddr_t vbase = base;
  paddr_t pg_base = isa_mmu_translate(base, 1 << msew, MEM_TYPE_MATRIX_READ);
  int ret = pg_base & PAGE_MASK;
  assert(ret == MEM_RET_OK);
  base = pg_base | (base & PAGE_MASK);
  paddr_read_matrix(base, stride, row, column, msew, transpose,
                    cpu.mode, vbase, m_name, mreg_id);
#ifdef CONFIG_SHARE
  if (unlikely(dynamic_config.debug_difftest)) {
    fprintf(stderr, "[NEMU] mmu_read matrix: vbase %#lx, pbase %#lx, stride %lu,\n"
                    "                        row %d, column %d, msew %d, transpose %d,\n"
                    "                        m_name %c, mreg_id %d\n",
      vbase, base, stride, row, column, msew, transpose, m_name, mreg_id);
  }
#endif // CONFIG_SHARE
}
#endif // CONFIG_RV_AME

__attribute__((noinline))
static void vaddr_mmu_write(struct Decode *s, vaddr_t addr, int len, word_t data) {
  vaddr_t vaddr = addr;
  paddr_t pg_base = isa_mmu_translate(addr, len, MEM_TYPE_WRITE);
  int ret = pg_base & PAGE_MASK;
  if (ret == MEM_RET_OK) {
    addr = pg_base | (addr & PAGE_MASK);
    ref_log_cpu("mmu_write: vaddr 0x%lx, paddr 0x%lx, len %d, data 0x%lx",
        vaddr, addr, len, data);
    paddr_write(addr, len, data, cpu.mode, vaddr);
  }
}

#ifdef CONFIG_RV_AME
__attribute__((noinline))
static void vaddr_mmu_write_matrix(struct Decode *s, vaddr_t base, vaddr_t stride,
                                   int row, int column, int msew, bool transpose,
                                   char m_name, int mreg_id) {
  vaddr_t vbase = base;
  paddr_t pg_base = isa_mmu_translate(base, 1 << msew, MEM_TYPE_MATRIX_WRITE);
  int ret = pg_base & PAGE_MASK;
  assert(ret == MEM_RET_OK);
  base = pg_base | (base & PAGE_MASK);
#ifdef CONFIG_SHARE
  if (unlikely(dynamic_config.debug_difftest)) {
    fprintf(stderr, "[NEMU] mmu_write matrix: vbase %#lx, pbase %#lx, stride %lu,\n"
                    "                         row %d, column %d, msew %d, transpose %d,\n"
                    "                         m_name %d, mreg_id %d\n",
      vbase, base, stride, row, column, msew, transpose, m_name, mreg_id);
  }
#endif // CONFIG_SHARE
  paddr_write_matrix(base, stride, row, column, msew, transpose,
                      cpu.mode, vbase, m_name, mreg_id);
}
#endif // CONFIG_RV_AME

#endif // ENABLE_HOSTTLB

static void check_next_page_canonical(vaddr_t addr, int len, int type) {
  /* 2/4/8-byte cross-page access: check the second page. 16-byte and
     wider, AMO, and vector unit-stride stores are not checked here. */
  if (len > 8 || cpu.amo) return;
#ifdef CONFIG_RVV
  if (cpu.isVecUnitStore) return;
#endif
  isa_mmu_check((addr & ~PAGE_MASK) + PAGE_SIZE, 1, type);
}

static inline word_t vaddr_read_internal(void *s, vaddr_t addr, int len, int trap_type, int mmu_mode) {
  int type = trap_type;
#ifdef CONFIG_RVH
  extern bool hlvx;
  // Only the final HLVX read requires R+X; translation remains a load.
  if (hlvx && trap_type == MEM_TYPE_READ) type = MEM_TYPE_READ_EXEC;
#endif

  addr = get_effective_address(addr, trap_type);

  bool is_cross_page = false;
  void isa_misalign_data_addr_check(vaddr_t vaddr, int len, int type);
  if (trap_type != MEM_TYPE_IFETCH) {
    isa_misalign_data_addr_check(addr, len, trap_type);
    is_cross_page = ((addr & PAGE_MASK) + len) > PAGE_SIZE && len != 1;
  }

  if (unlikely(mmu_mode == MMU_DYNAMIC || mmu_mode == MMU_TRANSLATE)) {
    Logm("Checking mmu when MMU_DYN");
    mmu_mode = isa_mmu_check(addr, len, trap_type);
  }

  if (is_cross_page) {
    check_next_page_canonical(addr, len, trap_type);
    return vaddr_read_cross_page(addr, len, type, trap_type, mmu_mode == MMU_DYNAMIC || mmu_mode == MMU_TRANSLATE);
  }
  if (mmu_mode == MMU_DIRECT) {
    Logm("Paddr reading directly");
    return paddr_read(addr, len, type, trap_type, cpu.mode, addr);
  }
  return MUXDEF(ENABLE_HOSTTLB, hosttlb_read, vaddr_mmu_read) ((struct Decode *)s, addr, len, type, trap_type);
  return 0;

}

#ifdef CONFIG_RV_AME
#ifdef CONFIG_AME_MATRIX_PAGE_CHECK
static inline int matrix_mmu_access_type(int type) {
  assert(type == MEM_TYPE_MATRIX_READ || type == MEM_TYPE_MATRIX_WRITE);
  return type == MEM_TYPE_MATRIX_READ ? MEM_TYPE_READ : MEM_TYPE_WRITE;
}

// Keep MMU integration here; the AME module owns the matrix footprint and
// register execution.
int vaddr_matrix_mmu_mode(vaddr_t base, int len, int type, int *cause) {
  *cause = 0;
  int mmu_mode = MMU_DIRECT;
  const int mmu_type = matrix_mmu_access_type(type);
  PUSH_CONTEXT(cause);
  if (*cause == 0) {
    mmu_mode = isa_mmu_check(base, len, mmu_type);
  }
  pop_context();
  return mmu_mode;
}

int vaddr_matrix_translate_page(vaddr_t va, size_t len, int type,
                                int mmu_mode, paddr_t *paddr) {
  const int mmu_type = matrix_mmu_access_type(type);
  if (mmu_mode == MMU_DIRECT) {
    *paddr = va & ~(paddr_t)PAGE_MASK;
    return 0;
  }

  int cause = 0;
  PUSH_CONTEXT(&cause);
  if (cause == 0) {
    paddr_t result = isa_mmu_translate(va, len, mmu_type);
    if ((result & PAGE_MASK) == MEM_RET_OK) {
      *paddr = result & ~(paddr_t)PAGE_MASK;
    } else {
      cause = mmu_type == MEM_TYPE_WRITE ? EX_SPF : EX_LPF;
    }
  }
  pop_context();
  return cause;
}
#endif // CONFIG_AME_MATRIX_PAGE_CHECK

static inline void vaddr_read_matrix_internal(struct Decode *s, vaddr_t base, vaddr_t stride,
                                               int row, int column, int msew, bool transpose,
                                               int mmu_mode, char m_name , int mreg_id) {
  assert(mmu_mode == MMU_TRANSLATE);
#ifdef CONFIG_AME_MATRIX_PAGE_CHECK
  matrix_page_check_t check;
  ame_matrix_page_check_preflight_read(s, base, stride, row, column, msew,
                                       transpose, m_name, mreg_id, &check);
  paddr_read_matrix_checked(check.base_paddr, stride, row, column, msew,
                            transpose, base, m_name, mreg_id, &check);
  return;
#endif
  if (mmu_mode == MMU_TRANSLATE) {
    Logm("Checking mmu when MMU_DYN");
    mmu_mode = isa_mmu_check(base, 1 << msew, MEM_TYPE_MATRIX_READ);
  }
  if (mmu_mode == MMU_DIRECT) {
    Logm("Paddr reading directly");
    paddr_read_matrix(base, stride, row, column, msew, transpose,
                             cpu.mode, base, m_name, mreg_id);
  } else {
    MUXDEF(ENABLE_HOSTTLB, hosttlb_read_matrix, vaddr_mmu_read_matrix) (s, base, stride,
      row, column, msew, transpose, m_name, mreg_id);
  }
}
#endif // CONFIG_RV_AME

#ifdef CONFIG_RVV
extern void dummy_hosttlb_translate(struct Decode *s, vaddr_t vaddr, int len, bool is_write);

void dummy_vaddr_data_read(struct Decode *s, vaddr_t addr, int len, int mmu_mode) {

  addr = get_effective_address(addr, MEM_TYPE_READ);

  assert(!ISDEF(CONFIG_SHARE));
  if (unlikely(mmu_mode == MMU_DYNAMIC || mmu_mode == MMU_TRANSLATE)) {
    Logm("Checking mmu when MMU_DYN for dummy read");
    mmu_mode = isa_mmu_check(addr, len, MEM_TYPE_READ);
  }

  if (mmu_mode == MMU_DIRECT) {
    return;
  }
  if (ISDEF(ENABLE_HOSTTLB)) {
    dummy_hosttlb_translate(s, addr, len, false);
  }
}
#endif // CONFIG_RVV

word_t vaddr_ifetch(vaddr_t addr, int len) {
  return vaddr_read_internal(NULL, addr, len, MEM_TYPE_IFETCH, MMU_DYNAMIC);
}

word_t vaddr_read(struct Decode *s, vaddr_t addr, int len, int mmu_mode) {
  Logm("Reading vaddr %lx", addr);
  return vaddr_read_internal(s, addr, len, MEM_TYPE_READ, mmu_mode);
}

void vaddr_read_matrix(struct Decode *s, vaddr_t base, vaddr_t stride,
                       int row, int column, int msew, bool transpose, int mmu_mode,
                       char m_name, int mreg_id) {
#ifdef CONFIG_RV_AME
  Logm("Reading vaddr matrix %lx", base);
  vaddr_read_matrix_internal(s, base, stride, row, column, msew, transpose, mmu_mode, m_name, mreg_id);
#endif // CONFIG_RV_AME
}

#ifdef CONFIG_RVV
void dummy_vaddr_write(struct Decode *s, vaddr_t addr, int len, int mmu_mode) {

  addr = get_effective_address(addr, MEM_TYPE_WRITE);

  assert(!ISDEF(CONFIG_SHARE));
  if (unlikely(mmu_mode == MMU_DYNAMIC || mmu_mode == MMU_TRANSLATE)) {
    mmu_mode = isa_mmu_check(addr, len, MEM_TYPE_WRITE);
  }
  if (mmu_mode == MMU_DIRECT) {
    return;
  }
  if (ISDEF(ENABLE_HOSTTLB)) {
    dummy_hosttlb_translate(s, addr, len, true);
  }
}
#endif // CONFIG_RVV

void vaddr_write(struct Decode *s, vaddr_t addr, int len, word_t data, int mmu_mode) {

  addr = get_effective_address(addr, MEM_TYPE_WRITE);

  void isa_misalign_data_addr_check(vaddr_t vaddr, int len, int type);
  isa_misalign_data_addr_check(addr, len, MEM_TYPE_WRITE);

  bool is_cross_page = ((addr & PAGE_MASK) + len) > PAGE_SIZE && len != 1;

  if (unlikely(mmu_mode == MMU_DYNAMIC || mmu_mode == MMU_TRANSLATE)) {
    mmu_mode = isa_mmu_check(addr, len, MEM_TYPE_WRITE);
  }

  if (is_cross_page) {
    check_next_page_canonical(addr, len, MEM_TYPE_WRITE);
    vaddr_write_cross_page(addr, len ,data, mmu_mode == MMU_DYNAMIC || mmu_mode == MMU_TRANSLATE);
    return;
  }
  if (mmu_mode == MMU_DIRECT) {
    paddr_write(addr, len, data, cpu.mode, addr);
    return;
  }
  MUXDEF(ENABLE_HOSTTLB, hosttlb_write, vaddr_mmu_write) (s, addr, len, data);
}

#ifdef CONFIG_RV_AME
void vaddr_write_matrix(struct Decode *s, vaddr_t base, vaddr_t stride,
                        int row, int column, int msew, bool transpose, int mmu_mode,
                        char m_name, int mreg_id) {
  assert(mmu_mode == MMU_TRANSLATE);
#ifdef CONFIG_AME_MATRIX_PAGE_CHECK
  matrix_page_check_t check;
  ame_matrix_page_check_preflight_write(s, base, stride, row, column, msew,
                                        transpose, m_name, mreg_id, &check);
  paddr_write_matrix_checked(check.base_paddr, stride, row, column, msew,
                             transpose, base, m_name, mreg_id, &check);
  return;
#endif
  if (mmu_mode == MMU_TRANSLATE) {
    mmu_mode = isa_mmu_check(base, msew, MEM_TYPE_WRITE);
  }
  if (mmu_mode == MMU_DIRECT) {
    paddr_write_matrix(base, stride, row, column, msew, transpose, cpu.mode, base, m_name, mreg_id);
  } else {
    MUXDEF(ENABLE_HOSTTLB, hosttlb_write_matrix, vaddr_mmu_write_matrix) (s, base, stride,
      row, column, msew, transpose, m_name, mreg_id);
  }
}
#endif // CONFIG_RV_AME

word_t vaddr_read_safe(vaddr_t addr, int len) {
  // FIXME: when reading fails, return an error instead of raising exceptions
  return vaddr_read_internal(NULL, addr, len, MEM_TYPE_READ, MMU_DYNAMIC);
}
