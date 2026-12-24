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

#include <assert.h>
#include <cpu/difftest/ame/amu_ctrl_queue_wrapper.h>
#include <ctrl/ame/cutest.h>
#include <isa.h>
#include <macro.h>
#include <memory/host.h>
#ifdef CONFIG_RV_AME
#include <ame/mstore.h>
#include <ame/matrix-memory.h>
#endif
#include <memory/cmo_write_watch.h>
#include <memory/paddr.h>
#include <memory/store_queue_wrapper.h>
#include <memory/store_log_hash.h>
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include <ame/svstore_queue_wrapper.h>
#endif // CONFIG_AME_MEM_ACCESS_CHECK
#include <device/mmio.h>
#include <stdlib.h>
#include <time.h>
#include <cpu/cpu.h>
#include "../local-include/csr.h"
#include "../local-include/intr.h"

unsigned long MEMORY_SIZE = CONFIG_MSIZE;

extern Decode *prev_s;

#if defined(CONFIG_MULTICORE_DIFF) && defined(CONFIG_RVV)
extern uint64_t vec_read_golden_mem_addr;
extern uint64_t vec_read_golden_mem_data;
bool need_read_golden_mem = false;
#endif // defined(CONFIG_MULTICORE_DIFF) && defined(CONFIG_RVV)

#ifdef CONFIG_USE_MMAP
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
static uint8_t *pmem = NULL;
#elif CONFIG_ENABLE_MEM_DEDUP
// When memory deduplication is enabled, the pmem is allocated by DUT
static uint8_t *pmem = NULL;
#else
static uint8_t pmem[CONFIG_MSIZE] PG_ALIGN = {};
#endif

#ifdef CONFIG_CUSTOM_TENSOR
#define URAM_SIZE 0x20000000 // 512 M
static uint8_t *uram = NULL;

#define URAM_OFFSET (uint8_t *)(pmem- CONFIG_MBASE)
#endif

#define HOST_PMEM_OFFSET (uint8_t *)(pmem - CONFIG_MBASE)

uint8_t *get_pmem()
{
  return pmem;
}

char *mapped_cpt_file = NULL;
bool map_image_as_output_cpt = false;

#ifdef CONFIG_CUSTOM_TENSOR
uint8_t *get_uram(){
  return uram;
}
uint8_t* uram_guest_to_host(paddr_t paddr) { return paddr + URAM_OFFSET; }
paddr_t uram_host_to_guest(uint8_t *haddr) { return haddr - URAM_OFFSET; }
#endif

uint8_t* guest_to_host(paddr_t paddr) { return paddr + HOST_PMEM_OFFSET; }
paddr_t host_to_guest(uint8_t *haddr) { return haddr - HOST_PMEM_OFFSET; }

static inline word_t pmem_read(paddr_t addr, int len) {
#if defined(CONFIG_MULTICORE_DIFF) && defined(CONFIG_RVV)
  if (need_read_golden_mem) {
    need_read_golden_mem = false;
    vec_read_golden_mem_addr = addr;
    vec_read_golden_mem_data = golden_pmem_read(addr, len);
  }
#endif // defined(CONFIG_MULTICORE_DIFF) && defined(CONFIG_RVV)

#ifdef CONFIG_MEMORY_REGION_ANALYSIS
  analysis_memory_commit(addr);
#endif
  return host_read(guest_to_host(addr), len);
}

#ifdef CONFIG_RV_AME
static inline void pmem_dispatch_matrix_read(paddr_t base, paddr_t stride,
                                             int row, int column, int msew, bool transpose,
                                             char m_name, int mreg_id) {
#ifdef CONFIG_MEMORY_REGION_ANALYSIS
  analysis_memory_commit(base);
#endif // CONFIG_MEMORY_REGION_ANALYSIS
#ifdef CONFIG_DIFFTEST_AMU_CTRL
  amu_ctrl_queue_mls_emplace(mreg_id, 0, transpose, m_name == 'c', m_name == 'a',
    base, stride,
    m_name == 'b' ? column : row,
    m_name == 'b' ? row : column,
    msew
  );
#endif // CONFIG_DIFFTEST_AMU_CTRL
#ifdef CONFIG_SHARE_CTRL
  cutest_mls_emplace(mreg_id, 0, transpose, m_name == 'c', m_name == 'a',
    base,
    stride,
    m_name == 'b' ? column : row,
    m_name == 'b' ? row : column,
    msew
  );
#endif // CONFIG_SHARE_CTRL
#ifndef CONFIG_SHARE_REF
  pmem_read_matrix(base, stride, row, column, msew, transpose, m_name, mreg_id);
#endif // CONFIG_SHARE_REF
}
#endif // CONFIG_RV_AME

static inline void pmem_write(paddr_t addr, int len, word_t data, int cross_page_store) {
#ifdef CONFIG_DIFFTEST_STORE_COMMIT
  store_commit_queue_push(addr, data, len, cross_page_store);
#endif
#ifdef CONFIG_MEMORY_REGION_ANALYSIS
  analysis_memory_commit(addr);
#endif
  switch (len) {
    case 1: case 2: case 4:
    IFDEF(CONFIG_ISA64, case 8:)
      host_write(guest_to_host(addr), len, data); break;
    // strange length, only valid from cross page write
    case 3:
    IFDEF(CONFIG_ISA64, case 5: case 6: case 7:)
      if (cross_page_store) {
        int i = 0;
        for (; i < len; i++, addr++) {
          host_write(guest_to_host(addr), 1, data & 0xffUL);
          data >>= 8;
        }
        break;
      }
    IFDEF(CONFIG_RT_CHECK, default: assert(0));
  }
}

#ifdef CONFIG_RV_AME
static inline void pmem_dispatch_matrix_write(paddr_t base, paddr_t stride,
                                              int row, int column, int msew, bool transpose,
                                              char m_name, int mreg_id) {
#ifdef CONFIG_DIFFTEST_STORE_COMMIT
  matrix_store_commit_queue_push(base, stride, row, column, msew, transpose);
#endif // CONFIG_DIFFTEST_STORE_COMMIT
#ifdef CONFIG_DIFFTEST_AMU_CTRL
  amu_ctrl_queue_mls_emplace(mreg_id, 1, transpose, m_name == 'c', m_name == 'a',
    base, stride,
    m_name == 'b' ? column : row,
    m_name == 'b' ? row : column,
    msew
  );
#endif // CONFIG_DIFFTEST_AMU_CTRL
#ifdef CONFIG_SHARE_CTRL
  cutest_mls_emplace(mreg_id, 1, transpose, m_name == 'c', m_name == 'a',
    base, stride,
    m_name == 'b' ? column : row,
    m_name == 'b' ? row : column,
    msew
  );
#endif // CONFIG_SHARE_CTRL
#ifdef CONFIG_MEMORY_REGION_ANALYSIS
  analysis_memory_commit(base);
#endif // CONFIG_MEMORY_REGION_ANALYSIS
#ifndef CONFIG_SHARE_REF
  pmem_write_matrix(base, stride, row, column, msew, transpose, m_name, mreg_id);
#endif // CONFIG_SHARE_REF
}
#endif // CONFIG_RV_AME

static inline void raise_access_fault(int cause, vaddr_t vaddr) {
  cpu.trapInfo.tval = vaddr;
  // cpu.amo flag must be reset to false before longjmp_exception,
  // including longjmp_exception(access fault), longjmp_exception(page fault)
  cpu.amo = false;
  longjmp_exception(cause);
}

static inline void raise_read_access_fault(int type, vaddr_t vaddr) {
  int cause = EX_LAF;
  if (type == MEM_TYPE_IFETCH || type == MEM_TYPE_IFETCH_READ) {
    cause = EX_IAF;
  } else if (cpu.amo || type == MEM_TYPE_WRITE || type == MEM_TYPE_WRITE_READ || type == MEM_TYPE_MATRIX_WRITE) {
    cause = EX_SAF;
  }
  raise_access_fault(cause, vaddr);
}

#ifdef CONFIG_SHARE
static inline void hardware_error_check(vaddr_t vaddr) {
  if (cpu.guided_exec && cpu.execution_guide.force_raise_exception && cpu.execution_guide.exception_num == EX_HWE
      IFDEF(CONFIG_GUIDED_TVAL, && vaddr == SELECT_DUT_INTR_TVAL_REG(EX_HWE))
  ) {
    cpu.trapInfo.tval = vaddr;
    cpu.amo = false;
    longjmp_exception(EX_HWE);
  }
}
#endif

// MMIO access currently does not support hardware misalignment.
void isa_mmio_misalign_data_addr_check(paddr_t paddr, vaddr_t vaddr, int len, int type, int is_cross_page) {
  if (unlikely((paddr & (len - 1)) != 0) || is_cross_page) {
    Logm("addr misaligned happened: paddr:" FMT_PADDR " vaddr:" FMT_WORD " len:%d type:%d pc:%lx", paddr, vaddr, len, type, cpu.pc);
    if (ISDEF(CONFIG_MMIO_AC_SOFT)) {
      int ex = cpu.amo || type == MEM_TYPE_WRITE ? EX_SAM : EX_LAM;
      cpu.trapInfo.tval = vaddr;
      longjmp_exception(ex);
    }
  }
}

void allocate_memory_with_mmap()
{
#ifdef CONFIG_USE_MMAP
  // When pmem is not NULL, assume it has already been allocated.
  // This is useful since init_mem may be called multiple times.
  // The memory space will be allocated only once at the first time called.
  if (pmem) {}

  pmem = mmap(NULL, MEMORY_SIZE, PROT_READ | PROT_WRITE,
      MAP_ANONYMOUS | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
  if (pmem == MAP_FAILED) {
    perror("mmap allocation failed");
    assert(0);
  }
  // MADV_HUGEPAGE is defined by Linux <sys/mman.h>; guard for non-Linux hosts.
#ifdef MADV_HUGEPAGE
  if (madvise(pmem, MEMORY_SIZE, MADV_HUGEPAGE) != 0) {
    perror("REF RAM MADV_HUGEPAGE");
  }
#endif
#ifdef CONFIG_CUSTOM_TENSOR
  uram = pmem + MEMORY_SIZE - URAM_SIZE;
#endif
#endif // CONFIG_USE_MMAP
}

void init_mem() {
  allocate_memory_with_mmap();

#ifdef CONFIG_DIFFTEST_STORE_COMMIT
  store_queue_reset();
#endif

#ifdef CONFIG_MEM_RANDOM
  srand(time(0));
  uint32_t *p = (uint32_t *)pmem;
  int i;
  for (i = 0; i < (int) (MEMORY_SIZE / sizeof(p[0])); i ++) {
    p[i] = rand();
  }
#endif
}

#if CONFIG_ENABLE_MEM_DEDUP || CONFIG_USE_MMAP
void set_pmem(bool pass_pmem_from_dut, uint8_t *_pmem)
{
  if (pass_pmem_from_dut) {
    Log("Set pmem start to %p", _pmem);
    pmem = _pmem;
  } else {
    allocate_memory_with_mmap();
  }
}
#endif

/* Memory accessing interfaces */

bool check_paddr(paddr_t addr, int len, int type, int trap_type, int mode, vaddr_t vaddr) {
  int pmp_type = type;
#ifdef CONFIG_RV_CFI
  if (cpu.shadow_stack_access) {
    // PMP W implies R; PMA still checks the actual access, even for SSPOPCHK.
    pmp_type = MEM_TYPE_WRITE;
    trap_type = MEM_TYPE_WRITE;
  }
#endif
  if (!isa_pmp_check_permission(addr, len, pmp_type, mode)) {
    if (trap_type == MEM_TYPE_WRITE || trap_type == MEM_TYPE_MATRIX_WRITE) {
      raise_access_fault(EX_SAF, vaddr);
    }else {
      Log("isa pmp check failed, vaddr=" FMT_WORD ", paddr=" FMT_PADDR ", len=0x%x, type=0x%x, mode=0x%x",
          vaddr, addr, len, type, mode);
      raise_read_access_fault(trap_type, vaddr);
    }
    return false;
  }
  if (!isa_pma_check_permission(addr, len, type)) {
    if (trap_type == MEM_TYPE_WRITE || trap_type == MEM_TYPE_MATRIX_WRITE) {
      raise_access_fault(EX_SAF, vaddr);
    }else {
      Log("isa pma check failed, vaddr=" FMT_WORD ", paddr=" FMT_PADDR ", len=0x%x, type=0x%x, mode=0x%x",
          vaddr, addr, len, type, mode);
      raise_read_access_fault(trap_type, vaddr);
    }
    return false;
  }

  #ifdef CONFIG_RV_MPT_CHECK
    if (!isa_mpt_check_permission(addr, len, type, mode)) {
      if (trap_type == MEM_TYPE_WRITE) {
        raise_access_fault(EX_SAF, vaddr);
      } else {
        Log("isa mpt check failed, vaddr=" FMT_WORD ", paddr=" FMT_PADDR ", len=0x%x, type=0x%x, mode=0x%x",
          vaddr, addr, len, type, mode);
        raise_read_access_fault(trap_type, vaddr);
      }
      return false;
    }
  #endif

  #ifdef CONFIG_RV_MBMC
  if (!isa_bmc_check_permission(addr, len, type, mode)){
    if (type == MEM_TYPE_WRITE || type == MEM_TYPE_MATRIX_WRITE) {
      raise_access_fault(EX_SAF, vaddr);
    } else {
      Log("isa mbmc check failed, vaddr=" FMT_WORD ", paddr=" FMT_PADDR ", len=0x%x, type=0x%x, mode=0x%x",
          vaddr, addr, len, type, mode);
      raise_read_access_fault(type, vaddr);
    }
    return false;
  }
  #endif
  return true;
}

#ifdef CONFIG_RV_MPT_CHECK
/* MPTE reads must bypass MPT itself, but still use the physical access checks and bus map. */
bool mpt_paddr_read(paddr_t addr, int len, word_t *data) {
  if (data == NULL || len <= 0 || len > (int)sizeof(word_t)) {
    return false;
  }

  if (!isa_pmp_check_permission_mmode(addr, len, MEM_TYPE_READ) ||
      !isa_pma_check_permission(addr, len, MEM_TYPE_READ)) {
    Log("PMP or PMA check failed for MPT walk at paddr " FMT_PADDR, addr);
    return false;
  }

  paddr_t last_addr = addr + len - 1;
  if (last_addr < addr) {
    Log("MPT walk address overflow at paddr " FMT_PADDR, addr);
    return false;
  }

  if (likely(in_pmem(addr))) {
    if (!in_pmem(last_addr)) {
      Log("MPT walk crosses the pmem boundary at paddr " FMT_PADDR, addr);
      return false;
    }
    *data = pmem_read(addr, len);
    return true;
  }

  if (is_in_mmio(addr)) {
    if (!mmio_is_real_device_range(addr, len)) {
      Log("Invalid MMIO read for MPT walk at paddr " FMT_PADDR, addr);
      return false;
    }
    *data = mmio_read(addr, len);
    return true;
  }

  Log("Invalid physical read for MPT walk at paddr " FMT_PADDR, addr);
  return false;
}
#endif

#ifdef CONFIG_RV_CFI
static inline void zicfiss_check_shadow_stack_paddr(paddr_t addr, vaddr_t vaddr) {
  // PBMT=IO overrides RAM's idempotency; PBMT=NC remains idempotent.
  if (cpu.shadow_stack_access &&
      (cpu.pbmt == 2 || is_in_mmio(addr) || !in_pmem(addr))) {
    raise_access_fault(EX_SAF, vaddr);
  }
}
#endif

static inline bool paddr_read_check(paddr_t addr, int len, int type,
                                    int trap_type, int mode, vaddr_t vaddr,
                                    int cross_page_load) {
  IFDEF(CONFIG_SHARE, hardware_error_check(vaddr);)

  assert(type == MEM_TYPE_READ || type == MEM_TYPE_READ_EXEC || type == MEM_TYPE_IFETCH_READ ||
    type == MEM_TYPE_IFETCH || type == MEM_TYPE_WRITE_READ || type == MEM_TYPE_MATRIX_READ || type == MEM_TYPE_MATRIX_WRITE);
  if (cpu.pbmt != 0) {
    isa_mmio_misalign_data_addr_check(addr, vaddr, len, MEM_TYPE_READ, cross_page_load);
  }

  IFDEF(CONFIG_RV_CFI, zicfiss_check_shadow_stack_paddr(addr, vaddr));
  return check_paddr(addr, len, type, trap_type, mode, vaddr);
}

static inline word_t paddr_read_pmem_after_check(paddr_t addr, int len,
                                                 int type, int mode) {
  uint64_t rdata = pmem_read(addr, len);
#ifdef CONFIG_SHARE
  ref_log_cpu("paddr read addr:" FMT_PADDR ", data: %016lx, len:%d, type:%d, mode:%d",
      addr, rdata, len, type, mode);
#endif // CONFIG_SHARE
  return rdata;
}

word_t paddr_read_pmem_checked(paddr_t addr, int len, int type, int trap_type,
                               int mode, vaddr_t vaddr) {
  int cross_page_load = (mode & CROSS_PAGE_LD_FLAG) != 0;
  mode &= ~CROSS_PAGE_LD_FLAG;

  if (!paddr_read_check(addr, len, type, trap_type, mode, vaddr,
                        cross_page_load)) {
    return 0;
  }

  return paddr_read_pmem_after_check(addr, len, type, mode);
}

word_t paddr_read(paddr_t addr, int len, int type, int trap_type, int mode, vaddr_t vaddr) {
  int cross_page_load = (mode & CROSS_PAGE_LD_FLAG) != 0;
  mode &= ~CROSS_PAGE_LD_FLAG;

  if (!paddr_read_check(addr, len, type, trap_type, mode, vaddr,
                        cross_page_load)) {
    return 0;
  }

  if (likely(in_pmem(addr))) {
    return paddr_read_pmem_after_check(addr, len, type, mode);
  }
  else {
    if (likely(is_in_mmio(addr))) {
      // check if the address is misaligned
      if (cpu.isVldst) {
        raise_read_access_fault(trap_type, vaddr);
        return 0;
      }

      isa_mmio_misalign_data_addr_check(addr, vaddr, len, MEM_TYPE_READ, cross_page_load);
#ifdef CONFIG_ENABLE_CONFIG_MMIO_SPACE
      if (!mmio_is_real_device(addr)) {
        raise_read_access_fault(trap_type, vaddr);
        return 0;
      }
#endif // CONFIG_ENABLE_CONFIG_MMIO_SPACE
      return mmio_read(addr, len);
    }
#ifdef CONFIG_SHARE
    if(dynamic_config.ignore_illegal_mem_access)
      return 0;
#endif // CONFIG_SHARE
    Logm("ERROR: invalid mem read from paddr " FMT_PADDR ", NEMU raise access exception\n", addr);
    raise_read_access_fault(trap_type, vaddr);
  }
  return 0;
}

#if defined(CONFIG_RV_AME) && !defined(CONFIG_AME_MATRIX_PAGE_CHECK) && \
    (defined(CONFIG_RV_PMP_CHECK) || defined(CONFIG_PMPTABLE_EXTENSION) || defined(CONFIG_RV_PMA_CHECK))
#define MATRIX_EXTRA_PHYS_CHECK 1
#include <memory/vaddr.h>

/* PAGE_CHECK=off physical-permission supplement for matrix accesses.  The
 * original base check has just passed.  PMP/PMA permission is uniform inside
 * the granularities used below and a PMPTABLE leaf covers one PAGE_SIZE, so
 * the base granule is already allowed; check every later granule touched by
 * an actual row.  Stride holes are never checked.  Addresses are derived from
 * the translated base by linear offsets, without translation or data access. */
static bool matrix_extra_phys_check(paddr_t base, paddr_t stride,
                                    int row, int column, int msew,
                                    bool transpose, int mode, vaddr_t vbase,
                                    int type) {
  const int memory_rows = transpose ? column : row;
  const int memory_columns = transpose ? row : column;
  size_t granule = PAGE_SIZE;
#ifdef CONFIG_RV_PMP_CHECK
  if (((size_t)1 << CONFIG_PMP_GRANULARITY) < granule) {
    granule = (size_t)1 << CONFIG_PMP_GRANULARITY;
  }
#endif
#ifdef CONFIG_RV_PMA_CHECK
  if (((size_t)1 << CONFIG_PMA_GRANULARITY) < granule) {
    granule = (size_t)1 << CONFIG_PMA_GRANULARITY;
  }
#endif
  if (memory_rows <= 0 || memory_columns <= 0) {
    return true;
  }
  const size_t row_bytes = matrix_row_bytes((size_t)memory_columns, msew);
  if (row_bytes == 0) {
    return true;
  }

  for (int i = 0; i < memory_rows; i++) {
    uint64_t offset, last_offset;
    paddr_t pa, last_pa;
    vaddr_t va, last_va;
    size_t skip = 0;

    if (__builtin_mul_overflow((uint64_t)i, (uint64_t)stride, &offset) ||
        __builtin_add_overflow(offset, (uint64_t)(row_bytes - 1), &last_offset) ||
        __builtin_add_overflow(base, offset, &pa) ||
        __builtin_add_overflow(base, last_offset, &last_pa) ||
        __builtin_add_overflow(vbase, offset, &va) ||
        __builtin_add_overflow(vbase, last_offset, &last_va)) {
      raise_read_access_fault(type, vbase);
      return false;
    }
    if ((pa & ~((paddr_t)granule - 1)) == (base & ~((paddr_t)granule - 1))) {
      skip = granule - (size_t)(pa & ((paddr_t)granule - 1));
    }
    if (skip >= row_bytes) {
      continue;
    }
    pa += (paddr_t)skip;
    va += (vaddr_t)skip;
    size_t left = row_bytes - skip;
    while (left > 0) {
      size_t chunk = granule - ((size_t)pa & (granule - 1));
      if (chunk > left) {
        chunk = left;
      }
      if (!check_paddr(pa, (int)chunk, type, type, mode, va)) {
        return false;
      }
      if (chunk == left) {
        break;
      }
      pa += (paddr_t)chunk;
      va += (vaddr_t)chunk;
      left -= chunk;
    }
  }
  return true;
}
#endif

#ifdef CONFIG_RV_AME
void paddr_read_matrix(paddr_t base, paddr_t stride,
                        int row, int column, int msew, bool transpose,
                        int mode, vaddr_t vbase, char m_name, int mreg_id) {
  __attribute__((unused)) int cross_page_load = (mode & CROSS_PAGE_LD_FLAG) != 0;
  mode &= ~CROSS_PAGE_LD_FLAG;

  if (!check_paddr(base, matrix_row_bytes(1, msew), MEM_TYPE_MATRIX_READ, MEM_TYPE_MATRIX_READ, mode, vbase)) {
    // TODO: do something here?
    return;
  }
#ifdef MATRIX_EXTRA_PHYS_CHECK
  if (!matrix_extra_phys_check(base, stride, row, column, msew, transpose,
                               mode, vbase, MEM_TYPE_MATRIX_READ)) {
    return;
  }
#endif
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
  if (likely(in_pmem(base))) {
    // Check in instruction order, before enqueueing a deferred REF AMU load.
    // Later stores/fences must not affect this load's visibility diagnosis.
    svstore_queue_check_matrix_addr_conflict(base, stride, row, column, msew,
                                           transpose, prev_s->pc, vbase);
  }
#endif
#ifndef CONFIG_SHARE
  if (likely(in_pmem(base))) {
    pmem_dispatch_matrix_read(base, stride, row, column, msew, transpose, m_name, mreg_id);
    return;
  }
  else {
    if (likely(is_in_mmio(base))) {
#ifdef CONFIG_ENABLE_CONFIG_MMIO_SPACE
      if (!mmio_is_real_device(base)) {
        raise_read_access_fault(MEM_TYPE_MATRIX_READ, vbase);
        return;
      }
#endif // CONFIG_ENABLE_CONFIG_MMIO_SPACE
      // TODO: MMIO matrix read
      assert(false);
      // return mmio_read(base, len);
      return;
    }
    else raise_read_access_fault(MEM_TYPE_MATRIX_READ, vbase);
    return;
  }
#else
  if (likely(in_pmem(base))) {
    pmem_dispatch_matrix_read(base, stride, row, column, msew, transpose, m_name, mreg_id);
    if (dynamic_config.debug_difftest) {
      fprintf(stderr, "[NEMU] paddr matrix read base:" FMT_PADDR ", stride:" FMT_PADDR "\n"
                      "       row:%d, column:%d, msew:%d, transpose:%d\n",
        base, stride, row, column, msew, transpose);
    }
    return;
  }
  else {
#ifdef CONFIG_HAS_FLASH
    if (likely(is_in_mmio(base))) {
#ifdef CONFIG_ENABLE_CONFIG_MMIO_SPACE
      if (!mmio_is_real_device(base)) {
        raise_read_access_fault(MEM_TYPE_MATRIX_READ, vbase);
        return;
      }
#endif // CONFIG_ENABLE_CONFIG_MMIO_SPACE
      // TODO: MMIO matrix read
      assert(false);
      // return mmio_read(base, len);
    }
#endif
    if (dynamic_config.ignore_illegal_mem_access) {
      return;
    }
    Logm("ERROR: invalid mem read from paddr " FMT_PADDR ", NEMU raise access exception\n", base);
    raise_read_access_fault(MEM_TYPE_MATRIX_READ, vbase);
  }
#endif // CONFIG_SHARE
}
#endif

#ifdef CONFIG_RV_MBMC
word_t bitmap_read(paddr_t addr, int type, int mode) {
  return pmem_read(addr, 1);
}
#endif

#ifdef CONFIG_STORE_LOG
static void pmem_restore_store_log_entry(store_log_t log) {
#ifdef CONFIG_RV_AME
  if (log.is_matrix) {
    const matrix_store_log_t *matrix = log.matrix;
    const size_t bytes = matrix->rows * matrix->row_bytes;
    if (matrix->rows == 1 || matrix->stride == matrix->row_bytes) {
      memcpy(guest_to_host(log.addr), matrix->data, bytes);
    } else {
      for (size_t r = 0; r < matrix->rows; ++r) {
        memcpy(guest_to_host(log.addr + (paddr_t)r * matrix->stride),
               matrix->data + r * matrix->row_bytes, matrix->row_bytes);
      }
    }
    return;
  }
#endif // CONFIG_RV_AME
  // Write RAM directly instead of pmem_write() so Replay rollback does not
  // push synthetic stores into store_commit_queue.
  host_write(guest_to_host(log.addr), 8, log.orig_data);
}

#ifdef CONFIG_LIGHTQS

extern uint64_t g_nr_guest_instr;

extern uint64_t stable_log_begin, spec_log_begin;

void pmem_record_store(paddr_t addr) {
  // align to 8 byte
  addr = (addr >> 3) << 3;
  uint64_t rdata = pmem_read(addr, 8);
  //assert(g_nr_guest_instr >= stable_log_begin);
  store_log_t log = {
    .inst_cnt = g_nr_guest_instr,
    .addr = addr,
    .orig_data = rdata
  };
  store_log_stack_push(log);
  if (g_nr_guest_instr >= spec_log_begin) {
    spec_store_log_stack_push(log);
  }
}



void pmem_record_restore(uint64_t restore_inst_cnt) {
  if (spec_log_begin <= restore_inst_cnt) {
    // use speculative rather than old stable
    spec_store_log_stack_copy();
  }
  while(!store_log_stack_empty()) {
    store_log_t log = store_log_stack_top();
    if (log.inst_cnt > restore_inst_cnt) {
      pmem_restore_store_log_entry(log);
      store_log_stack_pop();
    } else {
      break;
    }
  }
}
#else
void pmem_record_store(paddr_t addr) {
  if (dynamic_config.enable_store_log) {
    addr &= ~0x7ull;
    // The first logged write marks the digest origin of this replay interval.
    IFDEF(CONFIG_STORE_LOG_HASH, if (store_log_stack_empty()) store_log_hash_checkpoint());
    store_log_t rollback = {
      .addr = addr,
      .orig_data = pmem_read(addr, 8)
    };
    store_log_stack_push(rollback);
  }
}

void pmem_record_restore() {
  if (store_log_stack_empty()) return;
  while(!store_log_stack_empty()) {
    store_log_t log = store_log_stack_top();
    pmem_restore_store_log_entry(log);
    store_log_stack_pop();
  }
  IFDEF(CONFIG_STORE_LOG_HASH, store_log_hash_restore());
}
#endif // CONFIG_LIGHTQS


void pmem_record_reset() {
  store_log_stack_reset();
}

#endif // CONFIG_STORE_LOG

#ifdef CONFIG_RV_AME
void pmem_read_matrix(paddr_t base, paddr_t stride,
                      int row, int column, int msew, bool transpose,
                      char m_name, int mreg_id) {
  ame_transfer_matrix(guest_to_host(base), stride, row, column, msew, transpose, false, m_name, mreg_id);
}

#ifdef CONFIG_STORE_LOG
static void pmem_record_matrix_store(paddr_t base, paddr_t stride,
                                     int row, int column, int msew, bool transpose) {
#ifndef CONFIG_LIGHTQS
  if (!dynamic_config.enable_store_log) {
    return;
  }
#endif // CONFIG_LIGHTQS
  if (row <= 0 || column <= 0) {
    return;
  }

  const size_t rows = transpose ? column : row;
  const size_t columns = transpose ? row : column;
  const size_t row_bytes = matrix_row_bytes(columns, msew);
  const size_t bytes = rows * row_bytes;
  matrix_store_log_t *matrix = malloc(sizeof(*matrix) + bytes);
  assert(matrix != NULL);
  matrix->ref_count = 0;
  matrix->stride = stride;
  matrix->rows = rows;
  matrix->row_bytes = row_bytes;

  if (rows == 1 || stride == row_bytes) {
    memcpy(matrix->data, guest_to_host(base), bytes);
  } else {
    for (size_t r = 0; r < rows; ++r) {
      memcpy(matrix->data + r * row_bytes,
             guest_to_host(base + (paddr_t)r * stride), row_bytes);
    }
  }

  store_log_t log = {
#ifdef CONFIG_LIGHTQS
    .inst_cnt = g_nr_guest_instr,
#endif // CONFIG_LIGHTQS
    .addr = base,
    .is_matrix = true,
    .matrix = matrix
  };
  store_log_stack_push(log);
#ifdef CONFIG_LIGHTQS
  if (g_nr_guest_instr >= spec_log_begin) {
    spec_store_log_stack_push(log);
  }
#endif // CONFIG_LIGHTQS
}
#endif // CONFIG_STORE_LOG

void pmem_write_matrix(paddr_t base, paddr_t stride,
                       int row, int column, int msew, bool transpose,
                       char m_name, int mreg_id) {
#ifdef CMO_WRITE_WATCH
  if (unlikely(cmo_write_watch_filter != 0) && row > 0 && column > 0) {
    const size_t rows = transpose ? column : row;
    const size_t columns = transpose ? row : column;
    const size_t row_bytes = matrix_row_bytes(columns, msew);
    for (size_t r = 0; r < rows; ++r) {
      cmo_write_watch_record(base + (paddr_t)r * stride, row_bytes);
    }
  }
#endif
#ifdef CONFIG_STORE_LOG
  pmem_record_matrix_store(base, stride, row, column, msew, transpose);
#endif // CONFIG_STORE_LOG
  ame_transfer_matrix(guest_to_host(base), stride, row, column, msew, transpose, true, m_name, mreg_id);
}
#endif // CONFIG_RV_AME

#if defined(CONFIG_STORE_LOG) || defined(CONFIG_STORE_LOG_HASH)
void pmem_record_store_effect(paddr_t addr, int len, word_t data) {
#ifdef CONFIG_LIGHTQS
  pmem_record_store(addr);
#else
  bool rollback_enabled = MUXDEF(CONFIG_STORE_LOG, dynamic_config.enable_store_log, false);
  bool hash_enabled = MUXDEF(CONFIG_STORE_LOG_HASH, store_log_hash_enabled(), false);
  if (!rollback_enabled && !hash_enabled) return;

  store_record_t records[2];
  unsigned count = store_record_split(addr, data, len, records);
  for (unsigned i = 0; i < count; ++i) {
    IFDEF(CONFIG_STORE_LOG, if (rollback_enabled) pmem_record_store(records[i].addr));
    IFDEF(CONFIG_STORE_LOG_HASH, store_log_hash_update(records[i].addr, records[i].data, records[i].mask));
  }
#endif
}
#endif

void paddr_write(paddr_t addr, int len, word_t data, int mode, vaddr_t vaddr) {
  IFDEF(CONFIG_SHARE, hardware_error_check(vaddr);)

  int cross_page_store = (mode & CROSS_PAGE_ST_FLAG) != 0;
  // get mode's original value
  mode = mode & ~CROSS_PAGE_ST_FLAG;
  if (cpu.pbmt != 0) {
    isa_mmio_misalign_data_addr_check(addr, vaddr, len, MEM_TYPE_WRITE, cross_page_store);
  }

  IFDEF(CONFIG_RV_CFI, zicfiss_check_shadow_stack_paddr(addr, vaddr));
  if (!check_paddr(addr, len, MEM_TYPE_WRITE, MEM_TYPE_WRITE, mode, vaddr)) {
    return;
  }

  if (likely(in_pmem(addr))) {
#ifdef CMO_WRITE_WATCH
    cmo_write_watch_maybe_record(addr, len);
#endif
#ifdef CONFIG_SHARE
#if defined(CONFIG_STORE_LOG) || defined(CONFIG_STORE_LOG_HASH)
    pmem_record_store_effect(addr, len, data);
#endif
    ref_log_cpu("paddr write addr:" FMT_PADDR ", data:%016lx, len:%d, mode:%d",
        addr, data, len, mode);
#endif // CONFIG_SHARE
    pmem_write(addr, len, data, cross_page_store);
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
    svstore_queue_emplace(addr, len, prev_s->pc, vaddr);
#endif
    return;
  }
  else {
    if (likely(is_in_mmio(addr))) {
      // check if the address is misaligned
      if (cpu.isVldst) {
        raise_access_fault(EX_SAF, vaddr);
        return;
      }

      isa_mmio_misalign_data_addr_check(addr, vaddr, len, MEM_TYPE_WRITE, cross_page_store);
#ifdef CONFIG_ENABLE_CONFIG_MMIO_SPACE
      if (!mmio_is_real_device(addr)) {
        raise_access_fault(EX_SAF, vaddr);
        return;
      }
#endif // CONFIG_ENABLE_CONFIG_MMIO_SPACE
      mmio_write(addr, len, data);
    }
    else {
#ifdef CONFIG_SHARE
      if(dynamic_config.ignore_illegal_mem_access)
        return;
#endif // CONFIG_SHARE
      printf("ERROR: invalid mem write to paddr " FMT_PADDR ", NEMU raise access exception\n", addr);
      raise_access_fault(EX_SAF, vaddr);
      return;
    }
  }
}

#ifdef CONFIG_RV_AME
void paddr_write_matrix(paddr_t base, paddr_t stride,
                        int row, int column, int msew, bool transpose,
                        int mode, vaddr_t vbase, char m_name, int mreg_id) {
  // TODO: more check on matrix_paddr
  if (!check_paddr(base, matrix_row_bytes(1, msew), MEM_TYPE_MATRIX_WRITE, MEM_TYPE_MATRIX_WRITE, mode, vbase)) {
    return;
  }
#ifdef MATRIX_EXTRA_PHYS_CHECK
  if (!matrix_extra_phys_check(base, stride, row, column, msew, transpose,
                               mode, vbase, MEM_TYPE_MATRIX_WRITE)) {
    return;
  }
#endif
#ifndef CONFIG_SHARE
  // Assert the whole matrix is either in pmem or mmio
  // TODO: Consider the case where the matrix is split between pmem and mmio
  if (likely(in_pmem(base))) {
    pmem_dispatch_matrix_write(base, stride, row, column, msew, transpose, m_name, mreg_id);
  } else {
    if (likely(is_in_mmio(base))) {
#ifdef CONFIG_ENABLE_CONFIG_MMIO_SPACE
      if (!mmio_is_real_device(base)) {
        raise_access_fault(EX_SAF, vbase);
        return;
      }
#endif // CONFIG_ENABLE_CONFIG_MMIO_SPACE
      // TODO: MMIO matrix write
      assert(false);
      // mmio_write(addr, len, data);
    } else {
      raise_access_fault(EX_SAF, vbase);
    }
  }
#else // !CONFIG_SHARE
  if (likely(in_pmem(base))) {
    if(dynamic_config.debug_difftest) {
      fprintf(stderr, "[NEMU] paddr matrix write base:" FMT_PADDR ", stride:" FMT_PADDR "\n"
                      "       row:%d, column:%d, msew:%d, transpose:%d\n",
        base, stride, row, column, msew, transpose);
    }
    return pmem_dispatch_matrix_write(base, stride, row, column, msew, transpose, m_name, mreg_id);
  } else {
    if (likely(is_in_mmio(base))) {
#ifdef CONFIG_ENABLE_CONFIG_MMIO_SPACE
      if (!mmio_is_real_device(base)) {
        raise_access_fault(EX_SAF, vbase);
        return;
      }
#endif // CONFIG_ENABLE_CONFIG_MMIO_SPACE
      // TODO: MMIO matrix write
      assert(false);
      // mmio_write(addr, len, data);
    } else {
      if(dynamic_config.ignore_illegal_mem_access)
        return;
      printf("ERROR: invalid mem matrix write to paddr " FMT_PADDR ", NEMU raise access exception\n", base);
      raise_access_fault(EX_SAF, vbase);
      return;
    }
  }
#endif // CONFIG_SHARE
}
#endif // CONFIG_RV_AME

#ifdef CONFIG_MEMORY_REGION_ANALYSIS
bool mem_addr_use[PROGRAM_ANALYSIS_PAGES];
char *memory_region_record_file = NULL;
uint64_t get_byte_alignment(uint64_t addr) {
  addr = (addr - CONFIG_MBASE) >> ALIGNMENT_SIZE;
  return addr;
}

void analysis_memory_commit(uint64_t addr) {
  uint64_t alignment_addr = get_byte_alignment(addr);
  Assert(alignment_addr < PROGRAM_ANALYSIS_PAGES,
      "alignment set memory size is addr %lx %lx", addr, alignment_addr);
  mem_addr_use[alignment_addr] = true;
}

void analysis_use_addr_display() {
  bool display_file = false;
  if (memory_region_record_file != NULL) {
    display_file = true;
  }

  if (display_file == true) {
    FILE* fp = fopen(memory_region_record_file,"wr");
    for (int i = 0; i < PROGRAM_ANALYSIS_PAGES; i++) {
      if (mem_addr_use[i]) {
        char result[32];
        if (display_file) {
          sprintf(result, "%d\n", i);
          fputs(result,fp);
        }
      }
    }
    fclose(fp);
  } else {
    for (int i = 0; i < PROGRAM_ANALYSIS_PAGES; i++) {
      if (mem_addr_use[i]) {
        uint64_t uaddr = i << ALIGNMENT_SIZE;
        Log("use memory page%4d %lx - %lx", i, uaddr , uaddr + (1 << ALIGNMENT_SIZE) - 1);
      }
    }
  }

}

bool analysis_memory_isuse(uint64_t page) {
  assert(page < PROGRAM_ANALYSIS_PAGES);
  return mem_addr_use[page];
}
#endif

#ifdef CONFIG_DIFFTEST_STORE_COMMIT

void store_commit_queue_push(uint64_t addr, uint64_t data, int len,
                             int cross_page_store) {
  if (ref_is_fast()) return;

#ifndef CONFIG_DIFFTEST_STORE_COMMIT_AMO
  if (cpu.amo) {
    return;
  }
#endif // CONFIG_DIFFTEST_STORE_COMMIT_AMO

  Logm("push store addr = " FMT_PADDR ", data = " FMT_WORD ", len = %d", addr,
       data, len);

  // check if len is 1, 2, 4, 8 or cross page store or isVecUnitStore
  // maybe isVecUnitStore check is useless there
  Assert(len > 0 && len <= 8 &&
             (IS_POW_OF_2(len) || cross_page_store || cpu.isVecUnitStore),
         "Invalid len %d", len);

  store_record_t records[2];
  unsigned count = store_record_split(addr, data, len, records);
  for (unsigned i = 0; i < count; ++i) {
    store_commit_t commit = {
      .addr = records[i].addr,
      .data = records[i].data,
      .mask = records[i].mask,
      .pc = prev_s->pc
    };
    store_queue_push(commit);
  }
}

store_commit_t store_commit_queue_pop(int *flag) {
  *flag = 1;
  store_commit_t result = {.addr=0, .data=0, .mask=0};
  if (store_queue_empty()) {
    *flag = 0;
    return result;
  }
  result = store_queue_front();
  store_queue_pop();
  return result;
}

void matrix_store_commit_queue_push(uint64_t base, uint64_t stride,
                                    uint32_t row, uint32_t column, uint32_t msew,
                                    bool transpose) {
#ifdef CONFIG_RV_AME
#ifndef CONFIG_DIFFTEST_STORE_COMMIT_AMO
  // TODO: What's this?
  if (cpu.amo) {
    return;
  }
#endif // CONFIG_DIFFTEST_STORE_COMMIT_AMO
  Logm("push matrix store base = " FMT_PADDR ", stride = " FMT_PADDR ",\n"
       "  row = " "0x%08x" ", column = " "0x%08x" ", msew = " "0x%08x" ", transpose = %d",
    base, stride, row, column, msew, transpose);
  matrix_store_commit_t store_commit;
  store_commit.base = base;
  store_commit.stride = stride;
  store_commit.row = row;
  store_commit.column = column;
  store_commit.msew = msew;
  store_commit.transpose = transpose;
  store_commit.pc = prev_s->pc;
  matrix_store_queue_push(store_commit);
#endif // CONFIG_RV_AME
}

store_commit_t store_commit_data;
#ifdef CONFIG_RV_AME
matrix_store_commit_t matrix_store_commit_data;
#endif // CONFIG_RV_AME

int check_store_commit(uint64_t *addr, uint64_t *data, uint8_t *mask) {
  int result = 0;
  if (store_queue_overflow()) {
    printf("NEMU store commit queue overflow.\n");
    return 1;
  }
  if (store_queue_empty()) {
    printf("NEMU does not commit any store instruction.\n");
    result = 1;
  }
  else {
    store_commit_data = store_queue_front();
    store_queue_pop();
    if (*addr != store_commit_data.addr || *data != store_commit_data.data || *mask != store_commit_data.mask) {
      *addr = store_commit_data.addr;
      *data = store_commit_data.data;
      *mask = store_commit_data.mask;
      result = 1;
    }
  }
  return result;
}

store_commit_t get_store_commit_info() {
  return store_commit_data;
}

#ifdef CONFIG_RV_AME
matrix_store_commit_t get_matrix_store_commit_info() {
  return matrix_store_commit_data;
}
#endif // CONFIG_RV_AME

#ifdef CONFIG_RV_AME
int check_matrix_store_commit(uint64_t *base, uint64_t *stride,
                              uint32_t *row, uint32_t *column, uint32_t *msew,
                              bool *transpose) {
  int result = 0;
  if (matrix_store_queue_empty()) {
    printf("NEMU does not commit any matrix store instruction.\n");
    result = 1;
  } else {
    matrix_store_commit_data = matrix_store_queue_front();
    matrix_store_queue_pop();
    if (*base      != matrix_store_commit_data.base ||
        *stride    != matrix_store_commit_data.stride ||
        *transpose != matrix_store_commit_data.transpose ||
        *row       != matrix_store_commit_data.row ||
        *column    != matrix_store_commit_data.column ||
        *msew     != matrix_store_commit_data.msew) {
      // replace them with NEMU's data
      *base      = matrix_store_commit_data.base;
      *stride    = matrix_store_commit_data.stride;
      *transpose = matrix_store_commit_data.transpose;
      *row       = matrix_store_commit_data.row;
      *column    = matrix_store_commit_data.column;
      *msew     = matrix_store_commit_data.msew;

      result = 1;
    }
  }
  return result;
}
#endif // CONFIG_RV_AME

#endif

char *mem_dump_file = NULL;

void dump_pmem() {
  if (mem_dump_file == NULL) {
    printf("No memory dump file is specified, memory dump skipped.\n");
    return ;
  }
  FILE *fp = fopen(mem_dump_file, "wb");
  if (fp == NULL) {
    printf("Cannot open file %s, memory dump skipped.\n", mem_dump_file);
  }
  fwrite(pmem, sizeof(char), MEMORY_SIZE, fp);
}
