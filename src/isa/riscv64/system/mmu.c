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

#include <isa.h>
#include <memory/vaddr.h>
#include <memory/paddr.h>
#include <memory/host.h>
#include <memory/host-tlb.h>
#include <cpu/cpu.h>
#include "../local-include/csr.h"
#include "../local-include/intr.h"
#include "../local-include/rtl.h"
#include "isa-def.h"

typedef union PageTableEntry {
  struct {
    uint32_t v   : 1;
    uint32_t r   : 1;
    uint32_t w   : 1;
    uint32_t x   : 1;
    uint32_t u   : 1;
    uint32_t g   : 1;
    uint32_t a   : 1;
    uint32_t d   : 1;
    uint32_t rsw : 2;
    uint64_t ppn :44;
    uint32_t pad : 7;
    uint32_t pbmt: 2;
    uint32_t n   : 1;
  };
  uint64_t val;
} PTE;

#if defined(CONFIG_MULTICORE_DIFF) || defined(CONFIG_SHARE)
static inline int ptw_access_fault_cause(int trap_type) {
  // Page-table reads report the fault class of the original instruction.
  if (trap_type == MEM_TYPE_IFETCH) return EX_IAF;
  if (trap_type == MEM_TYPE_WRITE || trap_type == MEM_TYPE_MATRIX_WRITE || cpu.amo ||
      MUXDEF(CONFIG_RV_CFI, cpu.shadow_stack_access, false)) return EX_SAF;
  return EX_LAF;
}
#endif

#ifdef CONFIG_RV_CFI
static inline bool zicfiss_is_ss_pte(const PTE *pte) {
  return pte->v && !pte->r && pte->w && !pte->x;
}

/* The SS PTE encoding is controlled by the stage that owns the page table.
 * senvcfg.SSE controls the instruction, not whether the encoding is valid. */
static inline bool zicfiss_ss_pte_enabled(bool virtual_mode) {
#ifdef CONFIG_RVH
  return menvcfg->sse && (virtual_mode ? henvcfg->sse : true);
#else
  (void)virtual_mode;
  return menvcfg->sse;
#endif
}

static inline bool zicfiss_is_active_ss_pte(const PTE *pte, bool virtual_mode) {
  return zicfiss_is_ss_pte(pte) && zicfiss_ss_pte_enabled(virtual_mode);
}

#ifdef CONFIG_RV_CFI_DEBUG
static void cfi_log_ss_page_fault(vaddr_t addr, bool ifetch) {
  extern Decode *prev_s;
  if (!prev_s) return;
  if (ifetch) {
    log_write("[CFI] fault pc=" FMT_WORD " instr=unavailable mode=%s cause=%u tval=" FMT_WORD
        " (instruction fetch from shadow stack page)\n",
        prev_s->pc, isa_get_privilege_mode_str(), EX_IAF, addr);
  } else {
    CFI_LOG(prev_s, "fault", "cause=%u tval=" FMT_WORD " (denied access to shadow stack page)", EX_SAF, addr);
  }
}
#endif

static inline void zicfiss_raise_access_fault(vaddr_t vaddr) {
  cpu.trapInfo.tval = vaddr;
  cpu.amo = false;
  longjmp_exception(EX_SAF);
}
#endif

#define PGSHFT 12
#ifdef CONFIG_RV_MBMC
#define BMSHFT 32
#endif
#define PGMASK ((1ull << PGSHFT) - 1)
#define PGBASE(pn) ((uint64_t) pn << PGSHFT)
#ifdef CONFIG_RV_MBMC
#define BMBASE(bma) (bma << BMSHFT)
#define GET_BIT(bm_base, ppn) (((bm_base[(ppn) / 8] >> ((ppn) % 8)) & 1))
static int pt_level = 0;
#endif

// Sv39 & Sv48 page walk
#define PTE_SIZE 8
#define VPNMASK 0x1ff
#define GPVPNMASK 0x7ff
#define SVNAPOTMASK 0b1111 // only suppoprt 64 KiB contiguous region
#define SVNAPOTSHFT ((PGSHFT) + 4)
static inline uintptr_t VPNiSHFT(int i) {
  return (PGSHFT) + 9 * i;
}
static inline uintptr_t VPNi(vaddr_t va, int i) {
  return (va >> VPNiSHFT(i)) & VPNMASK;
}
#ifdef CONFIG_RVH
static inline uintptr_t GVPNi(vaddr_t va, int i, int max_level) {
  return (i == max_level - 1)?  (va >> VPNiSHFT(i)) & GPVPNMASK : (va >> VPNiSHFT(i)) & VPNMASK;
}
bool hlvx = 0;
bool hld_st = 0;
#endif

// According to Smrnmi Extension:
// When NMIE=0, the hart behaves as though mstatus.MPRV were clear,
// regardless of the current setting of mstatus.MPRV.
static inline uint64_t get_mprv() {
  #ifdef CONFIG_RV_SMRNMI
    return mstatus->mprv & mnstatus->nmie;
  #else // CONFIG_RV_SMRNMI
    return mstatus->mprv;
  #endif // CONFIG_RV_SMRNMI
}

#define PERM_CACHE_SIZE 256
#define PMP_CACHE_PAGE_SHIFT CONFIG_PMP_GRANULARITY
#define PMA_CACHE_PAGE_SHIFT CONFIG_PMA_GRANULARITY

#if defined(CONFIG_RV_PMP_CHECK) || defined(CONFIG_RV_PMA_CHECK)
typedef struct {
  word_t page_tag;
  uint64_t generation;
  uint8_t valid_mask;
  uint8_t allow_mask;
  uint8_t mode;
} permission_cache_entry_t;

static inline uint8_t permission_type_bit(int type) {
  switch (type) {
    case MEM_TYPE_READ:
    case MEM_TYPE_WRITE_READ:
    case MEM_TYPE_MATRIX_READ:
      return 1 << 0;
    case MEM_TYPE_WRITE:
    case MEM_TYPE_MATRIX_WRITE:
      return 1 << 1;
    case MEM_TYPE_IFETCH:
      return 1 << 2;
    case MEM_TYPE_IFETCH_READ:
      return 1 << 3;
    case MEM_TYPE_READ_EXEC:
      return 1 << 4;
    case MEM_TYPE_READ_ATOMIC:
      return 1 << 5;
    default:
      return 0;
  }
}

static inline bool access_within_granularity(word_t addr, int len, int shift) {
  word_t mask = ((word_t)1 << shift) - 1;
  return (addr & mask) + (word_t)len <= ((word_t)1 << shift);
}
#endif

#ifdef CONFIG_RV_PMP_CHECK
static permission_cache_entry_t pmp_perm_cache[PERM_CACHE_SIZE];
static inline permission_cache_entry_t *select_pmp_perm_cache(word_t page_tag, uint8_t mode) {
  return &pmp_perm_cache[(page_tag ^ mode) & (PERM_CACHE_SIZE - 1)];
}
static uint64_t pmp_perm_generation = 1;
#endif

#ifdef CONFIG_RV_PMA_CHECK
static permission_cache_entry_t pma_perm_cache[PERM_CACHE_SIZE];
static inline permission_cache_entry_t *select_pma_perm_cache(word_t page_tag) {
  return &pma_perm_cache[page_tag & (PERM_CACHE_SIZE - 1)];
}
static uint64_t pma_perm_generation = 1;
#endif

typedef struct {
  word_t lower;
  word_t tor;
  word_t mask;
  uint8_t cfg;
  bool active;
  bool is_tor;
} protection_entry_cache_t;

#ifdef CONFIG_RV_PMP_CHECK
#if CONFIG_RV_PMP_ACTIVE_NUM > 0
static protection_entry_cache_t pmp_entry_cache[CONFIG_RV_PMP_ACTIVE_NUM];
#else
static protection_entry_cache_t pmp_entry_cache[1];
#endif

void mmu_refresh_pmp_cache(void) {
#if CONFIG_RV_PMP_ACTIVE_NUM > 0
  word_t base = 0;
  word_t tor_mask = pmp_tor_mask();
  for (int i = 0; i < CONFIG_RV_PMP_ACTIVE_NUM; i++) {
    word_t pmpaddr = pmpaddr_from_index(i);
    uint8_t cfg = pmpcfg_from_index(i);
    bool is_tor = (cfg & PMP_A) == PMP_TOR;
    bool is_na4 = (cfg & PMP_A) == PMP_NA4;
    word_t tor = (pmpaddr & tor_mask) << PMP_SHIFT;
    word_t mask = (pmpaddr << 1) | (!is_na4) | ~tor_mask;
    mask = ~(mask & ~(mask + 1)) << PMP_SHIFT;
    pmp_entry_cache[i] = (protection_entry_cache_t) {
      .lower = base,
      .tor = tor,
      .mask = mask,
      .cfg = cfg,
      .active = (cfg & PMP_A) != 0,
      .is_tor = is_tor,
    };
    base = tor;
  }
#endif
  if (unlikely(++pmp_perm_generation == 0)) {
    memset(pmp_perm_cache, 0, sizeof(pmp_perm_cache));
    pmp_perm_generation = 1;
  }
}
#else
void mmu_refresh_pmp_cache(void) {
}
#endif

#ifdef CONFIG_RV_PMA_CHECK
#if CONFIG_RV_PMA_ACTIVE_NUM > 0
static protection_entry_cache_t pma_entry_cache[CONFIG_RV_PMA_ACTIVE_NUM];
#else
static protection_entry_cache_t pma_entry_cache[1];
#endif

void mmu_refresh_pma_cache(void) {
#if CONFIG_RV_PMA_ACTIVE_NUM > 0
  word_t base = 0;
  word_t tor_mask = pma_tor_mask();
  for (int i = 0; i < CONFIG_RV_PMA_ACTIVE_NUM; i++) {
    word_t pmaaddr = pmaaddr_from_index(i);
    uint8_t cfg = pmacfg_from_index(i);
    bool is_tor = (cfg & PMA_A) == PMA_TOR;
    bool is_na4 = (cfg & PMA_A) == PMA_NA4;
    word_t tor = (pmaaddr & tor_mask) << PMA_SHIFT;
    word_t mask = (pmaaddr << 1) | (!is_na4) | ~tor_mask;
    mask = ~(mask & ~(mask + 1)) << PMA_SHIFT;
    pma_entry_cache[i] = (protection_entry_cache_t) {
      .lower = base,
      .tor = tor,
      .mask = mask,
      .cfg = cfg,
      .active = (cfg & PMA_A) != 0,
      .is_tor = is_tor,
    };
    base = tor;
  }
#endif
  if (unlikely(++pma_perm_generation == 0)) {
    memset(pma_perm_cache, 0, sizeof(pma_perm_cache));
    pma_perm_generation = 1;
  }
}
#else
void mmu_refresh_pma_cache(void) {
}
#endif

static bool data_effective_address_identity_fast = false;

static inline void update_effective_address_state(void) {
#ifdef CONFIG_RVH
  data_effective_address_identity_fast =
    !hld_st && !get_mprv() && !cpu.v &&
    ((cpu.mode == MODE_U && senvcfg->pmm == 0) ||
     (cpu.mode == MODE_S && (mstatus->mxr || menvcfg->pmm == 0)) ||
     (cpu.mode == MODE_M && mseccfg->pmm == 0));
#else
  data_effective_address_identity_fast =
    !get_mprv() && cpu.mode == MODE_U && senvcfg->pmm == 0;
#endif
}

#ifdef CONFIG_RVH
static inline bool check_permission(PTE *pte, bool ok, vaddr_t vaddr, int type, int virt, int mode) {
bool ifetch = (type == MEM_TYPE_IFETCH);
#else
static inline bool check_permission(PTE *pte, bool ok, vaddr_t vaddr, int type) {
  bool ifetch = (type == MEM_TYPE_IFETCH);
  uint32_t mode = (get_mprv() && !ifetch ? mstatus->mpp : cpu.mode);
#endif
  assert(mode == MODE_U || mode == MODE_S);
#ifdef CONFIG_RV_CFI
  bool ss_page = zicfiss_is_active_ss_pte(pte,
      MUXDEF(CONFIG_RVH, virt, false));
#endif
  ok = ok && pte->v;
  ok = ok && !(mode == MODE_U && !pte->u);
  ok = ok && (!pte->n || (pte->ppn & SVNAPOTMASK) == 0b1000);
#ifdef CONFIG_RVH
  ok = ok && !(pte->u && ((mode == MODE_S) && (!(virt? vsstatus->sum: mstatus->sum) || ifetch)));
  Logtr("ok: %i, mode == U: %i, pte->u: %i, ppn: %lx, virt: %d", ok, mode == MODE_U, pte->u, (uint64_t)pte->ppn << 12, virt);
#else
  ok = ok && !(pte->u && ((mode == MODE_S) && (!mstatus->sum || ifetch)));
  Logtr("ok: %i, mode: %s, pte->u: %i, a: %i d: %i, ppn: %lx ", ok,
        mode == MODE_U ? "U" : MODE_S ? "S" : MODE_M ? "M" : "NOTYPE",
        pte->u, pte->a, pte->d, (uint64_t)pte->ppn << 12);
#endif
#ifdef CONFIG_RV_CFI
  if (ok && ss_page && cpu.cbo_access) {
    IFDEF(CONFIG_RV_CFI_DEBUG, cfi_log_ss_page_fault(vaddr, false));
    zicfiss_raise_access_fault(vaddr);
    return false;
  }
#endif
  if (ifetch) {
    Logtr("Translate for instr reading");
#ifdef CONFIG_RV_CFI
    if (ss_page) {
      IFDEF(CONFIG_RV_CFI_DEBUG, cfi_log_ss_page_fault(vaddr, true));
      cpu.trapInfo.tval = vaddr;
      longjmp_exception(EX_IAF);
      return false;
    }
#endif
#ifdef CONFIG_SHARE
//  update a/d by exception
    bool update_ad = !pte->a;
    if (update_ad && ok && pte->x)
      Logtr("raise exception to update ad for ifecth");
#else
    bool update_ad = false;
#endif
    if (!(ok && pte->x && !pte->pad) || update_ad) {
      assert(!cpu.amo);
      cpu.trapInfo.tval = vaddr;
      longjmp_exception(EX_IPF);
      return false;
    }
  } else if (type == MEM_TYPE_READ || type == MEM_TYPE_MATRIX_READ) {
    Logtr("Translate for memory reading");
#ifdef CONFIG_RV_CFI
    if (cpu.shadow_stack_access && ok && !ss_page) {
      bool readonly = pte->r && !pte->w && !pte->x;
      cpu.trapInfo.tval = vaddr;
      cpu.amo = false;
      longjmp_exception(readonly ? EX_SPF : EX_SAF);
      return false;
    }
#endif
#ifdef CONFIG_RVH
  bool can_load;
  if(hlvx)
    can_load = pte->x;
  else
    can_load = pte->r || ((mstatus->mxr || (vsstatus->mxr && virt)) && pte->x);
#else
  bool can_load = pte->r || (mstatus->mxr && pte->x);
#endif
#ifdef CONFIG_RV_CFI
    can_load = can_load || ss_page;
#endif
#ifdef CONFIG_SHARE
    bool update_ad = !pte->a;
    if (update_ad && ok && can_load)
      Logtr("raise exception to update ad for load");
#else
    bool update_ad = false;
#endif
    if (!(ok && can_load && !pte->pad) || update_ad) {
      if (cpu.amo) Logtr("redirect to AMO page fault exception at pc = " FMT_WORD, cpu.pc);
      int ex = (cpu.amo ? EX_SPF : EX_LPF);
      cpu.trapInfo.tval = vaddr;
      cpu.amo = false;
      Logtr("Memory read translation exception!");
      longjmp_exception(ex);
      return false;
    }
  } else { // MEM_TYPE_WRITE
#ifdef CONFIG_RV_CFI
    if (ok && ss_page && !cpu.shadow_stack_access) {
      IFDEF(CONFIG_RV_CFI_DEBUG, cfi_log_ss_page_fault(vaddr, false));
      zicfiss_raise_access_fault(vaddr);
      return false;
    }
    if (cpu.shadow_stack_access && ok && !ss_page) {
      bool readonly = pte->r && !pte->w && !pte->x;
      cpu.trapInfo.tval = vaddr;
      cpu.amo = false;
      longjmp_exception(readonly ? EX_SPF : EX_SAF);
      return false;
    }
#endif
#ifdef CONFIG_SHARE
    bool update_ad = !pte->a || !pte->d;
   if (update_ad && ok && pte->w) Logtr("raise exception to update ad for store");
#else
    bool update_ad = false;
#endif
    Logtr("Translate for memory writing v: %d w: %d", pte->v, pte->w);
    if (!(ok && pte->w && !pte->pad) || update_ad) {
      cpu.trapInfo.tval = vaddr;
      cpu.amo = false;
      longjmp_exception(EX_SPF);
      return false;
    }
  }
  return true;
}

#ifndef CONFIG_RVH
inline vaddr_t get_effective_address(vaddr_t vaddr, int type) {
  return vaddr;
}
#endif

#ifdef CONFIG_RVH
bool has_two_stage_translation(){
  return hld_st || (get_mprv() && mstatus->mpv) || cpu.v;
}

void raise_guest_excep(paddr_t gpaddr, vaddr_t vaddr, int type, bool is_support_vs) {
  // printf("gpaddr: " FMT_PADDR ", vaddr: " FMT_WORD "\n", gpaddr, vaddr);
#ifdef FORCE_RAISE_PF
  if (
    cpu.guided_exec && cpu.execution_guide.force_raise_exception &&
    (cpu.execution_guide.exception_num == EX_IPF ||
    cpu.execution_guide.exception_num == EX_LPF ||
    cpu.execution_guide.exception_num == EX_SPF)
  ) {
    force_raise_pf(vaddr, type);
  }
#endif // FORCE_RAISE_PF
  uint64_t tinst = 0;
  tinst |= is_support_vs ? 0x3000 : 0;
  int ex = EX_LGPF;
  if (type == MEM_TYPE_IFETCH) {
    ex = EX_IGPF;
  } else if (type == MEM_TYPE_WRITE || type == MEM_TYPE_MATRIX_WRITE || cpu.amo) {
    ex = EX_SGPF;
  } else {
    ex = EX_LGPF;
  }
  cpu.trapInfo.tval  = vaddr;
  cpu.trapInfo.tval2 = gpaddr >> 2;
  cpu.trapInfo.tinst = tinst;
  longjmp_exception(ex);
}

inline vaddr_t get_effective_address(vaddr_t vaddr, int type) {
  if (type == MEM_TYPE_IFETCH || hlvx) {
    return vaddr;
  }

  if (likely(!hld_st && data_effective_address_identity_fast)) {
    return vaddr;
  }

  bool virt = cpu.v;
  int mode = cpu.mode;
  int pmm = 0;
  int masked_width = 0;

  if (hld_st) {
    mode = hstatus->spvp;
    virt = true;
  } else if (get_mprv()) {
    // MPRV makes data accesses use MPP; checking the current mode here would
    // suppress precisely the M-mode accesses for which MPRV is intended.
    mode = mstatus->mpp;
    virt = mstatus->mpv;
  }


  bool mxr_effective = mstatus->mxr;
#ifdef CONFIG_RVH
  if (virt) {
    mxr_effective = (vsstatus->mxr || mstatus->mxr);
  }
#endif

  if (mode == MODE_M) {
    pmm = mseccfg->pmm;
  } else if (mxr_effective) {
    /* MXR/VMXR handling: if MXR (or VS.MXR in virt) is set, disable PMM */
    pmm = 0;
  } else if (!virt && mode == MODE_S) {
    pmm = menvcfg->pmm;
  } else if (virt && mode == MODE_S) {
    pmm = henvcfg->pmm;
  } else if (hld_st && cpu.mode == MODE_U) {
    pmm = hstatus->hupmm;
  } else if (mode == MODE_U) {
    pmm = senvcfg->pmm;
  } else {
    assert(0);
  }

  switch (pmm) {
    case 2:
      masked_width = 7;
      break;
    case 3:
      masked_width = 16;
      break;
  }

  bool isBare = mode == MODE_M;
  bool isPaddr = !virt && satp->mode == SATP_MODE_BARE;
  bool isGpaddr = virt && vsatp->mode == SATP_MODE_BARE;

  if (isBare || isPaddr || isGpaddr) {
    return ((uint64_t)vaddr << masked_width) >> masked_width;
  } else {
    return ((int64_t)vaddr << masked_width) >> masked_width;
  }
}

paddr_t gpa_stage(paddr_t gpaddr, vaddr_t vaddr, int type, int trap_type, bool ishlvx, bool is_support_vs){
  Logtr("gpa_stage gpaddr: " FMT_PADDR ", vaddr: " FMT_WORD ", type: %d", gpaddr, vaddr, type);
  int max_level = 0;
  #ifdef CONFIG_RV_MBMC
  pt_level = 0;
  #endif
  if (hgatp->mode == HGATP_MODE_BARE) {
    cpu.pbmt = 0;
    return gpaddr;
  } else if (hgatp->mode == HGATP_MODE_Sv48x4){
    if((gpaddr & ~(((int64_t)1 << 50) - 1)) != 0){
      raise_guest_excep(gpaddr, vaddr, trap_type, is_support_vs);
    }
    max_level = 4;
  } else if (hgatp->mode == HGATP_MODE_Sv39x4){
    if((gpaddr & ~(((int64_t)1 << 41) - 1)) != 0){
      raise_guest_excep(gpaddr, vaddr, trap_type, is_support_vs);
    }
    max_level = 3;
  }
  bool pbmte = menvcfg->pbmte;
  bool is_write = type == MEM_TYPE_WRITE || type == MEM_TYPE_MATRIX_WRITE;
  bool is_read = type == MEM_TYPE_READ || type == MEM_TYPE_MATRIX_READ;
  word_t pg_base = PGBASE(hgatp->ppn);
  int level;
  word_t p_pte;
  PTE pte;
  for (level = max_level - 1; level >= 0; ) {
    p_pte = pg_base + GVPNi(gpaddr, level, max_level) * PTE_SIZE;
#ifdef CONFIG_MULTICORE_DIFF
    // PMP check should always be enabled during ptw, so just MODE_S here
    bool check_failed;

    #ifdef CONFIG_RV_MPT_CHECK
      check_failed = !isa_pmp_check_permission(p_pte, PTE_SIZE, MEM_TYPE_READ, MODE_S) ||
        !isa_pma_check_permission(p_pte, PTE_SIZE, MEM_TYPE_READ) ||
        !isa_mpt_check_permission(p_pte, PTE_SIZE,MEM_TYPE_READ,1);
    #else
      check_failed = !isa_pmp_check_permission(p_pte, PTE_SIZE, MEM_TYPE_READ, MODE_S) ||
        !isa_pma_check_permission(p_pte, PTE_SIZE, MEM_TYPE_READ);
    #endif // CONFIG_RV_MPT_CHECK

    if (check_failed) {
      Log("pmp or pma or mpt check failed when PTW");
      int cause = ptw_access_fault_cause(trap_type);
      cpu.trapInfo.tval = vaddr;
      longjmp_exception(cause);
    }
    pte.val = golden_pmem_read(p_pte, PTE_SIZE);
#else
#ifdef CONFIG_RV_CFI
    bool old_shadow_stack_access = cpu.shadow_stack_access;
    cpu.shadow_stack_access = false;
#endif
    pte.val = paddr_read(p_pte, PTE_SIZE,
      type == MEM_TYPE_IFETCH ? MEM_TYPE_IFETCH_READ :
      is_write ? MEM_TYPE_WRITE_READ : MEM_TYPE_READ,
      trap_type, MODE_S, vaddr);
#ifdef CONFIG_RV_CFI
    cpu.shadow_stack_access = old_shadow_stack_access;
#endif
#endif

    ref_log_cpu("ptw g stage: level %d, vaddr 0x%lx, gpaddr 0x%lx, pg_base 0x%lx, p_pte 0x%lx, pte.val 0x%lx",
        level, vaddr, gpaddr, pg_base, p_pte, pte.val);

    pg_base = PGBASE(pte.ppn);
    Logtr(
      "g p_pte: %lx pg base:0x%lx, v:%d, r:%d, w:%d, x:%d, u:%d, g:%d, a:%d, d:%d",
      p_pte, pg_base, pte.v, pte.r, pte.w, pte.x, pte.u, pte.g, pte.a, pte.d
    );
    bool implicit_page_table_read = is_support_vs && type == MEM_TYPE_READ;
    bool mxr_read = !implicit_page_table_read && mstatus->mxr && pte.x;
    if (pte.v && !pte.r && !pte.w && !pte.x) {
      // not leaf
      if (pte.a || pte.d || pte.u || pte.pbmt || pte.n) {
        break;
      }
      level --;
      if (level < 0) { break; }
    } else if (!pte.v || (!pte.r && pte.w) || pte.pad) {
      break;
    } else if ((ISNDEF(CONFIG_RV_SVPBMT) || !pbmte) && pte.pbmt) {
      break;
    } else if (pte.pbmt == 3) {
      break;
    } else if (ISNDEF(CONFIG_RV_SVNAPOT) && pte.n) {
      break;
    } else if (!pte.u) {
      break;
    } else if (
      type == MEM_TYPE_IFETCH || ishlvx ? !pte.x:
#ifdef CONFIG_RV_CFI
      (cpu.shadow_stack_access && !is_support_vs) ? !(pte.r && pte.w):
#endif
      is_read                            ? !pte.r && !mxr_read:
                                           !(pte.r && pte.w)
    ) {
      break;
    } else if (!pte.a || (!pte.d && is_write)) {
      // TODO: support hardware a/d update.
      break;
    } else {
      if (level > 0) {
        // superpage
        word_t pg_mask = ((1ull << VPNiSHFT(level)) - 1);
        if ((pg_base & pg_mask) != 0) {
          // misaligned superpage
          break;
        } else if (pte.n) {
          // superpage but napot
          break;
        }
        pg_base = (pg_base & ~pg_mask) | (gpaddr & pg_mask & ~PGMASK);
      } else if (pte.n) {
        if ((pte.ppn & SVNAPOTMASK) != 0b1000) {
          break;
        }
        word_t pg_mask = ((1ull << SVNAPOTSHFT) - 1);
        pg_base = (pg_base & ~pg_mask) | (gpaddr & pg_mask & ~PGMASK);
      }
      cpu.pbmt = pte.pbmt;
      return pg_base | (gpaddr & PAGE_MASK);
    }
  }
  raise_guest_excep(gpaddr, vaddr, trap_type, is_support_vs);
  return gpaddr;
}
#endif // CONFIG_RVH


#ifndef CONFIG_MULTICORE_DIFF
static word_t pte_read(paddr_t addr, int type, int mode, vaddr_t vaddr) {
#ifdef CONFIG_SHARE
  extern bool is_in_mmio(paddr_t addr);
  if (unlikely(is_in_mmio(addr) || !in_pmem(addr))) {
    int cause = ptw_access_fault_cause(type);
    cpu.trapInfo.tval = vaddr;
    longjmp_exception(cause);
  }
#endif
  int paddr_read_type = type == MEM_TYPE_IFETCH ? MEM_TYPE_IFETCH_READ :
                        (type == MEM_TYPE_WRITE || type == MEM_TYPE_MATRIX_WRITE) ?
                                                  MEM_TYPE_WRITE_READ  :
                                                  MEM_TYPE_READ;
#ifdef CONFIG_RV_CFI
  bool old_shadow_stack_access = cpu.shadow_stack_access;
  cpu.shadow_stack_access = false;
#endif
#ifdef CONFIG_SHARE
  word_t pte;
  if (unlikely(cpu.guided_exec)) {
    pte = paddr_read(addr, PTE_SIZE, paddr_read_type, paddr_read_type,
                     mode, vaddr);
  } else {
    // PTE addresses have already been classified as PMEM above. Keep the
    // physical-access checks and PMEM backend behavior, but skip generic address
    // routing that would classify the same address again.
    pte = paddr_read_pmem_checked(addr, PTE_SIZE, paddr_read_type,
                                  paddr_read_type, mode, vaddr);
  }
#else
  word_t pte = paddr_read(addr, PTE_SIZE, paddr_read_type, paddr_read_type, mode, vaddr);
#endif
#ifdef CONFIG_RV_CFI
  cpu.shadow_stack_access = old_shadow_stack_access;
#endif
  return pte;
}
#endif // CONFIG_MULTICORE_DIFF

static paddr_t ptw(vaddr_t vaddr, int type) {
  Logtr("Page walking for 0x%lx, CPU mode: %lx", vaddr, cpu.mode);
  word_t pg_base = PGBASE(satp->ppn);
  int max_level;
  max_level = satp->mode == SATP_MODE_Sv39 ? 3 : 4;
  __attribute__ ((unused)) bool is_write = false;
#ifdef CONFIG_RVH
  int virt = cpu.v;
  int mode = cpu.mode;
  if (type != MEM_TYPE_IFETCH) {
    if (get_mprv()) {
      mode = mstatus->mpp;
      virt = mstatus->mpv && mode != MODE_M;
    }
    if (hld_st) {
      virt = 1;
      mode = hstatus->spvp; // spvp = 0: VU; spvp = 1: VS
    }
  }
  if (virt) {
    if (vsatp->mode == SATP_MODE_BARE) {
#ifdef CONFIG_RV_CFI
      if (cpu.shadow_stack_access && mode < MODE_M) {
        zicfiss_raise_access_fault(vaddr);
      }
#endif
      return gpa_stage(vaddr, vaddr, type, type, hlvx, false) & ~PAGE_MASK;
    }
    pg_base = PGBASE(vsatp->ppn);
    max_level = vsatp->mode == SATP_MODE_Sv39 ? 3 : 4;
  }
#endif
  bool pbmte = menvcfg->pbmte;
#ifdef CONFIG_RVH
  if (virt) {
    // henvcfg.pbmte is read_only 0 when menvcfg.pbmte = 0
    pbmte = henvcfg->pbmte & menvcfg->pbmte;
  }
#endif
  word_t p_pte; // pte pointer
  PTE pte;
  int level;
  if (max_level == 4) {
    int64_t vaddr48 = vaddr << (64 - 48);
    vaddr48 >>= (64 - 48);
    if ((uint64_t)vaddr48 != vaddr) goto bad;
  } else if (max_level == 3) {
    int64_t vaddr39 = vaddr << (64 - 39);
    vaddr39 >>= (64 - 39);
    if ((uint64_t)vaddr39 != vaddr) goto bad;
  }
  for (level = max_level - 1; level >= 0;) {
    p_pte = pg_base + VPNi(vaddr, level) * PTE_SIZE;
#ifdef CONFIG_MULTICORE_DIFF
#ifdef CONFIG_RVH
    if(virt){
      p_pte = gpa_stage(p_pte, vaddr, MEM_TYPE_READ, type, false, true);
    }
#endif //CONFIG_RVH
    // PMP check should always be enabled during ptw, so just MODE_S here
    bool check_failed;

    #ifdef CONFIG_RV_MPT_CHECK
      check_failed = !isa_pmp_check_permission(p_pte, PTE_SIZE, MEM_TYPE_READ, MODE_S) ||
        !isa_pma_check_permission(p_pte, PTE_SIZE, MEM_TYPE_READ) ||
        !isa_mpt_check_permission(p_pte, PTE_SIZE,MEM_TYPE_READ,1);
    #else
      check_failed = !isa_pmp_check_permission(p_pte, PTE_SIZE, MEM_TYPE_READ, MODE_S) ||
        !isa_pma_check_permission(p_pte, PTE_SIZE, MEM_TYPE_READ);
    #endif // CONFIG_RV_MPT_CHECK

    if (check_failed) {
      Log("pmp or pma or mpt check failed when PTW");
      int cause = ptw_access_fault_cause(type);
      cpu.trapInfo.tval = vaddr;
      longjmp_exception(cause);
    }
    pte.val = golden_pmem_read(p_pte, PTE_SIZE);
#else
#ifdef CONFIG_RVH
    if(virt){
      p_pte = gpa_stage(p_pte, vaddr, MEM_TYPE_READ, type, false, true);
    }
#endif //CONFIG_RVH
    pte.val	= pte_read(p_pte, type, MODE_S, vaddr);
#endif
    ref_log_cpu("ptw: level %d, vaddr 0x%lx, pg_base 0x%lx, p_pte 0x%lx, pte.val 0x%lx",
        level, vaddr, pg_base, p_pte, pte.val);
    pg_base = PGBASE((uint64_t)pte.ppn);
    bool ss_page = false;
#ifdef CONFIG_RV_CFI
    ss_page = zicfiss_is_active_ss_pte(&pte,
        MUXDEF(CONFIG_RVH, virt, false));
#endif
    if (!pte.v || ((!pte.r && pte.w) && !ss_page) || pte.pad) {
      goto bad;
    } else if ((ISNDEF(CONFIG_RV_SVPBMT) || !pbmte) && pte.pbmt) {
      goto bad;
    } else if (pte.pbmt == 3) {
      goto bad;
    } else if (ISNDEF(CONFIG_RV_SVNAPOT) && pte.n) {
      goto bad;
    }
    if (pte.r || pte.x || ss_page) { // is leaf
      break;
    } else { // not leaf
      if (pte.a || pte.d || pte.u || pte.pbmt || pte.n) {
        goto bad;
      }
      level --;
      if (level < 0) { goto bad; }
    }
  }
#ifdef CONFIG_RVH
  if (!check_permission(&pte, true, vaddr, type, virt, mode)) return MEM_RET_FAIL;
#else
  if (!check_permission(&pte, true, vaddr, type)) return MEM_RET_FAIL;
#endif
  #ifdef CONFIG_RV_MBMC
  pt_level = level;
  #endif
  if (level > 0) {
    // superpage
    word_t pg_mask = ((1ull << VPNiSHFT(level)) - 1);
    if ((pg_base & pg_mask) != 0) {
      // missaligned superpage
      goto bad;
    } else if (pte.n) {
      // superpage but napot
      goto bad;
    }
    pg_base = (pg_base & ~pg_mask) | (vaddr & pg_mask & ~PGMASK);
  } else if (pte.n) {
    if ((pte.ppn & SVNAPOTMASK) != 0b1000) {
      goto bad;
    }
    word_t pg_mask = ((1ull << SVNAPOTSHFT) - 1);
    pg_base = (pg_base & ~pg_mask) | (vaddr & pg_mask & ~PGMASK);
  }
  #ifdef CONFIG_RVH
  if(virt){
    uint8_t vs_pbmt = pte.pbmt;
    pg_base = gpa_stage(pg_base | (vaddr & PAGE_MASK), vaddr, type, type, hlvx, false) & ~PAGE_MASK;
    if(pg_base == MEM_RET_FAIL) return MEM_RET_FAIL;
    // G-stage first produces the intermediate attributes. A non-zero
    // VS-stage PBMT then overrides them to produce the final attributes.
    if (vs_pbmt != 0) cpu.pbmt = vs_pbmt;
  } else {
    cpu.pbmt = pte.pbmt;
  }
  #else
  cpu.pbmt = pte.pbmt;
  #endif //CONFIG_RVH
#ifndef CONFIG_SHARE
  // update a/d by hardware
  is_write = (type == MEM_TYPE_WRITE || type == MEM_TYPE_MATRIX_WRITE);
  if (!pte.a || (!pte.d && is_write)) {
    cpu.trapInfo.tval = vaddr;
    switch (type)
    {
    int ex;
    case MEM_TYPE_IFETCH:
      longjmp_exception(EX_IPF);
      break;
    case MEM_TYPE_READ:
    case MEM_TYPE_MATRIX_READ:
      ex = cpu.amo ? EX_SPF : EX_LPF;
      longjmp_exception(ex);
      break;
    case MEM_TYPE_WRITE:
    case MEM_TYPE_MATRIX_WRITE:
      longjmp_exception(EX_SPF);
      break;
    default:
      break;
    }
  }
#endif // CONFIG_SHARE
  return pg_base | MEM_RET_OK;

bad:
  Logtr("Memory translation bad");
#ifdef CONFIG_RVH
  check_permission(&pte, false, vaddr, type, virt, mode);
#else
  check_permission(&pte, false, vaddr, type);
#endif
  return MEM_RET_FAIL;
}

int ifetch_mmu_state = MMU_DIRECT;
int data_mmu_state = MMU_DIRECT;
#ifdef CONFIG_RVH
static int hyperinst_mmu_state = MMU_DIRECT; // for virtual-machine load/store instructions, HLV, HLVX, and HSV
static inline int update_hyperinst_mmu_state_internal() {
#ifdef CONFIG_RV_SV48
    assert(vsatp->mode == SATP_MODE_BARE || vsatp->mode == SATP_MODE_Sv39 || vsatp->mode == SATP_MODE_Sv48);
    assert(hgatp->mode == HGATP_MODE_BARE || hgatp->mode == HGATP_MODE_Sv39x4 || hgatp->mode == HGATP_MODE_Sv48x4);
    if (vsatp->mode == SATP_MODE_Sv39 || vsatp->mode == SATP_MODE_Sv48 || hgatp->mode == HGATP_MODE_Sv39x4 || hgatp->mode == HGATP_MODE_Sv48x4) return MMU_TRANSLATE;
#else
    assert(vsatp->mode == SATP_MODE_BARE || vsatp->mode == SATP_MODE_Sv39);
    assert(hgatp->mode == HGATP_MODE_BARE || hgatp->mode == HGATP_MODE_Sv39x4);
    if (vsatp->mode == SATP_MODE_Sv39 || hgatp->mode == HGATP_MODE_Sv39x4) return MMU_TRANSLATE;
#endif // CONFIG_RV_SV48
  return MMU_DIRECT;
}

int get_hyperinst_mmu_state() {
  return (hyperinst_mmu_state == MMU_DIRECT ? MMU_DIRECT : MMU_TRANSLATE);
}

#endif

#ifdef CONFIG_PERF_OPT_SHARE
bool hosttlb_fast_data_ok = false;
bool hosttlb_fast_ifetch_ok = false;
#endif
#ifdef CONFIG_RISCV_JIT
uint64_t mmu_ctx_version = 1;
#endif

#ifdef CONFIG_PERF_OPT_SHARE
static uint64_t hosttlb_cached_satp = UINT64_MAX;
static uint16_t hosttlb_cached_context = UINT16_MAX;

static __attribute__((noinline)) void isa_hosttlb_sync(uint16_t context) {
  static uint16_t cached_common = UINT16_MAX;
  static uint16_t cached_s_ctx = UINT16_MAX;
  uint16_t common = context & ~(0x3u | (1u << 3)); // exclude cpu.mode and mstatus->sum
  if (unlikely(hosttlb_cached_satp != satp->val || cached_common != common)) {
    hosttlb_flush(0);
    hosttlb_cached_satp = satp->val;
    cached_common = common;
    cached_s_ctx = UINT16_MAX;
  }
  if (cpu.mode == MODE_U) {
    hosttlb_select_bank(0);
  } else {
    hosttlb_select_bank(1);
    uint16_t s_ctx = cpu.mode | (mstatus->sum << 2);
    if (unlikely(cached_s_ctx != s_ctx)) {
      hosttlb_flush_bank(1);
      cached_s_ctx = s_ctx;
    }
  }
  hosttlb_cached_context = context;
}

static inline void isa_hosttlb_sync_current(void) {
  uint16_t context = cpu.mode | (mstatus->mxr << 2) |
      (mstatus->sum << 3) | (menvcfg->pbmte << 4) |
      (menvcfg->adue << 5);
#ifdef CONFIG_RV_CFI
  context |= menvcfg->sse << 6;
#endif
  if (unlikely(hosttlb_cached_satp != satp->val || hosttlb_cached_context != context)) {
    isa_hosttlb_sync(context);
  }
}

bool isa_hosttlb_check(int type) {
#ifdef CONFIG_RV_CFI
  if (cpu.shadow_stack_access || cpu.cbo_access) return false;
#endif
  if (ISDEF(CONFIG_RV_MBMC) || !ref_is_fast() || cpu.amo || cpu.guided_exec ||
      (type != MEM_TYPE_IFETCH && get_mprv()) ||
      MUXDEF(CONFIG_RVH, has_two_stage_translation(), false)) {
    return false;
  }
  isa_hosttlb_sync_current();
  return true;
}
#endif

#ifdef CONFIG_RVH
// Cache final translations and page faults, which remain valid until the
// corresponding translation stage is fenced.
#if defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE)
#define RVH_FINAL_TLB_SIZE 65536
#else
#define RVH_FINAL_TLB_SIZE 4096
#endif
#define RVH_TLB_STAGE_HOST 0x1
#define RVH_TLB_STAGE_VVMA 0x2
#define RVH_TLB_STAGE_GVMA 0x4

typedef struct {
  vaddr_t vpn;
  paddr_t ppn;
  uint64_t host_generation;
  uint64_t vvma_generation;
  uint64_t gvma_generation;
  uint64_t satp;
  uint64_t vsatp;
  uint64_t hgatp;
  trap_info_t trap_info;
  uint32_t context;
  uint8_t type;
  uint8_t pbmt;
  uint8_t stage_mask;
  bool fault;
  int fault_cause;
#ifdef CONFIG_RV_MBMC
  uint8_t pt_level;
#endif
} rvh_final_tlb_entry_t;

static rvh_final_tlb_entry_t rvh_final_tlb[RVH_FINAL_TLB_SIZE];
static uint64_t rvh_final_tlb_host_generation = 1;
static uint64_t rvh_final_tlb_vvma_generation = 1;
static uint64_t rvh_final_tlb_gvma_generation = 1;

static void rvh_final_tlb_flush_scopes(uint8_t scopes) {
  if (scopes & RVH_TLB_STAGE_HOST) rvh_final_tlb_host_generation++;
  if (scopes & RVH_TLB_STAGE_VVMA) rvh_final_tlb_vvma_generation++;
  if (scopes & RVH_TLB_STAGE_GVMA) rvh_final_tlb_gvma_generation++;
  if (unlikely(rvh_final_tlb_host_generation == 0 ||
      rvh_final_tlb_vvma_generation == 0 ||
      rvh_final_tlb_gvma_generation == 0)) {
    memset(rvh_final_tlb, 0, sizeof(rvh_final_tlb));
    rvh_final_tlb_host_generation = 1;
    rvh_final_tlb_vvma_generation = 1;
    rvh_final_tlb_gvma_generation = 1;
  }
}

void isa_mmu_tlb_flush(void) {
  rvh_final_tlb_flush_scopes(RVH_TLB_STAGE_HOST | RVH_TLB_STAGE_VVMA |
      RVH_TLB_STAGE_GVMA);
}

void isa_mmu_tlb_flush_host(void) {
  rvh_final_tlb_flush_scopes(RVH_TLB_STAGE_HOST);
}

void isa_mmu_tlb_flush_guest_vvma(void) {
  rvh_final_tlb_flush_scopes(RVH_TLB_STAGE_VVMA);
}

void isa_mmu_tlb_flush_guest_gvma(void) {
  rvh_final_tlb_flush_scopes(RVH_TLB_STAGE_GVMA);
}

static inline bool rvh_final_tlb_cacheable(int type) {
#ifdef CONFIG_RV_CFI
  // Shadow-stack accesses and CBOs have distinct PTE permission rules and
  // must not reuse or populate ordinary accesses' cached translations.
  if (cpu.shadow_stack_access || cpu.cbo_access) return false;
#endif
  // Reuse the final translation cache for nonvirtual FAST S/U accesses.
  bool host_fast = ref_is_fast() && !cpu.v && !hld_st;
  return (cpu.v || hld_st || host_fast) && !cpu.amo && !cpu.guided_exec &&
      (type == MEM_TYPE_IFETCH || !get_mprv());
}

static inline uint32_t rvh_final_tlb_current_context(void) {
  return (uint32_t)(
      (cpu.mode << 0) |
      (mstatus->mxr << 2) |
      (vsstatus->mxr << 3) |
      (vsstatus->sum << 4) |
      (menvcfg->pbmte << 5) |
      (henvcfg->pbmte << 6) |
      (menvcfg->adue << 7) |
      (henvcfg->adue << 8) |
      (hld_st << 9) |
      (hlvx << 10) |
      (hstatus->spvp << 11) |
      (mstatus->sum << 12) |
      (cpu.v << 13) |
#ifdef CONFIG_RV_CFI
      (menvcfg->sse << 15) |
      (henvcfg->sse << 16) |
#endif
      (dynamic_config.ignore_illegal_mem_access << 14));
}

static inline uint8_t rvh_final_tlb_current_stages(void) {
  if (cpu.v || hld_st) {
    uint8_t stages = 0;
    if (vsatp->mode != SATP_MODE_BARE) stages |= RVH_TLB_STAGE_VVMA;
    if (hgatp->mode != HGATP_MODE_BARE) stages |= RVH_TLB_STAGE_GVMA;
    return stages;
  }
  return cpu.mode == MODE_M || satp->mode == SATP_MODE_BARE ? 0 :
      RVH_TLB_STAGE_HOST;
}

static inline uint64_t rvh_final_tlb_current_satp(void) {
  return (!cpu.v && !hld_st) ? satp->val : UINT64_MAX;
}

static inline uint64_t rvh_final_tlb_current_vsatp(void) {
  return (cpu.v || hld_st) ? vsatp->val : UINT64_MAX;
}

static inline uint64_t rvh_final_tlb_current_hgatp(void) {
  return (cpu.v || hld_st) ? hgatp->val : UINT64_MAX;
}

static inline rvh_final_tlb_entry_t *rvh_final_tlb_entry(vaddr_t vaddr, int type) {
  uint64_t vpn = vaddr >> PAGE_SHIFT;
  uint64_t hash = vpn ^ (uint64_t)type;
  return &rvh_final_tlb[hash & (RVH_FINAL_TLB_SIZE - 1)];
}

static inline bool rvh_final_tlb_lookup(vaddr_t vaddr, int len, int type, paddr_t *result) {
  if (!rvh_final_tlb_cacheable(type) ||
      unlikely((vaddr & PAGE_MASK) + (word_t)len > PAGE_SIZE)) {
    return false;
  }

  rvh_final_tlb_entry_t *entry = rvh_final_tlb_entry(vaddr, type);
  uint8_t stages = rvh_final_tlb_current_stages();
  bool valid = entry->vpn == (vaddr >> PAGE_SHIFT) &&
      entry->type == type && entry->stage_mask == stages &&
      (!entry->fault || entry->trap_info.tval == vaddr) &&
      entry->context == rvh_final_tlb_current_context() &&
      entry->satp == rvh_final_tlb_current_satp() &&
      entry->vsatp == rvh_final_tlb_current_vsatp() &&
      entry->hgatp == rvh_final_tlb_current_hgatp() &&
      (!(stages & RVH_TLB_STAGE_HOST) ||
          entry->host_generation == rvh_final_tlb_host_generation) &&
      (!(stages & RVH_TLB_STAGE_VVMA) ||
          entry->vvma_generation == rvh_final_tlb_vvma_generation) &&
      (!(stages & RVH_TLB_STAGE_GVMA) ||
          entry->gvma_generation == rvh_final_tlb_gvma_generation);
  if (likely(valid)) {
    cpu.pbmt = entry->pbmt;
#ifdef CONFIG_RV_MBMC
    pt_level = entry->pt_level;
#endif
    if (entry->fault) {
      cpu.trapInfo = entry->trap_info;
      longjmp_exception(entry->fault_cause);
    }
    *result = entry->ppn;
    return true;
  }
  return false;
}

static inline void rvh_final_tlb_insert(vaddr_t vaddr, int len, int type, paddr_t result) {
  if (!rvh_final_tlb_cacheable(type) ||
      unlikely((vaddr & PAGE_MASK) + (word_t)len > PAGE_SIZE) ||
      unlikely((result & PAGE_MASK) != MEM_RET_OK)) {
    return;
  }

  rvh_final_tlb_entry_t *entry = rvh_final_tlb_entry(vaddr, type);
  entry->vpn = vaddr >> PAGE_SHIFT;
  entry->ppn = result & ~PAGE_MASK;
  entry->type = type;
  entry->pbmt = cpu.pbmt;
  entry->stage_mask = rvh_final_tlb_current_stages();
  entry->context = rvh_final_tlb_current_context();
  entry->satp = rvh_final_tlb_current_satp();
  entry->vsatp = rvh_final_tlb_current_vsatp();
  entry->hgatp = rvh_final_tlb_current_hgatp();
  entry->host_generation = rvh_final_tlb_host_generation;
  entry->vvma_generation = rvh_final_tlb_vvma_generation;
  entry->gvma_generation = rvh_final_tlb_gvma_generation;
  entry->fault = false;
#ifdef CONFIG_RV_MBMC
  entry->pt_level = pt_level;
#endif
}

static inline bool rvh_final_tlb_page_fault(int cause) {
  return cause == EX_IPF || cause == EX_LPF || cause == EX_SPF ||
      cause == EX_IGPF || cause == EX_LGPF || cause == EX_SGPF;
}

static inline void rvh_final_tlb_insert_fault(vaddr_t vaddr, int len, int type,
    int cause) {
  if (!rvh_final_tlb_cacheable(type) ||
      unlikely((vaddr & PAGE_MASK) + (word_t)len > PAGE_SIZE) ||
      !rvh_final_tlb_page_fault(cause) ||
      rvh_final_tlb_current_stages() == 0) {
    return;
  }

  rvh_final_tlb_entry_t *entry = rvh_final_tlb_entry(vaddr, type);
  entry->vpn = vaddr >> PAGE_SHIFT;
  entry->type = type;
  entry->pbmt = cpu.pbmt;
  entry->stage_mask = rvh_final_tlb_current_stages();
  entry->context = rvh_final_tlb_current_context();
  entry->satp = rvh_final_tlb_current_satp();
  entry->vsatp = rvh_final_tlb_current_vsatp();
  entry->hgatp = rvh_final_tlb_current_hgatp();
  entry->host_generation = rvh_final_tlb_host_generation;
  entry->vvma_generation = rvh_final_tlb_vvma_generation;
  entry->gvma_generation = rvh_final_tlb_gvma_generation;
  entry->trap_info = cpu.trapInfo;
  entry->fault = true;
  entry->fault_cause = cause;
#ifdef CONFIG_RV_MBMC
  entry->pt_level = pt_level;
#endif
}
#endif

int get_data_mmu_state() {
  return (data_mmu_state == MMU_DIRECT ? MMU_DIRECT : MMU_TRANSLATE);
}

static inline int update_mmu_state_internal(bool ifetch) {
  uint32_t mode = (get_mprv() && (!ifetch) && MUXDEF(CONFIG_RV_SMRNMI, mnstatus->nmie, true)
    ? mstatus->mpp : cpu.mode);
#ifdef CONFIG_RVH
  bool virt = get_mprv() && (!ifetch) ? mstatus->mpv && mode != MODE_M : cpu.v;
  if (mode < MODE_M) {
  #ifdef CONFIG_RV_SV48
    if (virt ? vsatp->mode == SATP_MODE_Sv39 || vsatp->mode == SATP_MODE_Sv48 || hgatp->mode == HGATP_MODE_Sv39x4 || hgatp->mode == HGATP_MODE_Sv48x4
              : satp->mode == SATP_MODE_Sv39 || satp->mode == SATP_MODE_Sv48)
      return MMU_TRANSLATE;
  #else
    if (virt ? vsatp->mode == SATP_MODE_Sv39 || hgatp->mode == HGATP_MODE_Sv39x4
              : satp->mode == SATP_MODE_Sv39)
      return MMU_TRANSLATE;
  #endif // CONFIG_RV_SV48
#else
  if (mode < MODE_M) {
  #ifdef CONFIG_RV_SV48
    if (satp->mode == SATP_MODE_Sv39 || satp->mode == SATP_MODE_Sv48) return MMU_TRANSLATE;
  #else
    if (satp->mode == SATP_MODE_Sv39) return MMU_TRANSLATE;
  #endif // CONFIG_RV_SV48
#endif // CONFIG_RVH
  }
  return MMU_DIRECT;
}

int update_mmu_state() {
  ifetch_mmu_state = update_mmu_state_internal(true);
  int data_mmu_state_old = data_mmu_state;
  data_mmu_state = update_mmu_state_internal(false);
  update_effective_address_state();
#ifdef CONFIG_RVH
  hyperinst_mmu_state = update_hyperinst_mmu_state_internal();
#endif
#ifdef CONFIG_PERF_OPT_SHARE
  bool base_ok = !ISDEF(CONFIG_RV_MBMC) && ref_is_fast() &&
                 !(MUXDEF(CONFIG_RVH, (cpu.v || (get_mprv() && mstatus->mpv)), false));
  hosttlb_fast_ifetch_ok = base_ok;
  hosttlb_fast_data_ok = base_ok && !get_mprv();
  if (base_ok) {
    isa_hosttlb_sync_current();
  }
#endif
#ifdef CONFIG_RISCV_JIT
  ++mmu_ctx_version;
#endif
  return (data_mmu_state ^ data_mmu_state_old) ? true : false;
}

void isa_misalign_data_addr_check(vaddr_t vaddr, int len, int type);

inline int isa_mmu_check(vaddr_t vaddr, int len, int type) {
  Logtr("MMU checking addr %lx", vaddr);
  bool is_ifetch = type == MEM_TYPE_IFETCH;

  // riscv-privileged 4.4.1: Addressing and Memory Protection:
  // Instruction fetch addresses and load and store effective addresses,
  // which are 64 bits, must have bits 63–39 all equal to bit 38, or else a page-fault exception will occur.
#ifdef CONFIG_RVH
  bool virt = get_mprv() && !is_ifetch && mstatus->mpp != MODE_M ? mstatus->mpv : cpu.v;
  bool enable_39 = satp->mode == SATP_MODE_Sv39 || ((virt || hld_st) && (vsatp->mode == SATP_MODE_Sv39 || hgatp->mode == HGATP_MODE_Sv39x4));
  bool enable_48 = satp->mode == SATP_MODE_Sv48 || ((virt || hld_st) && (vsatp->mode == SATP_MODE_Sv48 || hgatp->mode == HGATP_MODE_Sv48x4));
  bool vm_enable = (get_mprv() && (!is_ifetch) ? mstatus->mpp : cpu.mode) < MODE_M && (enable_39 || enable_48);
  bool hyperinst_vm_enable = hld_st && (vsatp->mode == SATP_MODE_Sv39 || vsatp->mode == SATP_MODE_Sv48 || hgatp->mode == HGATP_MODE_Sv39x4 || hgatp->mode == HGATP_MODE_Sv48x4);
#else
  bool enable_39 = satp->mode == SATP_MODE_Sv39;
  bool enable_48 = satp->mode == SATP_MODE_Sv48;
  bool vm_enable = (get_mprv() && (!is_ifetch) ? mstatus->mpp : cpu.mode) < MODE_M && (enable_39 || enable_48);
#endif

  bool va_msbs_ok = true;
  if (likely(vm_enable || MUXDEF(CONFIG_RVH, hyperinst_vm_enable, false))) {
    if (enable_48) {
      word_t va_mask = ((((word_t)1) << (63 - 47 + 1)) - 1);
      word_t va_msbs = vaddr >> 47;
      va_msbs_ok = (va_msbs == va_mask) || va_msbs == 0;
    } else if (enable_39) {
      word_t va_mask = ((((word_t)1) << (63 - 38 + 1)) - 1);
      word_t va_msbs = vaddr >> 38;
      va_msbs_ok = (va_msbs == va_mask) || va_msbs == 0;
    } else {
      Assert(0, "Invalid satp mode %d", satp->mode);
    }
  }

#ifdef CONFIG_RVH
  bool gpf = false;
  if (unlikely((virt || hld_st) && vsatp->mode == SATP_MODE_BARE)) { // don't need bits 63–39 are equal to bit 38
    if (enable_48) {
      word_t maxgpa = ((((word_t)1) << 50) - 1);
      if((vaddr & ~maxgpa) == 0){
        va_msbs_ok = 1;
      }else{
        gpf = true;
      }
    } else if (enable_39) {
      word_t maxgpa = ((((word_t)1) << 41) - 1);
      if((vaddr & ~maxgpa) == 0){
        va_msbs_ok = 1;
      }else{
        gpf = true;
      }
    }
  }
#endif
  if (unlikely(!va_msbs_ok)) {
    if(is_ifetch){
      cpu.trapInfo.tval = vaddr;
#ifdef CONFIG_RVH
      if (gpf) {
        cpu.trapInfo.tval2 = vaddr >> 2;
        longjmp_exception(EX_IGPF);
      } else {
        longjmp_exception(EX_IPF);
      }
#else
      longjmp_exception(EX_IPF);
#endif
    } else if(type == MEM_TYPE_READ || type == MEM_TYPE_MATRIX_READ){
      cpu.trapInfo.tval = vaddr;
#ifdef CONFIG_RVH
      int ex;
      if(gpf){
        ex = cpu.amo ? EX_SGPF : EX_LGPF;
        cpu.trapInfo.tval2 = vaddr >> 2;
      } else {
        ex = cpu.amo ? EX_SPF : EX_LPF;
      }
      longjmp_exception(ex);
#else
      int ex = cpu.amo ? EX_SPF : EX_LPF;
      longjmp_exception(ex);
#endif
    } else {
      cpu.trapInfo.tval = vaddr;
#ifdef CONFIG_RVH
      if (gpf) {
        cpu.trapInfo.tval2 = vaddr >> 2;
        longjmp_exception(EX_SGPF);
      } else {
        longjmp_exception(EX_SPF);
      }
#else
      longjmp_exception(EX_SPF);
#endif
    }
    return MEM_RET_FAIL;
  }

#ifdef CONFIG_RV_CFI
  if (cpu.shadow_stack_access) {
    int effective_mode = get_mprv() && !is_ifetch ? mstatus->mpp : cpu.mode;
    if (effective_mode == MODE_M) {
      zicfiss_raise_access_fault(vaddr);
    }
    if (effective_mode < MODE_M) {
#ifdef CONFIG_RVH
      bool effective_virt = get_mprv() && !is_ifetch && effective_mode != MODE_M
          ? mstatus->mpv : cpu.v;
      if ((effective_virt && vsatp->mode == SATP_MODE_BARE) ||
          (!effective_virt && satp->mode == SATP_MODE_BARE)) {
        zicfiss_raise_access_fault(vaddr);
      }
#else
      if (satp->mode == SATP_MODE_BARE) {
        zicfiss_raise_access_fault(vaddr);
      }
#endif
    }
  }
#endif

  if (is_ifetch) return ifetch_mmu_state ? MMU_TRANSLATE : MMU_DIRECT;
#ifdef CONFIG_RVH
  if (hld_st)
    return hyperinst_mmu_state  ? MMU_TRANSLATE : MMU_DIRECT;
#endif
  return data_mmu_state ? MMU_TRANSLATE : MMU_DIRECT;
}

void isa_misalign_data_addr_check(vaddr_t vaddr, int len, int type) {
  if (unlikely((vaddr & (len - 1)) != 0)) {
    Logm("addr misaligned happened: vaddr:%lx len:%d type:%d pc:%lx", vaddr, len, type, cpu.pc);
    if (ISDEF(CONFIG_AC_SOFT)) {
      int ex = cpu.amo || type == MEM_TYPE_WRITE ? EX_SAM : EX_LAM;
      cpu.trapInfo.tval = vaddr;
      longjmp_exception(ex);
    }
  }
}

// Vector access currently does not support hardware misalignment.
void isa_vec_misalign_data_addr_check(vaddr_t vaddr, int len, int type) {
  if (unlikely((vaddr & (len - 1)) != 0)) {
    Logm("addr misaligned happened: vaddr:%lx len:%d type:%d pc:%lx", vaddr, len, type, cpu.pc);
    if (ISDEF(CONFIG_VECTOR_AC_SOFT)) {
      int ex = cpu.amo || type == MEM_TYPE_WRITE ? EX_SAM : EX_LAM;
      cpu.trapInfo.tval = vaddr;
      longjmp_exception(ex);
    }
  }
}

// AMO access currently does not support hardware misalignment.
void isa_amo_misalign_data_addr_check(vaddr_t vaddr, int len, int type) {
  if (unlikely((vaddr & (len - 1)) != 0)) {
    Logm("addr misaligned happened: vaddr:%lx len:%d type:%d pc:%lx", vaddr, len, type, cpu.pc);
    if (ISDEF(CONFIG_AMO_AC_SOFT)) {
      int ex = cpu.amo || type == MEM_TYPE_WRITE ? EX_SAM : EX_LAM;
      cpu.trapInfo.tval = vaddr;
      longjmp_exception(ex);
    }
  }
}

paddr_t isa_mmu_translate(vaddr_t vaddr, int len, int type) {
  paddr_t ptw_result;
#ifdef CONFIG_RVH
  bool tlb_hit = rvh_final_tlb_lookup(vaddr, len, type, &ptw_result);
  if (!tlb_hit) {
    if (!rvh_final_tlb_cacheable(type) ||
        unlikely((vaddr & PAGE_MASK) + (word_t)len > PAGE_SIZE)) {
      ptw_result = ptw(vaddr, type);
    } else {
      int exception;
      PUSH_CONTEXT(&exception);
      if (exception != 0) {
        pop_context();
        rvh_final_tlb_insert_fault(vaddr, len, type, exception);
        longjmp_exception(exception);
      }
      ptw_result = ptw(vaddr, type);
      pop_context();
    }
  }
#else
  ptw_result = ptw(vaddr, type);
#endif
#ifdef FORCE_RAISE_PF
  if (unlikely(cpu.guided_exec && cpu.execution_guide.force_raise_exception)) {
#ifdef CONFIG_RVH
    if(ptw_result != MEM_RET_FAIL && (force_raise_pf(vaddr, type) != MEM_RET_OK || force_raise_gpf(vaddr, type) != MEM_RET_OK))
      return MEM_RET_FAIL;
#else
    if(ptw_result != MEM_RET_FAIL && force_raise_pf(vaddr, type) != MEM_RET_OK)
      return MEM_RET_FAIL;
#endif // CONFIG_RVH
  }
#endif // FORCE_RAISE_PF
#ifdef CONFIG_RVH
  if (!tlb_hit) {
    rvh_final_tlb_insert(vaddr, len, type, ptw_result);
  }
#endif
  return ptw_result;
}

int force_raise_pf_record(vaddr_t vaddr, int type) {
  static vaddr_t last_addr[3] = {0x0};
  static int force_count[3] = {0};
  if (vaddr != last_addr[type]) {
    last_addr[type] = vaddr;
    force_count[type] = 0;
  }
  force_count[type]++;
  return force_count[type] == 5;
}

int force_raise_pf(vaddr_t vaddr, int type){
  bool ifetch = (type == MEM_TYPE_IFETCH);
  if (type == MEM_TYPE_MATRIX_READ) type = MEM_TYPE_READ;
  else if (type == MEM_TYPE_MATRIX_WRITE) type = MEM_TYPE_WRITE;

  if(cpu.guided_exec && cpu.execution_guide.force_raise_exception){
    if(ifetch && cpu.execution_guide.exception_num == EX_IPF){
      if (force_raise_pf_record(vaddr, type)) {
        return MEM_RET_OK;
      }
#ifdef CONFIG_RVH
      if (intr_deleg_VS(EX_IPF)) {
        cpu.trapInfo.tval = cpu.execution_guide.vstval;
        if(
          vaddr != cpu.execution_guide.vstval &&
          // cross page ipf caused mismatch is legal
          !((vaddr & 0xfff) == 0xffe && (cpu.execution_guide.vstval & 0xfff) == 0x000)
        ){
          printf("[WARNING] nemu vstval %lx does not match core vstval %lx\n",
            vaddr,
            cpu.execution_guide.vstval
          );
        }
      } else if (intr_deleg_S(EX_IPF)) {
#else
      if(intr_deleg_S(EX_IPF)) {
#endif // CONFIG_RVH
        cpu.trapInfo.tval = cpu.execution_guide.stval;
        if(
          vaddr != cpu.execution_guide.stval &&
          // cross page ipf caused mismatch is legal
          !((vaddr & 0xfff) == 0xffe && (cpu.execution_guide.stval & 0xfff) == 0x000)
        ){
          printf("[WARNING] nemu stval %lx does not match core stval %lx\n",
            vaddr,
            cpu.execution_guide.stval
          );
        }
      } else {
        cpu.trapInfo.tval = cpu.execution_guide.mtval;
        if(
          vaddr != cpu.execution_guide.mtval &&
          // cross page ipf caused mismatch is legal
          !((vaddr & 0xfff) == 0xffe && (cpu.execution_guide.mtval & 0xfff) == 0x000)
        ){
          printf("[WARNING] nemu mtval %lx does not match core mtval %lx\n",
            vaddr,
            cpu.execution_guide.mtval
          );
        }
      }
      ref_log_cpu("force raise IPF");
      longjmp_exception(EX_IPF);
      return MEM_RET_FAIL;
    } else if(!ifetch && type == MEM_TYPE_READ && cpu.execution_guide.exception_num == EX_LPF){
      if (force_raise_pf_record(vaddr, type)) {
        return MEM_RET_OK;
      }

#ifdef CONFIG_GUIDED_TVAL
      if (vaddr != SELECT_DUT_INTR_TVAL_REG(EX_LPF)) return MEM_RET_OK;
#endif
      ref_log_cpu("force raise LPF");

      cpu.trapInfo.tval = vaddr;
      longjmp_exception(EX_LPF);
      return MEM_RET_FAIL;
    } else if(type == MEM_TYPE_WRITE && cpu.execution_guide.exception_num == EX_SPF){
      if (force_raise_pf_record(vaddr, type)) {
        return MEM_RET_OK;
      }

#ifdef CONFIG_GUIDED_TVAL
      if (vaddr != SELECT_DUT_INTR_TVAL_REG(EX_SPF)) return MEM_RET_OK;
#endif
      ref_log_cpu("force raise SPF");

      cpu.trapInfo.tval = vaddr;
      longjmp_exception(EX_SPF);
      return MEM_RET_FAIL;
    }
  }
  return MEM_RET_OK;
}

#ifdef CONFIG_RVH
int force_raise_gpf_record(vaddr_t vaddr, int type) {
  static vaddr_t g_last_addr[3] = {0x0};
  static int g_force_count[3] = {0};
  if (vaddr != g_last_addr[type]) {
    g_last_addr[type] = vaddr;
    g_force_count[type] = 0;
  }
  g_force_count[type]++;
  return g_force_count[type] == 5;
}

int force_raise_gpf(vaddr_t vaddr, int type){
  bool ifetch = (type == MEM_TYPE_IFETCH);
  if (type == MEM_TYPE_MATRIX_READ) type = MEM_TYPE_READ;
  else if (type == MEM_TYPE_MATRIX_WRITE) type = MEM_TYPE_WRITE;

  if(cpu.guided_exec && cpu.execution_guide.force_raise_exception){
    if(ifetch && cpu.execution_guide.exception_num == EX_IGPF){
      if (force_raise_gpf_record(vaddr, type)) {
        return MEM_RET_OK;
      }
      if (intr_deleg_S(EX_IGPF)) {
        cpu.trapInfo.tval = cpu.execution_guide.stval;
        cpu.trapInfo.tval2 = cpu.execution_guide.htval;
        if(
          vaddr != cpu.execution_guide.stval &&
          // cross page ipf caused mismatch is legal
          !((vaddr & 0xfff) == 0xffe && (cpu.execution_guide.stval & 0xfff) == 0x000)
        ){
          printf("[WARNING] nemu stval %lx does not match core stval %lx\n",
            vaddr,
            cpu.execution_guide.stval
          );
        }
      } else {
        cpu.trapInfo.tval = cpu.execution_guide.mtval;
        cpu.trapInfo.tval2 = cpu.execution_guide.mtval2;
        if(
          vaddr != cpu.execution_guide.mtval &&
          // cross page ipf caused mismatch is legal
          !((vaddr & 0xfff) == 0xffe && (cpu.execution_guide.mtval & 0xfff) == 0x000)
        ){
          printf("[WARNING] nemu mtval %lx does not match core mtval %lx\n",
            vaddr,
            cpu.execution_guide.mtval
          );
        }
      }
      ref_log_cpu("force raise IGPF");
      longjmp_exception(EX_IGPF);
      return MEM_RET_FAIL;
    } else if(!ifetch && type == MEM_TYPE_READ && cpu.execution_guide.exception_num == EX_LGPF){
      if (force_raise_gpf_record(vaddr, type)) {
        return MEM_RET_OK;
      }

#ifdef CONFIG_GUIDED_TVAL
      if (vaddr != SELECT_DUT_INTR_TVAL_REG(EX_LGPF)) return MEM_RET_OK;
#endif
      ref_log_cpu("force raise LGPF");

      cpu.trapInfo.tval = vaddr;
      cpu.trapInfo.tval2 = intr_deleg_S(EX_LGPF) ? cpu.execution_guide.htval: cpu.execution_guide.mtval2;
      longjmp_exception(EX_LGPF);
      return MEM_RET_FAIL;
    } else if(type == MEM_TYPE_WRITE && cpu.execution_guide.exception_num == EX_SGPF){
      if (force_raise_gpf_record(vaddr, type)) {
        return MEM_RET_OK;
      }

#ifdef CONFIG_GUIDED_TVAL
      if (vaddr != SELECT_DUT_INTR_TVAL_REG(EX_SGPF)) return MEM_RET_OK;
#endif
      ref_log_cpu("force raise SGPF");

      cpu.trapInfo.tval = vaddr;
      cpu.trapInfo.tval2 = intr_deleg_S(EX_SGPF) ? cpu.execution_guide.htval: cpu.execution_guide.mtval2;
      longjmp_exception(EX_SGPF);
      return MEM_RET_FAIL;
    }
  }
  return MEM_RET_OK;
}

#endif // CONFIG_RVH

#ifdef CONFIG_PMPTABLE_EXTENSION
static bool napot_decode(paddr_t addr, word_t pmpaddr) {
  word_t pmpaddr_start, pmpaddr_end;
  /* NAPOT decode method, learn from qemu */
  pmpaddr_start = (pmpaddr & (pmpaddr + 1)) << PMP_SHIFT;
  pmpaddr_end = (pmpaddr | (pmpaddr + 1)) << PMP_SHIFT;
  return ((pmpaddr_start <= addr && addr < pmpaddr_end) ? true : false);
}

static uint8_t pmp_address_match(paddr_t base, paddr_t addr, int len, word_t pmpaddr, uint8_t addr_mode) {
  /* start address and end address */
  paddr_t addr_s, addr_e;
  addr_s = addr;
  addr_e = addr + len;
  /* matched flag of start address and end address */
  uint8_t s_flag = 0;
  uint8_t e_flag = 0;

  /* TOR: use last pmpaddr(base) as floor, and current pmpaddr as roof*/
  if (addr_mode == PMP_TOR) {
    pmpaddr = pmpaddr << PMP_SHIFT;
    s_flag = (base <= addr_s && addr_s < pmpaddr ) ? 1 : 0;
    e_flag = (base <= addr_e && addr_e < pmpaddr) ? 1 : 0;
  }
  /* NA4: pmpaddr ~ (pmpaddr + 4) */
  else if (addr_mode == PMP_NA4) {
    pmpaddr = pmpaddr << PMP_SHIFT;
    s_flag = (pmpaddr <= addr_s && addr_s < (pmpaddr + (1 << PMP_SHIFT))) ? 1 : 0;
    e_flag = (pmpaddr <= addr_e && addr_e < (pmpaddr + (1 << PMP_SHIFT))) ? 1 : 0;
  }
  /* NAPOT: decode the NAPOT format pmpaddr */
  else if (addr_mode == PMP_NAPOT) {
    s_flag = napot_decode(addr_s, pmpaddr) ? 1 : 0;
    e_flag = napot_decode(addr_e, pmpaddr) ? 1 : 0;
  }
  return s_flag + e_flag;
}

bool pmpcfg_check_permission(uint8_t pmpcfg,int type,int out_mode) {
  if (type == MEM_TYPE_READ_EXEC) {
    return out_mode == MODE_M || ((pmpcfg & PMP_R) && (pmpcfg & PMP_X));
  }
  if (out_mode == MODE_M) {
    return true;
  }
  else {
    if (type == MEM_TYPE_READ || type == MEM_TYPE_IFETCH_READ
        || type == MEM_TYPE_WRITE_READ || type == MEM_TYPE_MATRIX_READ) {
      return pmpcfg & PMP_R;
    }
    else if (type == MEM_TYPE_WRITE || type == MEM_TYPE_MATRIX_WRITE)
      return pmpcfg & PMP_W;
    else if (type == MEM_TYPE_IFETCH)
      return pmpcfg & PMP_X;
    else {
      Log("Wrong memory access type: %d!", type);
      return false;
    }
  }
}

bool pmptable_check_permission(word_t offset, word_t root_table_base, int type, int out_mode) {
  if (out_mode == MODE_M) {
    return true;
  }
  else {
    uint64_t off1 = (offset >> 25) & 0x1ff;       /* root table offset */
    uint64_t off0 = (offset >> 16) & 0x1ff;       /* leaf table offset */
    uint8_t page_index = (offset >> 12) & 0xf;    /* page index */
    uint8_t perm = 0;                             /* permission, default no permission */

    uint64_t root_pte_addr = root_table_base + (off1 << 3);
    /*
     * Get root pte:
     * Use host_read instead of paddr_read, avoid nested call of isa_pmp_check_permission
     */
    uint64_t root_pte = host_read(guest_to_host(root_pte_addr), 8);

    /*
     * root_pte case(last 4 bits are 0001):
     * valid(last bit is 1) but no permission bit is set(other bit are all 0),
     * should check the leaf table to get permission.
     */
    if ((root_pte & 0x0f) == 1) {
      bool at_high = page_index % 2;
      int idx = page_index / 2;
      uint8_t leaf_pte = host_read(guest_to_host(((root_pte >> 5) << 12) + (off0 << 3)) + idx, 1);
      if (at_high) {
        perm = leaf_pte >> 4;
      }
      else {
        perm = leaf_pte & 0xf;
      }
    }
    /*
     * root_pte case(last 4 bits are xxx1):
     * valid(last bit is 1) and some permission bits are set(other bit are not all 0),
     * directly use the root pte to get permission.
     */
    else if ((root_pte & 0x1) == 1) {
      perm = (root_pte >> 1) & 0xf;
    }
    /*
     * root_pte case(last 4 bits are xxx0):
     * invaild(last bit is 0), directly return false.
     */
    else {
      return false;
    }

#define R_BIT 0x1
#define W_BIT 0x2
#define X_BIT 0x4
    /* Check permission */
    if (type == MEM_TYPE_READ_EXEC) {
      return (perm & R_BIT) && (perm & X_BIT);
    }
    if (type == MEM_TYPE_READ || type == MEM_TYPE_IFETCH_READ
        || type == MEM_TYPE_WRITE_READ || type == MEM_TYPE_MATRIX_READ) {
      return perm & R_BIT;
    }
    else if (type == MEM_TYPE_WRITE || type == MEM_TYPE_MATRIX_WRITE) {
      return perm & W_BIT;
    }
    else if (type == MEM_TYPE_IFETCH) {
      return perm & X_BIT;
    }
    else {
      Log("pmptable get wrong type of memory access!");
      return false;
    }
#undef R_BIT
#undef W_BIT
#undef X_BIT
  }
}
#endif

#ifdef CONFIG_RV_MBMC
bool isa_bmc_check_permission(paddr_t addr, int len, int type, int out_mode) {
  if (mbmc->BME == 0) {
    return true;
  }
  if (mbmc->CMODE == 1) {
    return true;
  }
  word_t bm_base = (mbmc->BMA) << 6;
  // word_t ppn = ((addr >> PGSHFT));
  word_t ppn = (addr >> (9 * pt_level + PGSHFT) << (9 * pt_level));
  bool is_bmc = (bitmap_read(bm_base + ppn / 8, MEM_TYPE_BM_READ, out_mode) >> (ppn % 8)) & 1;
  return !is_bmc;
}
#endif

// Privilege mode whose PMP and MPT permissions apply to an access.
// An out_mode other than MODE_M is already the effective mode.
static inline uint32_t get_protection_mode(int out_mode, bool ifetch) {
  if (out_mode != MODE_M) {
    return out_mode;
  }
#ifdef CONFIG_RVH
  // HLV, HLVX and HSV always act as though V=1 with the privilege mode in hstatus.SPVP,
  // also when they are executed in M-mode. MPRV does not affect them.
  if (hld_st && !ifetch) {
    return hstatus->spvp ? MODE_S : MODE_U;
  }
#endif
  return get_mprv() && !ifetch ? mstatus->mpp : cpu.mode;
}

#ifdef CONFIG_RV_MPT_CHECK
bool isa_mpt_check_permission(paddr_t addr, int len, int type, int out_mode) {
  uint8_t mpt_perm = 0;
  bool ifetch = (type == MEM_TYPE_IFETCH);
  int effective_mode = get_protection_mode(out_mode, ifetch);

  if (mmpt-> MODE == 0 || effective_mode == MODE_M) {
      Logtr("MPT disabled addr:%lx mptmode %d,outmode %d\n", addr, mmpt-> MODE,out_mode);
    return true;
  }

  paddr_t end_addr = addr + len - 1;
  bool address_out_of_range = len <= 0 || end_addr < addr;
  if (!address_out_of_range) {
    address_out_of_range = mmpt->MODE == 2
      ? ((addr >> 52) != 0 || (end_addr >> 52) != 0)
      : ((addr >> 43) != 0 || (end_addr >> 43) != 0);
  }
  if (address_out_of_range) {
    Log("MPT address out of range: addr:%lx mode:%d", addr, mmpt->MODE);
    return false;
  }

  Logtr("Mpt function called with addr:%lx mptmode %d,outmode %d\n", addr, mmpt-> MODE,out_mode);

  word_t mpt_base = (mmpt->PPN) << 12;
  uint64_t pn[4] = {
    (addr >> 16) & 0x1ff,   /* pn0 */
    (addr >> 25) & 0x1ff,   /* pn1 */
    (addr >> 34) & 0x1ff,   /* pn2 */
    (addr >> 43) & 0x1ff    /* pn3 */
  };
  uint64_t range_off[4] = {
    (addr >> 12) & 0xf,     /* range_off0 */
    (addr >> 21) & 0xf,     /* range_off1 */
    (addr >> 30) & 0xf,     /* range_off2 */
    (addr >> 39) & 0xf      /* range_off3 */
  };
  int level;
  if (mmpt->MODE == 2)
    level = 3;
  else
    level = 2;
  uint64_t mpte;
  while(1){
    uint64_t mpte_addr = mpt_base + (pn[level] << 3);
    if (!mpt_paddr_read(mpte_addr, PTE_SIZE, &mpte)) {
      Log("MPT walk read failed with addr: %lx", mpte_addr);
      return false;
    }
    bool v = (mpte & 0x1) != 0;
    bool l = (mpte & 0x2) != 0;
    bool res = ((mpte >> 2) & 0xff)==0 && ((mpte >> 62) & 0x1)==0;
    bool res_l= ((mpte >> 58) & 0x1f)==0;
    uint64_t data = ((mpte << 1) >> 1) >>10;

    if (!v || !res || (l && !res_l)) {
       Log("Mpt pagefault!");
       Logtr("mpte: %04lx, level: %d", (unsigned long)mpte,level);
       Logtr("mpt_base: %04lx, addr: %04lx, mpte_addr: %04lx", (unsigned long)mpt_base, (unsigned long)addr, (unsigned long)mpte_addr);
      return false;
    }
    if (!l && v) {
      mpt_base = data << 12;
      level--;
      if(level < 0) {
        Log("mpt l0 non leaf!");
        return false;
      }
      continue;
    }
    if (l && v) {
      mpt_perm = (data>>(range_off[level]*3)) & 0x7;
      Logtr("mpt walk result: mpt_data: %04lx, level: %04lx, mpt_perm: %d", (unsigned long)data, range_off[level], mpt_perm);
      break;
    }
  }


  #define R_BIT 0x1
  #define W_BIT 0x2
  #define X_BIT 0x4
    /* Check permission */
  bool return_val;
  if (type == MEM_TYPE_READ_EXEC) {
    return_val = (mpt_perm & R_BIT) && (mpt_perm & X_BIT);
  }
  else if (type == MEM_TYPE_READ || type == MEM_TYPE_IFETCH_READ || type == MEM_TYPE_WRITE_READ || type == MEM_TYPE_MATRIX_READ) {
    return_val= mpt_perm & R_BIT;
  }
  else if (type == MEM_TYPE_WRITE || type == MEM_TYPE_MATRIX_WRITE) {
    return_val= mpt_perm & W_BIT;
  }
  else if (type == MEM_TYPE_IFETCH) {
    return_val= mpt_perm & X_BIT;
  }
  else {
    Log("Mpttable get wrong type of memory access!");
    return false;
  }
  if(!return_val){
    Log("Permission check fail!");
    Logtr("mpt_base:%04lx, addr:%04lx, mpte:%04lx, perm:%04x", (unsigned long)mpt_base, (unsigned long)addr, (unsigned long)mpte,mpt_perm);
  }
  return return_val;
}
#endif

static bool pmp_check_permission_with_mode(paddr_t addr, int len, int type, uint32_t mode) {
  if (ref_is_fast()) return true;
#ifdef CONFIG_RV_PMP_CHECK
  if (CONFIG_RV_PMP_ACTIVE_NUM == 0) {
    return true;
  }

  uint8_t access_bit = permission_type_bit(type);
  if (access_bit != 0 && likely(access_within_granularity(addr, len, PMP_CACHE_PAGE_SHIFT))) {
    word_t page_tag = addr >> PMP_CACHE_PAGE_SHIFT;
    permission_cache_entry_t *cache = select_pmp_perm_cache(page_tag, mode);
    if (cache->generation == pmp_perm_generation &&
        cache->page_tag == page_tag &&
        cache->mode == mode &&
        (cache->valid_mask & access_bit)) {
      return (cache->allow_mask & access_bit) != 0;
    }
  }

  bool allowed = mode == MODE_M;

  for (int i = 0; i < CONFIG_RV_PMP_ACTIVE_NUM; i++) {
    protection_entry_cache_t *entry = &pmp_entry_cache[i];
    uint8_t cfg = entry->cfg;

    if (entry->active) {

      // Check each 4-byte sector of the access
      bool any_match = false;
      bool all_match = true;
      for (word_t offset = 0; offset < len; offset += 1 << PMP_SHIFT) {
        word_t cur_addr = addr + offset;
        bool napot_match = ((cur_addr ^ entry->tor) & entry->mask) == 0;
        bool tor_match = entry->lower <= cur_addr && cur_addr < entry->tor;
        bool match = entry->is_tor ? tor_match : napot_match;
        any_match |= match;
        all_match &= match;
      }
        // ref_log_cpu("PMP %d cfg:%02x pmpaddr:%016lx isna4:%d isnapot:%d istor:%d base:%016lx addr:%016lx any_match:%d",
        //     i, cfg, pmpaddr, is_na4, !is_na4 && !is_tor, is_tor, base, addr, any_match);
      if (any_match) {
        // If the PMP matches only a strict subset of the access, fail it
        if (!all_match) {
          // ref_log_cpu("PMP addr:0x%016lx len:%d type:%d mode:%d pass:false for not all match", addr, len, type, mode);
          allowed = false;
          goto out;
        }

        //   bool pass = (mode == MODE_M && !(cfg & PMP_L)) ||
        //       ((type == MEM_TYPE_READ || type == MEM_TYPE_IFETCH_READ ||
        //         type == MEM_TYPE_WRITE_READ) && (cfg & PMP_R)) ||
        //       (type == MEM_TYPE_WRITE && (cfg & PMP_W)) ||
        //       (type == MEM_TYPE_IFETCH && (cfg & PMP_X));
        //   ref_log_cpu("PMP %d cfg:%02x pmpaddr:%016lx addr:0x%016lx len:%d type:%d mode:%d pass:%s \n", i, cfg, pmpaddr, addr, len, type, mode,
        //       pass ? "true" : "false for permission denied");

        allowed =
          (mode == MODE_M && !(cfg & PMP_L)) ||
          (type == MEM_TYPE_READ_EXEC && (cfg & PMP_R) && (cfg & PMP_X)) ||
          ((type == MEM_TYPE_READ || type == MEM_TYPE_IFETCH_READ ||
            type == MEM_TYPE_WRITE_READ || type == MEM_TYPE_MATRIX_READ) && (cfg & PMP_R)) ||
          ((type == MEM_TYPE_WRITE || type == MEM_TYPE_MATRIX_WRITE) && (cfg & PMP_W)) ||
          (type == MEM_TYPE_IFETCH && (cfg & PMP_X));
        goto out;
      }
    }
  }

  //   if (mode != MODE_M) ref_log_cpu("PMP addr:0x%016lx len:%d type:%d mode:%d pass:%s", addr, len, type, mode,
  //   mode == MODE_M ? "true for mode m but no match" : "false for no match with less than M mode");

out:
  if (access_bit != 0 && likely(access_within_granularity(addr, len, PMP_CACHE_PAGE_SHIFT))) {
    word_t page_tag = addr >> PMP_CACHE_PAGE_SHIFT;
    permission_cache_entry_t *cache = select_pmp_perm_cache(page_tag, mode);
    if (cache->generation != pmp_perm_generation ||
        cache->page_tag != page_tag ||
        cache->mode != mode) {
      cache->generation = pmp_perm_generation;
      cache->page_tag = page_tag;
      cache->mode = mode;
      cache->valid_mask = 0;
      cache->allow_mask = 0;
    }
    cache->valid_mask |= access_bit;
    if (allowed) {
      cache->allow_mask |= access_bit;
    } else {
      cache->allow_mask &= ~access_bit;
    }
  }

  return allowed;

#endif

#ifdef CONFIG_PMPTABLE_EXTENSION
  if (CONFIG_RV_PMP_ACTIVE_NUM == 0) {
    return true;
  }
  int i = 0;
  word_t base = 0;
  for (i = 0; i < CONFIG_RV_PMP_ACTIVE_NUM; i++) {
    uint8_t pmpcfg = pmpcfg_from_index(i);
    word_t pmpaddr = pmpaddr_from_index(i);
    uint8_t addr_mode = pmpcfg & PMP_A;
    if (addr_mode) {
      int match_ret = 0;
      match_ret = pmp_address_match(base, addr, len, pmpaddr, addr_mode);
      /*
       * When match_ret == 1, means that only a part of addr is in a pmpaddr region
       * and it is illegal.
       */
      if (match_ret == 1) {
        Log("[ERROR] addr is illegal in pmpaddr match. pmpcfg[%d] = %#x", i, pmpcfg);
        return false;
      }
      /* Not matched */
      else if (match_ret == 0){
        continue;
      }
      /* Matched */
      else {
        /* Table-bit is enabled, get permission from pmptable */
        if (pmpcfg & PMP_T) {
          word_t offset = 0;
          if (addr_mode == PMP_TOR){
            offset = addr - base;
          }
          else {
            offset = addr - (pmpaddr << PMP_SHIFT);
          }
          word_t root_table_base = pmpaddr_from_index(i + 1) << 12;
          return pmptable_check_permission(offset, root_table_base, type, mode);
        }
        /* Table-bit is disable, get permission directly from pmpcfg reg */
        else {
          return pmpcfg_check_permission(pmpcfg, type, mode);
        }
      }
    }
    base = pmpaddr << PMP_SHIFT;
  }
  return true;
#endif

#ifndef CONFIG_RV_PMP_CHECK
#ifndef CONFIG_PMPTABLE_EXTENSION
  return true;
#endif
#endif
}

bool isa_pmp_check_permission(paddr_t addr, int len, int type, int out_mode) {
  bool ifetch = (type == MEM_TYPE_IFETCH);
  return pmp_check_permission_with_mode(addr, len, type, get_protection_mode(out_mode, ifetch));
}

#ifdef CONFIG_RV_MPT_CHECK
bool isa_pmp_check_permission_mmode(paddr_t addr, int len, int type) {
  return pmp_check_permission_with_mode(addr, len, type, MODE_M);
}
#endif

bool isa_pma_check_permission(paddr_t addr, int len, int type) {
  if (ref_is_fast()) return true;
#ifdef CONFIG_RV_PMA_CHECK
  if (CONFIG_RV_PMA_ACTIVE_NUM == 0) {
    return true;
  }

  uint8_t access_bit = permission_type_bit(type);
  if (access_bit != 0 && likely(access_within_granularity(addr, len, PMA_CACHE_PAGE_SHIFT))) {
    word_t page_tag = addr >> PMA_CACHE_PAGE_SHIFT;
    permission_cache_entry_t *cache = select_pma_perm_cache(page_tag);
    if (cache->generation == pma_perm_generation &&
        cache->page_tag == page_tag &&
        (cache->valid_mask & access_bit)) {
      return (cache->allow_mask & access_bit) != 0;
    }
  }

  bool allowed = false;

  for (int i = 0; i < CONFIG_RV_PMA_ACTIVE_NUM; i++) {
    protection_entry_cache_t *entry = &pma_entry_cache[i];
    uint8_t cfg = entry->cfg;

    if (entry->active) {

      // Check each 4-byte sector of the access
      bool any_match = false;
      bool all_match = true;
      for (word_t offset = 0; offset < len; offset += 1 << PMA_SHIFT) {
        word_t cur_addr = addr + offset;
        bool napot_match = ((cur_addr ^ entry->tor) & entry->mask) == 0;
        bool tor_match = entry->lower <= cur_addr && cur_addr < entry->tor;
        bool match = entry->is_tor ? tor_match : napot_match;
        any_match |= match;
        all_match &= match;
      }
      if (any_match) {
        if (!all_match) {
          allowed = false;
          goto out;
        }
        allowed =
          (type == MEM_TYPE_READ_EXEC && (cfg & PMA_R) && (cfg & PMA_X)) ||
          (type == MEM_TYPE_READ_ATOMIC && (cfg & PMA_R) && (cfg & PMA_T)) ||
          ((type == MEM_TYPE_READ || type == MEM_TYPE_IFETCH_READ ||
            type == MEM_TYPE_WRITE_READ || type == MEM_TYPE_MATRIX_READ) && (cfg & PMA_R)) ||
          ((type == MEM_TYPE_WRITE || type == MEM_TYPE_MATRIX_WRITE) && (cfg & PMA_W)) ||
          (type == MEM_TYPE_IFETCH && (cfg & PMA_X)) ||
          ((type == MEM_TYPE_READ || type == MEM_TYPE_WRITE ||
            type == MEM_TYPE_WRITE_READ || type == MEM_TYPE_MATRIX_READ || type == MEM_TYPE_MATRIX_WRITE) && (cfg & PMA_T)) ||
          ((type == MEM_TYPE_READ || type == MEM_TYPE_WRITE ||
            type == MEM_TYPE_WRITE_READ || type == MEM_TYPE_MATRIX_READ || type == MEM_TYPE_MATRIX_WRITE) && (cfg & PMA_C)) ;
        goto out;
      }
    }
  }

  // According to the RISC-V specification, for PMP (Physical Memory Protection)
  // checks, if an address does not match any PMP entry, the processor must then
  // check the current privilege mode. If the current mode is Machine mode (Mode M),
  // no exception is raised; otherwise, an access fault must be reported.
  // In contrast, for PMA (Physical Memory Attributes) checks, they are always
  // enforced, even in Machine mode. If an address does not match any PMA entry,
  // an access fault must be reported.

  // So should return false here (indicates that none of PMA entries were matched)
out:
  if (access_bit != 0 && likely(access_within_granularity(addr, len, PMA_CACHE_PAGE_SHIFT))) {
    word_t page_tag = addr >> PMA_CACHE_PAGE_SHIFT;
    permission_cache_entry_t *cache = select_pma_perm_cache(page_tag);
    if (cache->generation != pma_perm_generation || cache->page_tag != page_tag) {
      cache->generation = pma_perm_generation;
      cache->page_tag = page_tag;
      cache->valid_mask = 0;
      cache->allow_mask = 0;
    }
    cache->valid_mask |= access_bit;
    if (allowed) {
      cache->allow_mask |= access_bit;
    } else {
      cache->allow_mask &= ~access_bit;
    }
  }

  return allowed;
#endif

#ifndef CONFIG_RV_PMA_CHECK
  return true;
#endif
}
