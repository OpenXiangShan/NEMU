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
#include <cpu/cpu.h>
#include <cpu/difftest.h>
#include <memory/paddr.h>
#include <stdlib.h>
#include <math.h>
#include "../local-include/csr.h"
#include "../local-include/rtl.h"
#include "../local-include/intr.h"
#include "../local-include/trigger.h"
#include "../local-include/aia.h"

int update_mmu_state();
uint64_t get_htime();
uint64_t get_mtime();
void fp_set_dirty();
void fp_update_rm_cache(uint32_t rm);
void vp_set_dirty();
void mp_set_dirty();

inline word_t get_mip();
inline word_t mstatus_read();
inline word_t sstatus_read(bool vsreg_read, bool bare_read);

rtlreg_t csr_array[4096] = {};

#define T true
#define F false
#ifdef CONFIG_RVH
// [cpu.v][cpu.priv][csr priv]
bool access_table[2][4][4] = {
  {
    {T, F, F, F},
    {T, T, T, F},
    {F, F, F, F},
    {T, T, T, T}
  },
  {
    {T, F, F, F},
    {T, T, F, F},
    {F, F, F, F},
    {T, T, T, T},
  }
};
#else
// [cpu.priv][csr priv]
bool access_table[4][4] = {
  {T, F, F, F},
  {T, T, F, F},
  {F, F, F, F},
  {T, T, T, T}
};
#endif

#define CSRS_DEF(name, addr) \
  concat(name, _t)* const name = (concat(name, _t) *)&csr_array[addr];

MAP(CSRS, CSRS_DEF)

#ifndef CONFIG_RV_CSR_MSECCFG
mseccfg_t* const mseccfg = (mseccfg_t *)&csr_array[0x747];
#endif

#define CSRS_EXIST(name, addr) csr_exist[addr] = 1;
static bool csr_exist[4096] = {};
void init_csr() {
  MAP(CSRS, CSRS_EXIST)
  #ifdef CONFIG_RVH
  cpu.v = 0;
  #endif
};

#ifdef CONFIG_RV_SDTRIG
void init_trigger() {
  cpu.TM = (TriggerModule*) calloc(1, sizeof (TriggerModule));
  for (int i = 0; i < CONFIG_TRIGGER_NUM; i++){
    cpu.TM->triggers[i].tdata1.val = 0;
    cpu.TM->triggers[i].tdata1.common.type = TRIG_TYPE_DISABLE;
  }
  cpu.TM->mcontrol6_active_count = 0;
  cpu.TM->mcontrol6_state_dirty = false;
  cpu.TM->trap_action = TRIG_ACTION_NONE;
  trigger_action = TRIG_ACTION_NONE;
  triggered_tval = 0;
  tselect->val = 0;
  tinfo->val = 0
    IFDEF(CONFIG_TDATA1_MCONTROL, | (1 << TRIG_TYPE_MCONTROL))
    IFDEF(CONFIG_TDATA1_ICOUNT, | (1 << TRIG_TYPE_ICOUNT))
    IFDEF(CONFIG_TDATA1_ITRIGGER, | (1 << TRIG_TYPE_ITRIG))
    IFDEF(CONFIG_TDATA1_ETRIGGER, | (1 << TRIG_TYPE_ETRIG))
    IFDEF(CONFIG_TDATA1_MCONTROL6, | (1 << TRIG_TYPE_MCONTROL6));
  tinfo->version = 1;
}
#endif // CONFIG_RV_SDTRIG

#ifdef CONFIG_RV_IMSIC
void init_iprio() {
  init_aia_prio_idx();
  cpu.external_interrupt_select = false;
  cpu.MIprios  = (IpriosModule*) malloc(sizeof (IpriosModule));
  cpu.SIprios  = (IpriosModule*) malloc(sizeof (IpriosModule));
  cpu.VSIprios = (IpriosModule*) malloc(sizeof (IpriosModule));
  cpu.MIprios_rdata  = (IpriosModule*) malloc(sizeof (IpriosModule));
  cpu.SIprios_rdata  = (IpriosModule*) malloc(sizeof (IpriosModule));
  cpu.MIpriosSort  = (IpriosSort*) malloc(sizeof (IpriosSort));
  cpu.SIpriosSort  = (IpriosSort*) malloc(sizeof (IpriosSort));
  cpu.VSIpriosSort = (IpriosSort*) malloc(sizeof (IpriosSort));
  cpu.imsic_m = (ImsicFile*) calloc(1, sizeof(ImsicFile));
  cpu.imsic_s = (ImsicFile*) calloc(1, sizeof(ImsicFile));
#ifdef CONFIG_RVH
  cpu.imsic_guest = (ImsicFile*) calloc(CONFIG_GEILEN > 0 ? CONFIG_GEILEN : 1, sizeof(ImsicFile));
#endif
  for (int i = 0; i < IPRIO_NUM; i++) {
    cpu.MIprios->iprios[i].val = 0;
    cpu.SIprios->iprios[i].val = 0;
    cpu.VSIprios->iprios[i].val = 0;
    cpu.MIprios_rdata->iprios[i].val = 0;
    cpu.SIprios_rdata->iprios[i].val = 0;
  }
  for (int i = 0; i < IPRIO_ENABLE_NUM; i++) {
    cpu.MIpriosSort->ipriosEnable[i].enable = false;
    cpu.SIpriosSort->ipriosEnable[i].enable = false;
    cpu.VSIpriosSort->ipriosEnable[i].enable = false;
    cpu.MIpriosSort->ipriosEnable[i].isZero = false;
    cpu.SIpriosSort->ipriosEnable[i].isZero = false;
    cpu.VSIpriosSort->ipriosEnable[i].isZero = false;
    cpu.MIpriosSort->ipriosEnable[i].greaterThan255 = false;
    cpu.SIpriosSort->ipriosEnable[i].greaterThan255 = false;
    cpu.VSIpriosSort->ipriosEnable[i].greaterThan255 = false;
    cpu.MIpriosSort->ipriosEnable[i].priority = 0;
    cpu.SIpriosSort->ipriosEnable[i].priority = 0;
    cpu.VSIpriosSort->ipriosEnable[i].priority = 0;
  }
}
#endif

void init_custom_csr() {
  sbpctl->ubtb_enable = 1;
  sbpctl->btb_enable = 1;
  sbpctl->bim_enable = 1;
  sbpctl->tage_enable = 1;
  sbpctl->sc_enable = 1;
  sbpctl->ras_enable = 1;
  sbpctl->loop_enable = 1;

  spfctl->l1i_pf_enable = 1;
  spfctl->l2_pf_enable = 1;
  spfctl->l1d_pf_enable = 1;
  spfctl->l1d_pf_train_on_hit = 0;
  spfctl->l1d_pf_enable_agt = 1;
  spfctl->l1d_pf_enable_pht = 1;
  spfctl->l1d_pf_active_threshold = 12;
  spfctl->l1d_pf_active_stride = 30;
  spfctl->l1d_pf_enable_stride = 1;
  spfctl->l2_pf_store_only = 0;
  spfctl->l2_pf_recv_enable = 1;
  spfctl->l2_pf_pbop_enable = 1;
  spfctl->l2_pf_vbop_enable = 1;
  spfctl->l2_pf_tp_enable = 1;

  slvpredctl->lvpred_disable = 0;
  slvpredctl->no_spec_load = 0;
  slvpredctl->storeset_wait_store = 0;
  slvpredctl->storeset_no_fast_wakeup = 0;
  slvpredctl->lvpred_timeout = 3;

  smblockctl->sbuffer_timeout = 1<<20;
  smblockctl->sbuffer_threshold = 7;
  smblockctl->ldld_vio_check_enable = 1;
  smblockctl->soft_prefetch_enable = 1;
  smblockctl->cache_error_enable = 1;
  smblockctl->uncache_write_outstanding_enable = 0;
  smblockctl->hd_misalign_st_enable = 1;
  smblockctl->hd_misalign_ld_enable = 1;
  smblockctl->pf_refresh_enable = 1;

#ifdef CONFIG_RV_SVINVAL
  srnctl->fusion_enable = 1;
  srnctl->wfi_enable = 1;
  srnctl->high_density_rob_compression_enable = 1;
#endif // CONFIG_RV_SVINVAL

  mcorepwr->powerdown = 0;

  mflushpwr->flushl2 = 0;
  mflushpwr->l2flushed = 0;
}

#ifdef CONFIG_RV_PMA_CSR
void init_pma() {
  unsigned long long pmaConfigInit[CONFIG_RV_PMA_NUM][9] = {
    // base_addr,       range,             l, c, t, a, x, w, r
    {0,                0x1000000000000ULL, F, F, F, 3, F, F, F},
    {0x80000000000ULL, 0,                  F, T, T, 1, T, T, T},
    {0x80000000ULL,    0,                  F, F, F, 1, F, T, T},
    {0x3A000000ULL,    0,                  F, F, F, 1, F, F, F},
    {0x39002000ULL,    0,                  F, F, F, 1, F, T, T},
    {0x39000000ULL,    0,                  F, F, F, 1, F, T, T},
    {0x38022000ULL,    0,                  F, F, F, 1, F, T, T},
    {0x38021000ULL,    0,                  F, F, F, 1, T, T, T},
    {0x38020000ULL,    0,                  F, F, F, 1, F, T, T},
    {0x30050000ULL,    0,                  F, F, F, 1, F, T, T},
    {0x30010000ULL,    0,                  F, F, F, 1, F, T, T},
    {0x20000000ULL,    0,                  F, F, F, 1, T, T, T},
    {0x10000000ULL,    0,                  F, F, F, 1, F, T, T},
    {0},
    {0},
    {0},
  };

  PMAConfigModule* pmaconfigs = (PMAConfigModule *)malloc(sizeof (PMAConfigModule));
  for (int i = 0; i < CONFIG_RV_PMA_ACTIVE_NUM; i++) {
    pmaconfigs->pmaconfigs[i].base_addr = pmaConfigInit[CONFIG_RV_PMA_ACTIVE_NUM - 1 - i][0];
    pmaconfigs->pmaconfigs[i].range = pmaConfigInit[CONFIG_RV_PMA_ACTIVE_NUM - 1 - i][1];
    pmaconfigs->pmaconfigs[i].l = pmaConfigInit[CONFIG_RV_PMA_ACTIVE_NUM - 1 - i][2];
    pmaconfigs->pmaconfigs[i].c = pmaConfigInit[CONFIG_RV_PMA_ACTIVE_NUM - 1 - i][3];
    pmaconfigs->pmaconfigs[i].t = pmaConfigInit[CONFIG_RV_PMA_ACTIVE_NUM - 1 - i][4];
    pmaconfigs->pmaconfigs[i].a = pmaConfigInit[CONFIG_RV_PMA_ACTIVE_NUM - 1 - i][5];
    pmaconfigs->pmaconfigs[i].x = pmaConfigInit[CONFIG_RV_PMA_ACTIVE_NUM - 1 - i][6];
    pmaconfigs->pmaconfigs[i].w = pmaConfigInit[CONFIG_RV_PMA_ACTIVE_NUM - 1 - i][7];
    pmaconfigs->pmaconfigs[i].r = pmaConfigInit[CONFIG_RV_PMA_ACTIVE_NUM - 1 - i][8];
  }

  // set pmacfg init value
  for (int i = 0; i < CONFIG_RV_PMA_ACTIVE_NUM; i++) {
    int pmaCfgIdx = CSR_PMACFG_BASE + i/8*2;
    uint64_t pmaCfgOld = *(uint64_t *)&csr_array[pmaCfgIdx];

    pmaCfgOld |= ((pmaconfigs->pmaconfigs[i].l & 0x1) << (8*(i%8) + 7)) |
                 ((pmaconfigs->pmaconfigs[i].c & 0x1) << (8*(i%8) + 6)) |
                 ((pmaconfigs->pmaconfigs[i].t & 0x1) << (8*(i%8) + 5)) |
                 ((pmaconfigs->pmaconfigs[i].a & 0x3) << (8*(i%8) + 3)) |
                 ((pmaconfigs->pmaconfigs[i].x & 0x1) << (8*(i%8) + 2)) |
                 ((pmaconfigs->pmaconfigs[i].w & 0x1) << (8*(i%8) + 1)) |
                 ((pmaconfigs->pmaconfigs[i].r & 0x1) << (8*(i%8)));

    word_t *pmaCfg = &csr_array[pmaCfgIdx];
    *pmaCfg = pmaCfgOld;
  }

  // set pmaaddr init value
  for (int i = 0; i < CONFIG_RV_PMA_ACTIVE_NUM; i++) {
    int pmaAddrIdx = CSR_PMAADDR_BASE + i;
    uint64_t addr = 0;
    uint64_t baseAddr = pmaconfigs->pmaconfigs[i].base_addr;
    uint64_t range = pmaconfigs->pmaconfigs[i].range;
    uint64_t a = pmaconfigs->pmaconfigs[i].a & 0x3;
    if (a < 2) {
      addr = baseAddr >> 2;
    } else {
      int platformGrainBytes = 1 << (int)ceil(log2(4*1024)); // 4KB, a normal page
      Assert(baseAddr % platformGrainBytes == 0, "base=%lx", baseAddr);
      Assert(range    % platformGrainBytes == 0, "range=%lx", range);
      addr = (baseAddr + ((range >> 1) - 1)) >> PMA_SHIFT;
    }

    word_t *pmaCfg = &csr_array[pmaAddrIdx];
    *pmaCfg = addr;
  }
}
#endif // CONFIG_RV_PMA_CSR
#undef T
#undef F

// check s/h/mcounteren for counters, throw exception if counter is not enabled.
// also check h/mcounteren h/menvcfg for sstc
static inline bool csr_counter_enable_check(uint32_t addr) {
  bool has_vi = false;
  int count_bit = 1 << (addr - 0xC00);
  bool is_sstc_csr = MUXDEF(CONFIG_RV_SSTC, (addr == CSR_STIMECMP) || (addr == CSR_VSTIMECMP), 0);

  if (is_sstc_csr) {
      count_bit = 1 << 1; // counteren.TM
  }

  // priv-mode & counter-enable -> exception-type
  // | MODE         | VU    | VS    | U     | S/HS  | M     |
  // | ~mcounteren  | EX_II | EX_II | EX_II | EX_II | OK    | (counters & s/vstimecmp)
  // | ~hcounteren  | EX_VI | EX_VI | OK    | OK    | OK    | (counters & stimecmp)
  // | ~scounteren  | EX_VI | OK    | EX_II | OK    | OK    | (counters)
  // When menvcfg.STCE is zero, an attempt to access stimecmp when non-Mmode raises II.
  // When henvcfg.STCE is zero, an attempt to access stimecmp (really vstimecmp) when V=1 raises VI.
  if (cpu.mode < MODE_M && (!(count_bit & mcounteren->val) || (addr == CSR_STIMECMP && !menvcfg->stce))) {
    Logti("Illegal CSR accessing (0x%X): the bit in mcounteren is not set", addr);
    longjmp_exception(EX_II);
  }

  #ifdef CONFIG_RVH
    if (cpu.v && (!(count_bit & hcounteren->val) || (addr == CSR_STIMECMP && !henvcfg->stce))) {
      Logti("Illegal CSR accessing (0x%X): the bit in hcounteren is not set", addr);
      has_vi = true;
    }
  #endif // CONFIG_RVH

  if (cpu.mode < MODE_S && !(count_bit & scounteren->val) && !is_sstc_csr) {
    Logti("Illegal CSR accessing (0x%X): the bit in scounteren is not set", addr);
    if (MUXDEF(CONFIG_RVH, cpu.v, 0)) {
       has_vi = true;
    } else {
      longjmp_exception(EX_II);
    }
  }

  return has_vi;
}

static inline bool is_U_custom_csr(uint32_t addr) {
  return (addr >= 0x800 && addr <= 0x8ff) ||
         (addr >= 0xcc0 && addr <= 0xcff);
}

static inline bool is_S_custom_csr(uint32_t addr) {
  return (addr >= 0x5c0 && addr <= 0x5ff) ||
         (addr >= 0x9c0 && addr <= 0x9ff) ||
         (addr >= 0xdc0 && addr <= 0xdff);
}

static inline bool is_H_custom_csr(uint32_t addr) {
  return (addr >= 0x6c0 && addr <= 0x6ff) ||
         (addr >= 0xac0 && addr <= 0xaff) ||
         (addr >= 0xec0 && addr <= 0xeff);
}

__attribute__((unused))
static inline bool is_M_custom_csr(uint32_t addr) {
  return (addr >= 0x7c0 && addr <= 0x7ff) ||
         (addr >= 0xbc0 && addr <= 0xbff) ||
         (addr >= 0xfc0 && addr <= 0xfff);
}

static inline bool csr_normal_permit_check(uint32_t addr) {
  bool has_vi = false;
  assert(addr < 4096);
  // Attempts to access a non-existent CSR raise an illegal instruction exception.
  if(!csr_exist[addr]) {
    MUXDEF(CONFIG_PANIC_ON_UNIMP_CSR, panic("[NEMU] unimplemented CSR 0x%x", addr), longjmp_exception(EX_II));
  }

  // We currently only support S-mode CSRs
  // VS access Custom csr will cause EX_II when Smstateen is not supported
  #ifndef CONFIG_RV_SMSTATEEN
  #ifdef CONFIG_RVH
  if(cpu.v && cpu.mode == MODE_S && is_S_custom_csr(addr)){
    longjmp_exception(EX_II);
  }
  #endif // CONFIG_RVH
  #endif // CONFIG_RV_SMSTATEEN

  // M/HS/VS/HU/VU access debug csr will cause EX_II
  bool isDebugReg = BITS(addr, 11, 4) == 0x7b; // addr(11,4)
  if(isDebugReg)
    longjmp_exception(EX_II);

  // Attempts to access a CSR without appropriate privilege level
  int csr_priv = BITS(addr, 9, 8); // get csr priv from csr addr
#ifdef CONFIG_RVH
  bool check_pass = access_table[cpu.v][cpu.mode][csr_priv];
#else
  bool check_pass = access_table[cpu.mode][csr_priv];
#endif  // CONFIG_RVH
  if (!check_pass) {
    if (MUXDEF(CONFIG_RVH, cpu.v && csr_priv != MODE_M, 0)) {
        has_vi = true;
    } else {
      longjmp_exception(EX_II);
    }
  }
  return has_vi;
}

static inline bool csr_readonly_permit_check(uint32_t addr, bool is_write) {
  // any mode write read-only csr will cause EX_II
  if (is_write && BITS(addr, 11, 10) == 0x3) {
    longjmp_exception(EX_II);
  }
  return false;
}

static inline word_t* csr_decode(uint32_t addr) {
  assert(addr < 4096);
  // Now we check if CSR is implemented / legal to access in csr_normal_permit_check()
  // Assert(csr_exist[addr], "unimplemented CSR 0x%x at pc = " FMT_WORD, addr, cpu.pc);

  return &csr_array[addr];
}

// WPRI, SXL, UXL cannot be written

// base mstatus wmask
#define MSTATUS_WMASK_BASE (0x7e19aaUL)

// FS
#if !defined(CONFIG_FPU_NONE) || defined(CONFIG_RV_MSTATUS_FS_WRITABLE)
#define MSTATUS_WMASK_FS (0x3UL << 13)
#else
#define MSTATUS_WMASK_FS 0x0
#endif

// rvh fields of mstatus
#if defined(CONFIG_RVH)
#define MSTATUS_WMASK_RVH (3UL << 38)
#else
#define MSTATUS_WMASK_RVH 0
#endif

// rvv fields of mstatus
#if defined(CONFIG_RVV)
#define MSTATUS_WMASK_RVV (3UL << 9)
#else
#define MSTATUS_WMASK_RVV 0
#endif

// ame fields of mstatus
#if defined(CONFIG_RV_AME)
#define MSTATUS_WMASK_RV_AME (3UL << 25)
#else
#define MSTATUS_WMASK_RV_AME 0
#endif

#define MSTATUS_WMASK_MDT MUXDEF(CONFIG_RV_SMDBLTRP, (0X1UL << 42), 0)
#define MSTATUS_WMASK_SDT MUXDEF(CONFIG_RV_SSDBLTRP, (0x1UL << 24), 0)
#define MSTATUS_WMASK_SPELP MUXDEF(CONFIG_RV_CFI, (0x1UL << 23), 0)
#define MSTATUS_WMASK_MPELP MUXDEF(CONFIG_RV_CFI, (0x1UL << 41), 0)

// final mstatus wmask: dependent of the ISA extensions
#define MSTATUS_WMASK (    \
  MSTATUS_WMASK_BASE     | \
  MSTATUS_WMASK_FS       | \
  MSTATUS_WMASK_RVH      | \
  MSTATUS_WMASK_RVV      | \
  MSTATUS_WMASK_RV_AME | \
  MSTATUS_WMASK_MDT      | \
  MSTATUS_WMASK_SDT      | \
  MSTATUS_WMASK_SPELP    | \
  MSTATUS_WMASK_MPELP      \
)

#define MSTATUS_RMASK_UBE 0X1UL << 6
// when harts without additional user extensions require new state XS read-only zero
#define MSTATUS_RMASK_XS  0X3UL << 15
#define MSTATUS_RMASK_UXL 0X3UL << 32
#define MSTATUS_RMASK_SXL 0X3UL << 34
#define MSTATUS_RMASK_SBE 0X1UL << 36
#define MSTATUS_RMASK_MBE 0X1UL << 37

#define MSTATUS_RMASK (   \
  MSTATUS_WMASK         | \
  MSTATUS_RMASK_UBE     | \
  MSTATUS_RMASK_XS      | \
  MSTATUS_RMASK_UXL     | \
  MSTATUS_RMASK_SXL     | \
  MSTATUS_RMASK_SBE     | \
  MSTATUS_RMASK_MBE       \
)

// wmask of sstatus is given by masking the valid fields in sstatus
#define SSTATUS_WMASK (MSTATUS_WMASK & SSTATUS_RMASK)

// hstatus wmask
#define HSTATUS_WMASK_GVA     (0x1UL << 6)
#define HSTATUS_WMASK_SPV     (0x1UL << 7)
#define HSTATUS_WMASK_SPVP    (0x1UL << 8)
#define HSTATUS_WMASK_HU      (0x1UL << 9)
#define HSTATUS_WMASK_VGEIN   (0x3fUL << 12)
#define HSTATUS_WMASK_VTVM    (0x1UL << 20)
#define HSTATUS_WMASK_VTM     (0x1UL << 21)
#define HSTATUS_WMASK_VTSR    (0x1UL << 22)
#define HSTATUS_WMASK_HUPMM   MUXDEF(CONFIG_RV_SSNPM, HSTATUS_HUPMM, 0)

#define HSTATUS_WMASK (   \
  HSTATUS_WMASK_GVA     | \
  HSTATUS_WMASK_SPV     | \
  HSTATUS_WMASK_SPVP    | \
  HSTATUS_WMASK_HU      | \
  HSTATUS_WMASK_VGEIN   | \
  HSTATUS_WMASK_VTVM    | \
  HSTATUS_WMASK_VTM     | \
  HSTATUS_WMASK_VTSR    | \
  HSTATUS_WMASK_HUPMM     \
)

#define MENVCFG_RMASK_STCE    (0x1UL << 63)
#define MENVCFG_RMASK_PBMTE   (0x1UL << 62)
#define MENVCFG_RMASK_CDE     (0x1UL << 60)
#define MENVCFG_RMASK_DTE     (0x1UL << 59)
#define MENVCFG_RMASK_CBZE    (0x1UL << 7)
#define MENVCFG_RMASK_CBCFE   (0x1UL << 6)
#define MENVCFG_RMASK_CBIE    (0x3UL << 4)
#define MENVCFG_RMASK_LPE     MUXDEF(CONFIG_RV_CFI, (0x1UL << 2), 0)
#define MENVCFG_RMASK_SSE     MUXDEF(CONFIG_RV_CFI, (0x1UL << 3), 0)
#define MENVCFG_RMASK_PMM     MENVCFG_PMM
#define MENVCFG_RMASK (   \
  MENVCFG_RMASK_STCE    | \
  MENVCFG_RMASK_PBMTE   | \
  MENVCFG_RMASK_CDE     | \
  MENVCFG_RMASK_DTE     | \
  MENVCFG_RMASK_CBZE    | \
  MENVCFG_RMASK_CBCFE   | \
  MENVCFG_RMASK_CBIE    | \
  MENVCFG_RMASK_LPE     | \
  MENVCFG_RMASK_SSE     | \
  MENVCFG_RMASK_PMM       \
)

#define MENVCFG_WMASK_STCE    MUXDEF(CONFIG_RV_SSTC, MENVCFG_RMASK_STCE, 0)
#define MENVCFG_WMASK_PBMTE   MUXDEF(CONFIG_RV_SVPBMT, MENVCFG_RMASK_PBMTE, 0)
#define MENVCFG_WMASK_CDE     MUXDEF(CONFIG_RV_SMCDELEG, MENVCFG_RMASK_CDE, 0)
#define MENVCFG_WMASK_DTE     MUXDEF(CONFIG_RV_SSDBLTRP, MENVCFG_RMASK_DTE, 0)
#define MENVCFG_WMASK_CBZE    MUXDEF(CONFIG_RV_CBO, MENVCFG_RMASK_CBZE, 0)
#define MENVCFG_WMASK_CBCFE   MUXDEF(CONFIG_RV_CBO, MENVCFG_RMASK_CBCFE, 0)
#define MENVCFG_WMASK_CBIE    MUXDEF(CONFIG_RV_CBO, MENVCFG_RMASK_CBIE, 0)
#define MENVCFG_WMASK_LPE     MENVCFG_RMASK_LPE
#define MENVCFG_WMASK_SSE     MENVCFG_RMASK_SSE
#define MENVCFG_WMASK_PMM     MUXDEF(CONFIG_RV_SMNPM, MENVCFG_RMASK_PMM, 0)
#define MENVCFG_WMASK (    \
  MENVCFG_WMASK_STCE     | \
  MENVCFG_WMASK_PBMTE    | \
  MENVCFG_WMASK_CDE      | \
  MENVCFG_WMASK_DTE      | \
  MENVCFG_WMASK_CBZE     | \
  MENVCFG_WMASK_CBCFE    | \
  MENVCFG_WMASK_CBIE     | \
  MENVCFG_WMASK_LPE      | \
  MENVCFG_WMASK_SSE      | \
  MENVCFG_WMASK_PMM        \
)

#define SENVCFG_WMASK_SSE     MENVCFG_WMASK_SSE
#define SENVCFG_WMASK_PMM     MUXDEF(CONFIG_RV_SSNPM, SENVCFG_PMM, 0)
#define SENVCFG_WMASK (    \
  MENVCFG_WMASK_CBZE     | \
  MENVCFG_WMASK_CBCFE    | \
  MENVCFG_WMASK_CBIE     | \
  MENVCFG_WMASK_LPE      | \
  SENVCFG_WMASK_SSE      | \
  SENVCFG_WMASK_PMM        \
)

#define HENVCFG_WMASK_SSE     MENVCFG_WMASK_SSE
#define HENVCFG_WMASK_PMM     MUXDEF(CONFIG_RV_SSNPM, HENVCFG_PMM, 0)
#define HENVCFG_WMASK (    \
  MENVCFG_WMASK_STCE     | \
  MENVCFG_WMASK_PBMTE    | \
  MENVCFG_WMASK_DTE      | \
  MENVCFG_WMASK_CBZE     | \
  MENVCFG_WMASK_CBCFE    | \
  MENVCFG_WMASK_CBIE     | \
  MENVCFG_WMASK_LPE      | \
  HENVCFG_WMASK_SSE      | \
  HENVCFG_WMASK_PMM        \
)

#define MSECCFG_WMASK_PMM     MUXDEF(CONFIG_RV_SMMPM, MSECCFG_PMM, 0)
#define MSECCFG_WMASK_MLPE    MUXDEF(CONFIG_RV_CFI, (0x1UL << 10), 0)
#define MSECCFG_WMASK (    \
  MSECCFG_WMASK_PMM      | \
  MSECCFG_WMASK_MLPE       \
)

/* CY/TM/IR stay WARL even if the unprivileged CSRs are omitted, so
 * M-mode firmware can trap-and-emulate them (especially time). */
#define COUNTEREN_ZICNTR_MASK (0x7UL)

#ifdef CONFIG_RV_ZIHPM
  #define COUNTEREN_ZIHPM_MASK (0xfffffff8UL)
#else // CONFIG_RV_ZIHPM
  #define COUNTEREN_ZIHPM_MASK (0x0)
#endif // CONFIG_RV_ZIHPM

#define COUNTEREN_MASK (COUNTEREN_ZICNTR_MASK | COUNTEREN_ZIHPM_MASK)

#ifdef CONFIG_RV_MBMC
#define MBMC_BME_SHIFT 2
#define MBMC_BME (1UL << MBMC_BME_SHIFT)
#endif

#ifdef CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR
  #define MCOUNTINHIBIT_CNTR_MASK (0x5UL)
#else // CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR
  #define MCOUNTINHIBIT_CNTR_MASK (0x0)
#endif // CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR

#ifdef CONFIG_RV_CSR_MCOUNTINHIBIT_HPM
  #define MCOUNTINHIBIT_HPM_MASK (0xFFFFFFF8UL)
#else // CONFIG_RV_CSR_MCOUNTINHIBIT_HPM
  #define MCOUNTINHIBIT_HPM_MASK (0x0)
#endif // CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR

#define MCOUNTINHIBIT_MASK (MCOUNTINHIBIT_CNTR_MASK | MCOUNTINHIBIT_HPM_MASK)

#define LCOFI MUXDEF(CONFIG_RV_SSCOFPMF, (1 << IRQ_LCOF), 0)
#define LCI MUXDEF(CONFIG_RV_AIA, MUXDEF(CONFIG_RV_SMCDELEG, LCI_MASK, LCI_EXCLUDE_LCOFI_MASK), 0)
#define LCI_BEGIN MUXDEF(CONFIG_RV_SMCDELEG, 13, 14)

#ifdef CONFIG_RVH
#define HVIP_MASK     (VSI_MASK | LCI)
#define HIP_RMASK     (MIP_VSTIP | MIP_VSEIP | MIP_SGEIP)
#define HIP_WMASK     MIP_VSSIP
#define HIE_RMASK     HSI_MASK
#define HIE_WMASK     HSI_MASK
#define HGEIE_MASK    ((1ULL << (1 + MUXDEF(CONFIG_RV_IMSIC, CONFIG_GEILEN, 0))) - 2) // bit 0 is read-only zero
#define HGEIP_MASK    HGEIE_MASK
#define HIDELEG_MASK  (VSI_MASK | MUXDEF(CONFIG_RV_SHLCOFIDELEG, MIP_LCOFIP, 0))
#define HEDELEG_MASK  ((1 << EX_IAM) | \
                       (1 << EX_IAF) | \
                       (1 << EX_II ) | \
                       (1 << EX_BP ) | \
                       (1 << EX_LAM) | \
                       (1 << EX_LAF) | \
                       (1 << EX_SAM) | \
                       (1 << EX_SAF) | \
                       (1 << EX_ECU) | \
                       (1 << EX_IPF) | \
                       (1 << EX_LPF) | \
                       (1 << EX_SPF) | \
                       (1 << EX_SWC) | \
                       (1 << EX_HWE))
#endif

#ifdef CONFIG_RV_IMSIC
static inline ImsicFile* imsic_guest_file(void) {
#ifdef CONFIG_RVH
  if (hstatus->vgein == 0 || hstatus->vgein > CONFIG_GEILEN) {
    return NULL;
  }
  return &cpu.imsic_guest[hstatus->vgein - 1];
#else
  return NULL;
#endif
}

static inline uint64_t imsic_indirect_read(ImsicFile *file, uint64_t iselect) {
#ifdef CONFIG_SHARE
  // Shared mode takes external interrupt state from the DUT; there is no
  // difftest interface for the full eip/eie arrays, so keep the existing
  // read-as-zero behavior for indirect interrupt-file registers.
  (void)file;
  (void)iselect;
  return 0;
#else
  if (file == NULL) {
    return 0;
  }
  if (iselect == 0x70) {
    return file->eidelivery;
  }
  if (iselect == 0x72) {
    return file->eithreshold;
  }
  if (iselect >= 0x80 && iselect <= 0xBF && !(iselect & 1)) {
    return ((iselect - 0x80) >> 1) == 0 ? (file->eip & ~1ULL) : 0;
  }
  if (iselect >= 0xC0 && iselect <= 0xFF && !(iselect & 1)) {
    return ((iselect - 0xC0) >> 1) == 0 ? (file->eie & ~1ULL) : 0;
  }
  return 0;
#endif
}

static inline void imsic_indirect_write(ImsicFile *file, uint64_t iselect, uint64_t val) {
#ifdef CONFIG_SHARE
  // See imsic_indirect_read(): the DUT owns the interrupt-file state in
  // shared mode, and the current difftest interface does not expose eip/eie.
  (void)file;
  (void)iselect;
  (void)val;
  return;
#else
  if (file == NULL) {
    return;
  }
  if (iselect == 0x70) {
    // WARL: support 0 and 1; map all other written values to 0.
    file->eidelivery = (val == 1) ? 1 : 0;
  } else if (iselect == 0x72) {
    // WLRL: legal values are 0..IMSIC_MAX_ID.
    file->eithreshold = (val <= IMSIC_MAX_ID) ? val : IMSIC_MAX_ID;
  } else if (iselect >= 0x80 && iselect <= 0xBF && !(iselect & 1)) {
    if (((iselect - 0x80) >> 1) == 0) {
      file->eip = val & ~1ULL;
    }
  } else if (iselect >= 0xC0 && iselect <= 0xFF && !(iselect & 1)) {
    if (((iselect - 0xC0) >> 1) == 0) {
      file->eie = val & ~1ULL;
    }
  }
#endif
}

static inline uint64_t imsic_file_topei(const ImsicFile *file) {
  if (file == NULL) {
    return 0;
  }
  uint64_t eligible = file->eip & file->eie & ~1ULL;
  if (file->eithreshold != 0) {
    uint64_t limit = file->eithreshold;
    uint64_t mask = (limit >= 64) ? ~0ULL : ((1ULL << limit) - 1);
    eligible &= mask;
  }
  if (eligible == 0) {
    return 0;
  }
  uint64_t id = __builtin_ctzll(eligible);
  return (id << 16) | id;
}

static inline bool imsic_file_output(const ImsicFile *file) {
  return file != NULL && file->eidelivery == 1 && imsic_file_topei(file) != 0;
}

static inline bool imsic_m_irq_pending(void) {
#ifdef CONFIG_SHARE
  return false;
#else
  return imsic_file_output(cpu.imsic_m);
#endif
}

static inline bool imsic_s_irq_pending(void) {
#ifdef CONFIG_SHARE
  return false;
#else
  return imsic_file_output(cpu.imsic_s);
#endif
}

static inline bool imsic_guest_vseip_pending(void) {
#ifdef CONFIG_SHARE
  return false;
#else
  return imsic_file_output(imsic_guest_file());
#endif
}

#ifdef CONFIG_RVH
static inline word_t get_hgeip(void) {
  word_t val = hgeip->val;
#ifndef CONFIG_SHARE
  for (int g = 1; g <= CONFIG_GEILEN; g++) {
    if (imsic_file_output(&cpu.imsic_guest[g - 1])) {
      val |= 1ULL << g;
    }
  }
#endif
  return val & HGEIP_MASK;
}
#endif // CONFIG_RVH

static inline uint64_t imsic_read_topei(const ImsicFile *file, uint64_t old_value) {
#ifdef CONFIG_SHARE
  (void)file;
  return old_value;
#else
  (void)old_value;
  return imsic_file_topei(file);
#endif
}

static inline void imsic_claim_topei(ImsicFile *file, uint64_t topei) {
#ifdef CONFIG_SHARE
  // The DUT owns interrupt-file pending state in shared mode.
  (void)file;
  (void)topei;
  return;
#else
  if (file == NULL || topei == 0) {
    return;
  }
  uint64_t id = (topei >> 16) & 0xfff;
  if (id >= 1 && id <= IMSIC_MAX_ID) {
    file->eip &= ~(1ULL << id);
  }
#endif
}
#endif // CONFIG_RV_IMSIC

#define MEDELEG_MASK (MUXDEF(CONFIG_RV_MEDELEG_IAM, (1 << EX_IAM), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_IAF, (1 << EX_IAF), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_II, (1 << EX_II), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_BP, (1 << EX_BP), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_LAM, (1 << EX_LAM), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_LAF, (1 << EX_LAF), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_SAM, (1 << EX_SAM), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_SAF, (1 << EX_SAF), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_ECU, (1 << EX_ECU), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_ECS, (1 << EX_ECS), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_ECVS, (1 << EX_ECVS), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_IPF, (1 << EX_IPF), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_LPF, (1 << EX_LPF), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_SPF, (1 << EX_SPF), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_SWC, (1 << EX_SWC), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_HWE, (1 << EX_HWE), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_IGPF, (1 << EX_IGPF), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_LGPF, (1 << EX_LGPF), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_VI, (1 << EX_VI), 0) | \
                     MUXDEF(CONFIG_RV_MEDELEG_SGPF, (1 << EX_SGPF), 0))

#define MIDELEG_WMASK_SSI (1 << IRQ_S_SOFT)
#define MIDELEG_WMASK_STI (1 << IRQ_S_TIMER)
#define MIDELEG_WMASK_SEI (1 << IRQ_S_EXT)
#define MIDELEG_WMASK_LCOFI MUXDEF(CONFIG_RV_SSCOFPMF, (1 << IRQ_LCOF), 0)
#define MIDELEG_WMASK ( MIDELEG_WMASK_SSI | \
                        MIDELEG_WMASK_STI | \
                        MIDELEG_WMASK_SEI | \
                        MIDELEG_WMASK_LCOFI)

#define MIE_MASK_BASE 0xaaa
#define MIP_MASK_BASE (1 << IRQ_S_SOFT)
#ifdef CONFIG_RVH
#define MIE_MASK_H ((1 << IRQ_VS_SOFT) | (1 << IRQ_VS_TIMER) | (1 << IRQ_VS_EXT) | (1 << IRQ_COP))
#define MIP_MASK_H MIP_VSSIP
#else
#define MIE_MASK_H 0
#define MIP_MASK_H 0
#endif // CONFIG_RVH

#define SIE_MASK_BASE (0x222 & mideleg->val)
#define SIP_MASK ((0x222 | LCOFI) & mideleg->val)
#define SIP_WMASK_S 0x2
#define MTIE_MASK (1 << IRQ_M_TIMER)

// sie
#define SIE_LCOFI_MASK_MIE (mideleg->val & LCOFI)

// mvien
#define MVIEN_MASK (LCI | (1 << IRQ_S_EXT) | (1 << IRQ_S_SOFT))
// hvien
#define HVIEN_MASK LCI

// mvip
#define MVIP_MASK LCI

#define FFLAGS_MASK 0x1f
#define FRM_MASK 0x07
#define FCSR_MASK 0xff
#define SATP_SV39_MASK 0xf000000000000000ULL

#define SCOUNTOVF_WMASK 0xfffffff8ULL

// context
#define MCONTEXT_MASK    0x00003fffULL
#define SCONTEXT_MASK    0xffffffffULL

#ifdef CONFIG_RV_SDTRIG
static inline word_t legalize_tdata3(word_t src, word_t old) {
  tdata3_t in = *(tdata3_t *)&src;
  tdata3_t out = *(tdata3_t *)&old;

  if (in.sselect <= 2) {
    out.sselect = in.sselect;
  }
  out.svalue = in.svalue;
  out.sbytemask = in.sbytemask;
  out.mhvalue = in.mhvalue;

  switch (in.mhselect) {
    case 0:
#ifdef CONFIG_RVH
    case 1:
    case 2:
    case 5:
    case 6:
#endif
    case 4:
      out.mhselect = in.mhselect;
      break;
    default:
      break;
  }

  return out.val;
}
#endif // CONFIG_RV_SDTRIG

#define MSTATEEN0_IMSIC 0x0400000000000000
#define MSTATEEN0_WMASK (                           \
  MSTATEEN_HSTATEEN                               | \
  MSTATEEN0_HENVCFG                               | \
  MUXDEF(CONFIG_RV_SMCSRIND, MSTATEEN0_CSRIND, 0) | \
  MUXDEF(CONFIG_RV_AIA, MSTATEEN0_AIA, 0)         | \
  MUXDEF(CONFIG_RV_IMSIC, MSTATEEN0_IMSIC, 0)     | \
  MSTATEEN0_HCONTEXT                              | \
  MSTATEEN0_CS                                      \
)
#define HSTATEEN0_WMASK MSTATEEN0_WMASK
#define SSTATEEN0_WMASK SSTATEEN0_CS

#define MSTATEENX_WMASK MSTATEEN_HSTATEEN
#define HSTATEENX_WMASK MSTATEENX_WMASK
#define SSTATEENX_WMASK 0x0

#ifdef CONFIG_RV_SMSTATEEN
void init_smstateen() {
  mstateen0->val = 0;
  mstateen1->val = 0;
  mstateen2->val = 0;
  mstateen3->val = 0;
#if defined(CONFIG_RV_AIA) && !defined(CONFIG_RV_SMCSRIND)
  mstateen0->val |= MSTATEEN0_CSRIND;
  IFDEF(CONFIG_RVH, hstateen0->val |= MSTATEEN0_CSRIND);
#endif
}
#endif // CONFIG_RV_SMSTATEEN

#define MHPMEVENT_WMASK_OF      (0x1UL   << 63)
#define MHPMEVENT_WMASK_MINH    (0x1UL   << 62)
#define MHPMEVENT_WMASK_SINH    (0x1UL   << 61)
#define MHPMEVENT_WMASK_UINH    (0x1UL   << 60)
#define MHPMEVENT_WMASK_VSINH   (0x1UL   << 59)
#define MHPMEVENT_WMASK_VUINH   (0x1UL   << 58)
#define MHPMEVENT_WMASK_OPTYPE2 (0X1FUL  << 50)
#define MHPMEVENT_WMASK_OPTYPE1 (0X1FUL  << 45)
#define MHPMEVENT_WMASK_OPTYPE0 (0X1FUL  << 40)
#define MHPMEVENT_WMASK_EVENT3  (0X3FFUL << 30)
#define MHPMEVENT_WMASK_EVENT2  (0X3FFUL << 20)
#define MHPMEVENT_WMASK_EVENT1  (0X3FFUL << 10)
#define MHPMEVENT_WMASK_EVENT0  (0X3FFUL <<  0)

#define MHPMEVENT_WMASK (   \
  MHPMEVENT_WMASK_OF      | \
  MHPMEVENT_WMASK_MINH    | \
  MHPMEVENT_WMASK_SINH    | \
  MHPMEVENT_WMASK_UINH    | \
  MHPMEVENT_WMASK_VSINH   | \
  MHPMEVENT_WMASK_VUINH   | \
  MHPMEVENT_WMASK_OPTYPE2 | \
  MHPMEVENT_WMASK_OPTYPE1 | \
  MHPMEVENT_WMASK_OPTYPE0 | \
  MHPMEVENT_WMASK_EVENT3  | \
  MHPMEVENT_WMASK_EVENT2  | \
  MHPMEVENT_WMASK_EVENT1  | \
  MHPMEVENT_WMASK_EVENT0    \
)

#define SMCNTRPMF_WMASK (   \
  MHPMEVENT_WMASK_MINH    | \
  MHPMEVENT_WMASK_SINH    | \
  MHPMEVENT_WMASK_UINH    | \
  MHPMEVENT_WMASK_VSINH   | \
  MHPMEVENT_WMASK_VUINH     \
)

#define SMCDELEG_CFG_MASK      (SMCNTRPMF_WMASK & ~MHPMEVENT_WMASK_MINH)
#define SMCDELEG_HPMEVENT_MASK (MHPMEVENT_WMASK & ~MHPMEVENT_WMASK_MINH)

/*
** The miselect register implements at least enough bits to support all implemented miselect values.
** The siselect register will support the value range 0..0xFFF at a minimum.
** The vsiselect register will support the value range 0..0xFFF at a minimum.
*/
#define MISELECT_MAX  0xff
#define SISELECT_MAX  0xfff
#define VSISELECT_MAX 0xfff

#define is_read(csr) (src == (void *)(csr))
#define is_write(csr) (dest == (void *)(csr))
#define is_access(csr) (dest_access == (void *)(csr))
#define mask_bitset(old, mask, new) (((old) & ~(mask)) | ((new) & (mask)))

#define is_pmpcfg(p) (p >= &(csr_array[CSR_PMPCFG_BASE]) && p < &(csr_array[CSR_PMPCFG_BASE + CSR_PMPCFG_MAX_NUM]))
#define is_pmpaddr(p) (p >= &(csr_array[CSR_PMPADDR_BASE]) && p < &(csr_array[CSR_PMPADDR_BASE + CSR_PMPADDR_MAX_NUM]))
#define is_hpmcounter(p) (p >= &(csr_array[CSR_HPMCOUNTER_BASE]) && p < &(csr_array[CSR_HPMCOUNTER_BASE + CSR_HPMCOUNTER_NUM]))
#define is_mhpmcounter(p) (p >= &(csr_array[CSR_MHPMCOUNTER_BASE]) && p < &(csr_array[CSR_MHPMCOUNTER_BASE + CSR_MHPMCOUNTER_NUM]))
#define is_mhpmevent(p) (p >= &(csr_array[CSR_MHPMEVENT_BASE]) && p < &(csr_array[CSR_MHPMEVENT_BASE + CSR_MHPMEVENT_NUM]))

typedef enum {
  CPU_MODE_U = 0,
  CPU_MODE_VU,
  CPU_MODE_S,
  CPU_MODE_VS,
  CPU_MODE_M
} cpu_mode_t;

inline word_t mstatus_read() {
  return gen_status_sd(mstatus->val) | (mstatus->val & MSTATUS_RMASK);
}

// vsreg_read : read vsstatus
// bare_read : direct read sstatus(used for difftest) regardless of cpu.v
inline word_t sstatus_read(bool vsreg_read, bool bare_read) {
#ifdef CONFIG_RVH
  if ((cpu.v || vsreg_read) && !bare_read) {
    uint64_t vsstatus_rmask = SSTATUS_RMASK;
#ifdef CONFIG_RV_SSDBLTRP
    vsstatus_rmask &= ((menvcfg->dte & henvcfg->dte) ? vsstatus_rmask : ~MSTATUS_WMASK_SDT);
#endif // CONFIG_RV_SSDBLTRP
    return gen_status_sd(vsstatus->val) | (vsstatus->val & vsstatus_rmask);
  }
#endif // CONFIG_RVH

  uint64_t sstatus_rmask = SSTATUS_RMASK;
#ifdef CONFIG_RV_SSDBLTRP
  sstatus_rmask &= (menvcfg->dte ? sstatus_rmask : ~MSTATUS_WMASK_SDT);
#endif //CONFIG_RV_SSDBLTRP
  return gen_status_sd(mstatus->val) | (mstatus->val & sstatus_rmask);
}

#ifdef CONFIG_RV_PMP_CSR
// get 8-bit config of one PMP entries by index.
uint8_t inline pmpcfg_from_index(int idx) {
  // Nemu support up to 64 pmp entries in a XLEN=64 machine.
  int xlen = 64;
  // Configuration register of one entry is 8-bit.
  int bits_per_cfg = 8;
  // For RV64, one pmpcfg CSR contains configuration of 8 entries (64 / 8 = 8).
  int cfgs_per_csr = xlen / bits_per_cfg;
  // For RV64, only 8 even-numbered pmpcfg CSRs hold the configuration.
  int pmpcfg_csr_addr = CSR_PMPCFG_BASE + idx / cfgs_per_csr * 2;

  uint8_t *cfg_reg = (uint8_t *)&csr_array[pmpcfg_csr_addr];
  return *(cfg_reg + (idx % cfgs_per_csr));
}

word_t inline pmpaddr_from_index(int idx) {
  return csr_array[CSR_PMPADDR_BASE + idx];
}

word_t inline pmp_tor_mask() {
  return -((word_t)1 << (CONFIG_PMP_GRANULARITY - PMP_SHIFT));
}
#endif // CONFIG_RV_PMP_CSR

#ifdef CONFIG_RV_PMA_CSR
// get 8-bit config of one PMA entries by index.
uint8_t inline pmacfg_from_index(int idx) {
  int xlen = 64;
  // Configuration register of one entry is 8-bit.
  int bits_per_cfg = 8;
  // For RV64, one pmacfg CSR contains configuration of 8 entries (64 / 8 = 8).
  int cfgs_per_csr = xlen / bits_per_cfg;
  // For RV64, only 8 even-numbered pmacfg CSRs hold the configuration.
  int pmacfg_csr_addr = CSR_PMACFG_BASE + idx / cfgs_per_csr * 2;

  uint8_t *cfg_reg = (uint8_t *)&csr_array[pmacfg_csr_addr];
  return *(cfg_reg + (idx % cfgs_per_csr));
}

word_t inline pmaaddr_from_index(int idx) {
  return csr_array[CSR_PMAADDR_BASE + idx];
}

word_t inline pma_tor_mask() {
  return -((word_t)1 << (CONFIG_PMA_GRANULARITY - PMA_SHIFT));
}
#endif // CONFIG_RV_PMA_CSR

#ifndef CONFIG_FPU_NONE
static inline bool require_fs() {
  if ((mstatus->val & MSTATUS_WMASK_FS) != 0) {
  #ifdef CONFIG_RVH
    if (!cpu.v || (vsstatus->val & MSTATUS_WMASK_FS) != 0) {
      return true;
    }
    return false;
  #endif // CONFIG_RVH
    return true;
  }
  return false;
}
#endif // CONFIG_FPU_NONE

#ifdef CONFIG_RVV
static inline bool require_vs() {
  if ((mstatus->val & MSTATUS_WMASK_RVV) != 0) {
  #ifdef CONFIG_RVH
    if (!cpu.v || (vsstatus->val & MSTATUS_WMASK_RVV) != 0) {
      return true;
    }
    return false;
  #endif // CONFIG_RVH
    return true;
  }
  return false;
}
#endif // CONFIG_RVV

#ifdef CONFIG_RV_AME
static inline bool require_ms() {
  if ((mstatus->val & MSTATUS_WMASK_RV_AME) != 0) {
    #ifdef CONFIG_RVH
      if (!cpu.v || (vsstatus->val & MSTATUS_WMASK_RV_AME) != 0) {
        return true;
      }
      return false;
    #endif // CONFIG_RVH
    return true;
  }
  return false;
}
#endif // CONFIG_RV_AME

inline word_t gen_status_sd(word_t status) {
  mstatus_t xstatus;
  xstatus.val = status;
  bool fs_dirty = xstatus.fs == EXT_CONTEXT_DIRTY;
  bool vs_dirty = xstatus.vs == EXT_CONTEXT_DIRTY;
  bool ms_dirty = xstatus.ms == EXT_CONTEXT_DIRTY;
  return ((word_t)(fs_dirty || vs_dirty || ms_dirty)) << 63;
}

#ifdef CONFIG_RV_SMCNTRPMF
static inline bool inhibit_smcntrpmf(word_t current_cfg) {
  bool inhibit = false;
  mcyclecfg_t* cfg = (mcyclecfg_t*)&current_cfg;
  inhibit =
#ifdef CONFIG_RVH
    (cpu.mode == MODE_S && cpu.v && cfg->vsinh) ||
    (cpu.mode == MODE_U && cpu.v && cfg->vuinh) ||
#endif // CONFIG_RVH
    (cpu.mode == MODE_M && cfg->minh) ||
    (cpu.mode == MODE_S && cfg->sinh) ||
    (cpu.mode == MODE_U && cfg->uinh);
  return inhibit;
}
#endif // CONFIG_RV_SMCNTRPMF

static inline word_t get_mcycle() {
  bool inhibit =
    MUXDEF(CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR, mcountinhibit->cy, false) ||
    MUXDEF(CONFIG_RV_SMCNTRPMF, inhibit_smcntrpmf(mcyclecfg->val), false);
  if (inhibit) {
    return mcycle->val;
  }
  return mcycle->val + get_abs_instr_count_csr();
}

static inline word_t get_minstret() {
  bool inhibit =
    MUXDEF(CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR, mcountinhibit->ir, false) ||
    MUXDEF(CONFIG_RV_SMCNTRPMF, inhibit_smcntrpmf(minstretcfg->val), false);
  if (inhibit) {
    return minstret->val;
  }
  return minstret->val + get_abs_instr_count_csr();
}

static inline word_t set_mcycle(word_t src) {
  bool inhibit =
    MUXDEF(CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR, mcountinhibit->cy, false) ||
    MUXDEF(CONFIG_RV_SMCNTRPMF, inhibit_smcntrpmf(mcyclecfg->val), false);
  if (inhibit) {
    return src;
  }
  return src - get_abs_instr_count_csr();
}

static inline word_t set_minstret(word_t src) {
  bool inhibit =
    MUXDEF(CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR, mcountinhibit->ir, false) ||
    MUXDEF(CONFIG_RV_SMCNTRPMF, inhibit_smcntrpmf(minstretcfg->val), false);
  if (inhibit) {
    return src;
  }
  return src - get_abs_instr_count_csr();
}

__attribute__((unused))
static inline word_t gen_mask(word_t begin, word_t end) {
  word_t tmp_mask = 0;

  tmp_mask = ((1 << (end - begin + 1)) - 1) << begin;

  return tmp_mask;
}

static inline bool hpmevent_op_islegal(unsigned new_val) {
  switch (new_val) {
    case OP_OR: case OP_AND: case OP_XOR: case OP_ADD:
      return true;
    default:
      return false;
  }
}

#ifdef CONFIG_RV_AIA
static inline word_t vmode_get_ie(word_t begin, word_t end) {
  word_t mask = gen_mask(begin, end);

  return mask & ((mie->val & mideleg->val & get_hideleg()) |
                 (sie->val & (~mideleg->val & get_hideleg() & mvien->val)) |
                 (vsie->val & (~get_hideleg() & hvien->val)));
}
#endif // CONFIG_RV_AIA

#ifdef CONFIG_RV_AIA
static inline void vmode_set_ie(word_t src, word_t begin, word_t end) {
  word_t mask = gen_mask(begin, end);
  sie->val = mask_bitset(sie->val, mask & (~mideleg->val & get_hideleg() & mvien->val), src);
  vsie->val = mask_bitset(vsie->val, mask & (~get_hideleg() & hvien->val), src);
}
#endif // CONFIG_RV_AIA

#ifdef CONFIG_RV_AIA
static inline word_t non_vmode_get_ie(word_t begin, word_t end) {
  word_t mask = gen_mask(begin, end);

  return mask & ((mie->val & mideleg->val) |
                 (sie->val & (~mideleg->val & mvien->val)));
}
#endif // CONFIG_RV_AIA

#ifdef CONFIG_RV_AIA
static inline void non_vmode_set_ie(word_t src, word_t begin, word_t end) {
  word_t mask = gen_mask(begin, end);
  sie->val = mask_bitset(sie->val, mask & (~mideleg->val & mvien->val), src);
}
#endif // CONFIG_RV_AIA

#ifdef CONFIG_RV_AIA
static inline word_t vmode_get_ip(word_t begin, word_t end) {
  word_t mask = gen_mask(begin, end);

  return mask & ((get_mip() & (mideleg->val  & get_hideleg())) |
                 (mvip->val & (~mideleg->val & get_hideleg() & mvien->val)) |
                 (hvip->val & (~get_hideleg() & hvien->val)));
}
#endif // CONFIG_RV_AIA

#ifdef CONFIG_RV_AIA
static inline void vmode_set_ip(word_t src, word_t begin, word_t end) {
  word_t mask = gen_mask(begin, end);
  mvip->val = mask_bitset(mvip->val, mask & (~mideleg->val & get_hideleg() & mvien->val), src);
  hvip->val = mask_bitset(hvip->val, mask & (~get_hideleg() & hvien->val), src);
}
#endif // CONFIG_RV_AIA

#ifdef CONFIG_RV_AIA
static inline word_t non_vmode_get_ip(word_t begin, word_t end) {
  word_t mask = gen_mask(begin, end);

  return mask & ((get_mip() & mideleg->val) |
                 (mvip->val & (~mideleg->val & mvien->val)));
}
#endif // CONFIG_RV_AIA

#ifdef CONFIG_RV_AIA
static inline void non_vmode_set_ip(word_t src, word_t begin, word_t end) {
  word_t mask = gen_mask(begin, end);
  mvip->val = mask_bitset(mvip->val, mask & (~mideleg->val & mvien->val), src);
}
#endif // CONFIG_RV_AIA

static inline word_t non_vmode_get_sie() {
  word_t tmp = 0;
#ifdef CONFIG_RV_AIA
  tmp |= mie->val & (MIP_SSIP | MIP_STIP | MIP_SEIP) & mideleg->val;
  tmp |= sie->val & (MIP_SSIP | MIP_SEIP) & (~mideleg->val & mvien->val);
  tmp |= non_vmode_get_ie(13, 63);
#else
  tmp = mie->val & SIE_MASK_BASE;
  IFDEF(CONFIG_RV_SSCOFPMF, tmp |= mie->val & mideleg->val & MIP_LCOFIP);
#endif // CONFIG_RV_AIA

  return tmp;
}

static inline void non_vmode_set_sie(word_t src) {
#ifdef CONFIG_RV_AIA
  mie->val = mask_bitset(mie->val, (MIP_SSIP | MIP_STIP | MIP_SEIP | MIP_LCOFIP) & mideleg->val, src);
  sie->val = mask_bitset(sie->val, (MIP_SSIP | MIP_SEIP | MIP_LCOFIP) & (~mideleg->val & mvien->val), src);
  non_vmode_set_ie(src, LCI_BEGIN, 63);
#else
#ifdef CONFIG_RV_SSCOFPMF
  mie->val = mask_bitset(mie->val, (SIE_MASK_BASE | SIE_LCOFI_MASK_MIE), src);
#else
  mie->val = mask_bitset(mie->val, SIE_MASK_BASE, src);
#endif // CONFIG_RV_SSCOFPMF
#endif // CONFIG_RV_AIA
}

static inline void set_tvec(word_t* dest, word_t src) {
  tvec_t newVal;
  newVal.val = src;
  tvec_t* destPtr = (tvec_t*)dest;
#ifdef CONFIG_XTVEC_VECTORED_MODE
  if (newVal.mode < 2) {
    destPtr->mode = newVal.mode;
  }
#else
  destPtr->mode = 0; // only DIRECT mode is supported
#endif // CONFIG_XTVEC_VECTORED_MODE
  destPtr->base = newVal.base;
}

#ifdef CONFIG_RVH
static inline word_t get_vsie() {
  word_t tmp = 0;
#ifdef CONFIG_RV_AIA
  word_t originIE = (get_hideleg() & mideleg->val & mie->val) |
    (get_hideleg() & ~mideleg->val & mvien->val & sie->val) |
    (~get_hideleg() & hvien->val & vsie->val);

  tmp = (originIE & ~0x1fff) | ((originIE & VSI_MASK) >> 1);
  tmp |= vmode_get_ie(13, 63);
#else
  tmp = (mie->val & (get_hideleg() & (mideleg->val | MIDELEG_FORCED_MASK)) & VSI_MASK) >> 1;
  IFDEF(CONFIG_RV_SSCOFPMF, tmp |= mie->val & mideleg->val & get_hideleg() & MIP_LCOFIP);
#endif // CONFIG_RV_AIA

  return tmp;
}
#endif // CONFIG_RVH

#ifdef CONFIG_RVH
static inline void set_vsie(word_t src) {
  mie->val = mask_bitset(mie->val, VSI_MASK & (get_hideleg() & (mideleg->val | MIDELEG_FORCED_MASK)), src << 1);
#ifdef CONFIG_RV_AIA
  mie->val = mask_bitset(mie->val, MIP_LCOFIP & mideleg->val & get_hideleg(), src);
  sie->val = mask_bitset(sie->val, MIP_LCOFIP & (~mideleg->val & get_hideleg() & mvien->val), src);
  vsie->val = mask_bitset(vsie->val, MIP_LCOFIP & (~get_hideleg() & hvien->val), src);
  vmode_set_ie(src, LCI_BEGIN, 63);
#else
  IFDEF(CONFIG_RV_SSCOFPMF, mie->val = mask_bitset(mie->val, MIP_LCOFIP & mideleg->val & get_hideleg(), src));
#endif // CONFIG_RV_AIA
}
#endif // CONFIG_RVH

#ifdef CONFIG_RVH
static inline word_t get_hie() {
  word_t tmp = 0;

  tmp = mie->val & HIE_RMASK & mideleg->val;

  return tmp;
}
#endif

inline word_t get_mip() {
  word_t tmp = 0;

  tmp = mip->val & (MIP_MASK_BASE | MIP_LCOFIP);

  IFDEF(CONFIG_RVH, tmp |= hvip->val & (MIP_VSSIP));

  tmp |= cpu.non_reg_interrupt_pending.platform_irp_msip << IRQ_M_SOFT;

#ifdef CONFIG_SHARE
#ifdef CONFIG_RV_SSTC
  if (menvcfg->stce) {
    tmp |= cpu.non_reg_interrupt_pending.platform_irp_stip << IRQ_S_TIMER;
  } else {
    tmp |= mip->val & MIP_STIP;
  }
#else
  tmp |= mip->val & MIP_STIP;
#endif // CONFIG_RV_SSTC
#else
  tmp |= mip->val & (MIP_STIP | MIP_VSTIP | MIP_MTIP);
#endif

  IFDEF(CONFIG_RVH, tmp |= (hvip->vstip | cpu.non_reg_interrupt_pending.platform_irp_vstip) << IRQ_VS_TIMER);

  tmp |= cpu.non_reg_interrupt_pending.platform_irp_mtip << IRQ_M_TIMER;

  // clint time interrupt
  word_t get_riscv_timer_interrupt();
  tmp |= get_riscv_timer_interrupt();

#ifdef CONFIG_RV_AIA
  if (mvien->seie) {
    tmp |= (cpu.non_reg_interrupt_pending.platform_irp_seip | cpu.non_reg_interrupt_pending.from_aia_seip) << IRQ_S_EXT;
  } else {
    tmp |= (mvip->seip | cpu.non_reg_interrupt_pending.platform_irp_seip | cpu.non_reg_interrupt_pending.from_aia_seip) << IRQ_S_EXT;
  }
#else
  tmp |= ((mip->val & MIP_SEIP) | (cpu.non_reg_interrupt_pending.platform_irp_seip << IRQ_S_EXT));
#endif // CONFIG_RV_AIA

  IFDEF(CONFIG_RVH, tmp |= (hvip->vseip | cpu.non_reg_interrupt_pending.platform_irp_vseip) << IRQ_VS_EXT);

#ifdef CONFIG_RV_IMSIC
  if (imsic_guest_vseip_pending()) {
    tmp |= 1ULL << IRQ_VS_EXT;
  }
#endif

  tmp |= (cpu.non_reg_interrupt_pending.platform_irp_meip | cpu.non_reg_interrupt_pending.from_aia_meip) << IRQ_M_EXT;

#ifdef CONFIG_RV_IMSIC
  if (imsic_s_irq_pending()) {
    tmp |= 1ULL << IRQ_S_EXT;
  }
  if (imsic_m_irq_pending()) {
    tmp |= 1ULL << IRQ_M_EXT;
  }
#endif

#ifdef CONFIG_RV_IMSIC
  IFDEF(CONFIG_RVH, tmp |= ((get_hgeip() & hgeie->val) != 0) << IRQ_S_GEXT);
#else
  IFDEF(CONFIG_RVH, tmp |= ((hgeip->val & hgeie->val) != 0) << IRQ_S_GEXT);
#endif

  return tmp;
}

static inline void set_mip(word_t src) {
  mip->val = mask_bitset(mip->val, MIP_MASK_BASE | LCOFI, src);

  IFDEF(CONFIG_RVH, hvip->val = mask_bitset(hvip->val, MIP_MASK_H, src));

#ifdef CONFIG_RV_SSTC
  if (!menvcfg->stce) {
    mip->val = mask_bitset(mip->val, MIP_STIP, src);
  }
#else
  mip->val = mask_bitset(mip->val, MIP_STIP, src);
#endif // CONFIG_RV_SSTC

#ifdef CONFIG_RV_AIA
  mvip->val = mask_bitset(mvip->val, MIP_SEIP & (~mvien->val), src);
#else
  mip->val = mask_bitset(mip->val, MIP_SEIP, src);
#endif // CONFIG_RV_AIA
}

static inline word_t non_vmode_get_sip() {
  word_t tmp = 0;
#ifdef CONFIG_RV_AIA
  tmp |= get_mip() & (MIP_SSIP | MIP_STIP | MIP_SEIP) & mideleg->val;
  tmp |= mvip->val & (MIP_SSIP | MIP_SEIP) & (~mideleg->val & mvien->val);
  tmp |= non_vmode_get_ip(13, 63);
#else
  tmp = get_mip() & SIP_MASK;
#endif // CONFIG_RV_AIA
  return tmp;
}

static inline void non_vmode_set_sip(word_t src) {
#ifdef CONFIG_RV_AIA
  mip->val = mask_bitset(mip->val, (MIP_SSIP | MIP_LCOFIP) & mideleg->val, src);
  mvip->val = mask_bitset(mvip->val, (MIP_SSIP | MIP_LCOFIP) & (~mideleg->val & mvien->val), src);
  non_vmode_set_ip(src, LCI_BEGIN, 63);
#else
  mip->val = mask_bitset(mip->val, ((cpu.mode == MODE_S) ? SIP_WMASK_S : SIP_MASK), src);
#endif // CONFIG_RV_AIA
}

#ifdef CONFIG_RV_AIA
static inline word_t get_mvip() {
  word_t tmp = 0;

  tmp = mvip->val & MVIP_MASK;

  tmp |= mvien->ssie ? mvip->val & MIP_SSIP : get_mip() & MIP_SSIP;

  if (!menvcfg->stce) {
    tmp |= get_mip() & MIP_STIP;
  }

  tmp |= mvip->val & MIP_SEIP;

  return tmp;
}
#endif // CONFIG_RV_AIA

#ifdef CONFIG_RV_AIA
static inline void set_mvip(word_t src) {
  mvip->val = mask_bitset(mvip->val, MVIP_MASK, src);

  mvip->val = mask_bitset(mvip->val, MIP_SSIP & mvien->val, src);

  mip->val = mask_bitset(mip->val, MIP_SSIP & (~mvien->val), src);

  if (!menvcfg->stce) {
    mip->val = mask_bitset(mip->val, MIP_STIP, src);
  }

  mvip->val = mask_bitset(mvip->val, MIP_SEIP, src);
}
#endif // CONFIG_RV_AIA

#ifdef CONFIG_RVH
static inline word_t get_vsip() {
  word_t tmp = 0;
#ifdef CONFIG_RV_AIA
  word_t originIP = (mideleg->val & get_hideleg() & get_mip()) |
    (~mideleg->val & get_hideleg() & mvien->val & mvip->val) |
    (~get_hideleg() & hvien->val & hvip->val);

  tmp = (originIP & ~0x1fff) | ((originIP & VSI_MASK) >> 1);
  tmp |= vmode_get_ip(13, 63);
#else
  tmp = (get_mip() & (get_hideleg() & (mideleg->val | MIDELEG_FORCED_MASK)) & VSI_MASK) >> 1;
  IFDEF(CONFIG_RV_SSCOFPMF, tmp |= get_mip() & MIP_LCOFIP & mideleg->val & get_hideleg());
#endif // CONFIG_RV_AIA

  return tmp;
}
#endif // CONFIG_RVH

#ifdef CONFIG_RVH
static inline void set_vsip(word_t src) {
  hvip->val = mask_bitset(hvip->val, MIP_VSSIP & (get_hideleg() & (mideleg->val | MIDELEG_FORCED_MASK)), src << 1);
#ifdef CONFIG_RV_AIA
  mip->val = mask_bitset(mip->val, MIP_LCOFIP & mideleg->val & get_hideleg(), src);
  mvip->val = mask_bitset(mvip->val, MIP_LCOFIP & (~mideleg->val & get_hideleg() & mvien->val), src);
  hvip->val = mask_bitset(hvip->val, MIP_LCOFIP & (~get_hideleg() & hvien->val), src);
  vmode_set_ip(src, LCI_BEGIN, 63);
#else
  IFDEF(CONFIG_RV_SSCOFPMF, mip->val = mask_bitset(mip->val, MIP_LCOFIP & mideleg->val & get_hideleg(), src));
#endif // CONFIG_RV_AIA
}
#endif // CONFIG_RVH

#ifdef CONFIG_RVH
static inline word_t get_hip() {
  word_t tmp = 0;

  tmp = ((get_mip() & HIP_RMASK) | (hvip->val & MIP_VSSIP)) & mideleg->val;

  return tmp;
}
inline word_t get_hideleg() {
  return (cpu.hideleg_reg & HIDELEG_MASK & mideleg->val) | MUXDEF(CONFIG_RV_AIA, (cpu.hideleg_reg & mvien->val & LCI), 0);
}
static inline void set_hideleg(word_t src) {
  // hideleg->val is to diff RTL and NEMU and hideleg_reg is register value
  // The rdata of the hideleg register is
  //    reg & mideleg & HIDELEG_MASK |
  //    reg & mvien & LCI
  // in XiangShan.
  //
  // A situation may arise at this point. First, write 1 to bit 13 of hideleg.
  // At this point, hideleg.reg.LCOFIP = 1 in the RTL.
  // Since bit 13 of mideleg or mvien is 0, the RTL's hideleg.rdata is 0.
  // The NEMU's get_hideleg is also 0, and a diff is performed with the RTL.
  // Then, write 1 to bit 13 of mideleg.
  // The RTL's hideleg.rdata becomes 1, but the NEMU's hideleg->val is the result of csr_writeback and csr_prepare operations,
  // which is the value of get_hideleg, which is 0.
  // This causes an error in the RTL-NEMU diff.

  // Therefore, in order to solve the above problem,
  // a value of the hideleg register is temporarily stored in NEMU.
  hideleg->val = mask_bitset(hideleg->val, HIDELEG_MASK, src);
  cpu.hideleg_reg = mask_bitset(cpu.hideleg_reg, HIDELEG_MASK, src);
}
#endif // CONFIG_RVH

#if defined (CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR) || defined (CONFIG_RV_SMCNTRPMF)
static inline void update_counter_inhibit(word_t src, word_t csrid) {
  // When a CSR is written, only the corresponding parameter in this function is updated;
  // the remaining parameters retain their previous values.
  // For example, on a write to mcyclecfg, new_mcyclecfg is updated with the new mcyclecfg value,
  // whereas new_mcountinhibit and new_minstretcfg keep original mcountinhibit and minstretcfg values.
  bool old_cy_cinhibit = false;
  bool old_ir_cinhibit = false;
  bool new_cy_cinhibit = false;
  bool new_ir_cinhibit = false;
  bool old_cy_cfg = false;
  bool old_ir_cfg = false;
  bool new_cy_cfg = false;
  bool new_ir_cfg = false;

#ifdef CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR
  mcountinhibit_t* new_mcountinhibit = mcountinhibit;
  if(csrid == CSR_MCOUNTINHIBIT) {
    new_mcountinhibit = (mcountinhibit_t*)&src;
  }

  old_cy_cinhibit = mcountinhibit->cy;
  old_ir_cinhibit = mcountinhibit->ir;
  new_cy_cinhibit = new_mcountinhibit->cy;
  new_ir_cinhibit = new_mcountinhibit->ir;
#endif // CONFIG_RV_CSR_MCOUNTINHIBIT_CNTR

#ifdef CONFIG_RV_SMCNTRPMF
  word_t new_mcyclecfg = mcyclecfg->val;
  word_t new_minstretcfg = minstretcfg->val;
  if(csrid == CSR_MCYCLECFG) {
    new_mcyclecfg = src;
  }
  else if (csrid == CSR_MINSTRETCFG) {
    new_minstretcfg = src;
  }

  old_cy_cfg = inhibit_smcntrpmf(mcyclecfg->val);
  old_ir_cfg = inhibit_smcntrpmf(minstretcfg->val);
  new_cy_cfg = inhibit_smcntrpmf(new_mcyclecfg);
  new_ir_cfg = inhibit_smcntrpmf(new_minstretcfg);
#endif // CONFIG_RV_SMCNTRPMF

  bool old_cy = old_cy_cinhibit || old_cy_cfg;
  bool old_ir = old_ir_cinhibit || old_ir_cfg;
  bool new_cy = new_cy_cinhibit || new_cy_cfg;
  bool new_ir = new_ir_cinhibit || new_ir_cfg;

  uint64_t abs_instr_count = get_abs_instr_count_csr();

  if (old_cy && !new_cy) { // CY: 1 -> 0
    mcycle->val = mcycle->val - abs_instr_count;
  }
  if (!old_cy && new_cy) { // CY: 0 -> 1
    mcycle->val = mcycle->val + abs_instr_count;
  }
  if (old_ir && !new_ir) { // IR: 1 -> 0
    minstret->val = minstret->val - abs_instr_count;
  }
  if (!old_ir && new_ir) { // IR: 0 -> 1
    minstret->val = minstret->val + abs_instr_count;
  }
}
#endif

#ifdef CONFIG_RV_IMSIC
static inline void update_miprios() {
  // For a given interrupt number, if the corresponding bit in mie is read-only zero,
  // then the interrupt’s priority number in the iprio array must be read-only zero as well.
  // The priority number for a machine-level external interrupt (bits 31:24 of register iprio2) must also be read-only zero.
  cpu.MIprios->iprios[0].val = cpu.MIprios->iprios[0].val & 0xffffff00ffffff00;
  cpu.MIprios->iprios[1].val = cpu.MIprios->iprios[1].val & 0xffffffff00ffff00;
  for (int i = 0; i < IPRIO_NUM; i++) {
    uint64_t mask = 0;
    for (int j = 0; j < 8; j++) {
      uint64_t writable = BITS(MIE_MASK_BASE | MIE_MASK_H | LCOFI, 8*i+j, 8*i+j);
      mask |= (writable * 0xffULL) << (8*j);
    }
    cpu.MIprios_rdata->iprios[i].val = cpu.MIprios->iprios[i].val & mask;
  }
}
#endif

#ifdef CONFIG_RV_IMSIC
static inline void update_siprios() {
  // Version 1.0, Revised 20250312.
  // For a given interrupt number, if the corresponding bit is not writable either in sie or, if the H
  // extension is implemented, in hie, then the interrupt’s priority number in the supervisor-level iprio
  // array must be read-only zero as well.
  // The priority number for a supervisor-level external interrupt (bits 15:8 of iprio2) must also be read-only zero.
  cpu.SIprios->iprios[0].val = cpu.SIprios->iprios[0].val & 0xffffff00ffffff00;
  cpu.SIprios->iprios[1].val = cpu.SIprios->iprios[1].val & 0xffffffffffff0000;
  for (int i = 0; i < IPRIO_NUM; i++) {
    uint64_t mask = 0;
    for (int j = 0; j < 8; j++) {
      uint64_t delegated   = BITS(mideleg->val, 8*i+j, 8*i+j);
      uint64_t virtualized = BITS(mvien->val, 8*i+j, 8*i+j);
      uint64_t sie_to_mie_writable = BITS(MIP_SSIP | MIP_STIP | MIP_SEIP | LCI, 8*i+j, 8*i+j);
      uint64_t sie_writable = BITS(MIP_SSIP | MIP_SEIP | LCI, 8*i+j, 8*i+j);
      uint64_t hie_to_mie_writable = BITS(HIE_RMASK, 8*i+j, 8*i+j);
      uint64_t writableInSie = (sie_to_mie_writable & delegated) | (sie_writable & !delegated & virtualized);
      uint64_t writableInHie = hie_to_mie_writable & delegated;
      uint64_t writable = writableInSie | writableInHie;
      mask |= (writable * 0xff) << (8*j);
    }
    cpu.SIprios_rdata->iprios[i].val = cpu.SIprios->iprios[i].val & mask;
  }
}
#endif

#ifdef CONFIG_RV_IMSIC
inline void update_mtopi() {
  update_miprios();

  uint64_t mtopi_gather = get_mip() & mie->val & (~(mideleg->val));
  bool mtopi_is_not_zero = mtopi_gather != 0;

#ifdef CONFIG_SHARE
  mtopei_t *m_topei = (mtopei_t*)&cpu.fromaia.mtopei;
#else
  uint64_t m_topei_val = imsic_file_topei(cpu.imsic_m);
  mtopei_t *m_topei = (mtopei_t*)&m_topei_val;
  cpu.external_interrupt_select = imsic_file_output(cpu.imsic_m);
#endif
  set_iprios_sort(mtopi_gather, cpu.MIpriosSort, cpu.MIprios_rdata, IRQ_MEIP, m_topei);

  uint8_t m_iid_idx = high_iprio(cpu.MIpriosSort, IRQ_MEIP);
  uint8_t m_iid_num = interrupt_default_prio[m_iid_idx];
  uint8_t m_prio_num = cpu.MIpriosSort->ipriosEnable[m_iid_idx].priority;
  bool m_prio_greater_255 = cpu.MIpriosSort->ipriosEnable[m_iid_idx].greaterThan255;
  bool m_prio_is_zero = cpu.MIpriosSort->ipriosEnable[m_iid_idx].isZero;

  bool m_iid_default_prio_high_MEI = m_iid_idx < get_prio_idx_in_group(IRQ_MEIP);
  bool m_iid_default_prio_low_MEI = m_iid_idx > get_prio_idx_in_group(IRQ_MEIP);

  if (mtopi_is_not_zero) {
    mtopi->iid = m_iid_num;
    if (m_prio_greater_255 || (m_prio_is_zero && m_iid_default_prio_low_MEI)) {
      mtopi->iprio = 255;
    } else if (m_prio_is_zero && m_iid_default_prio_high_MEI) {
      mtopi->iprio = 0;
    } else if ((m_prio_num >= 1) && (m_prio_num <= 255)) {
      mtopi->iprio = m_prio_num;
    }
  } else {
    mtopi->val = 0;
  }
}
#endif

#ifdef CONFIG_RV_IMSIC
inline void update_stopi() {
  update_siprios();

  hip_t read_hip = (hip_t)get_hip();
  sip_t read_sip = (sip_t)non_vmode_get_sip();
  hie_t read_hie = (hie_t)get_hie();
  sie_t read_sie = (sie_t)non_vmode_get_sie();

  uint64_t stopi_gather = (read_hip.val | read_sip.val) & (read_hie.val | read_sie.val) & (~(get_hideleg()));
  bool stopi_is_not_zero = stopi_gather != 0;

#ifdef CONFIG_SHARE
  mtopei_t *s_topei = (mtopei_t*)&cpu.fromaia.stopei;
#else
  bool s_has_output = imsic_file_output(cpu.imsic_s);
  uint64_t s_topei_val = s_has_output ? imsic_file_topei(cpu.imsic_s) : 0;
  if (!s_has_output && (stopi_gather & MIP_SEIP)) {
    // A software-injected SEI with no interrupt-controller source has
    // priority number 256 (AIA 1.0 section 5.4.1).
    s_topei_val = 256;
  }
  mtopei_t *s_topei = (mtopei_t*)&s_topei_val;
  cpu.external_interrupt_select = s_topei_val != 0;
#endif
  set_iprios_sort(stopi_gather, cpu.SIpriosSort, cpu.SIprios_rdata, IRQ_SEIP, s_topei);

  uint8_t s_iid_idx = high_iprio(cpu.SIpriosSort, IRQ_SEIP);
  uint8_t s_iid_num = interrupt_default_prio[s_iid_idx];
  uint8_t s_prio_num = cpu.SIpriosSort->ipriosEnable[s_iid_idx].priority;
  bool s_prio_greater_255 = cpu.SIpriosSort->ipriosEnable[s_iid_idx].greaterThan255;
  bool s_prio_is_zero = cpu.SIpriosSort->ipriosEnable[s_iid_idx].isZero;

  bool s_iid_default_prio_high_SEI = s_iid_idx < get_prio_idx_in_group(IRQ_SEIP);
  bool s_iid_default_prio_low_SEI = s_iid_idx > get_prio_idx_in_group(IRQ_SEIP);

  if (stopi_is_not_zero) {
    stopi->iid = s_iid_num;
    if (s_prio_greater_255 || (s_prio_is_zero && s_iid_default_prio_low_SEI)) {
      stopi->iprio = 255;
    } else if (s_prio_is_zero && s_iid_default_prio_high_SEI) {
      stopi->iprio = 0;
    } else if ((s_prio_num >= 1) && (s_prio_num <= 255)) {
      stopi->iprio = s_prio_num;
    }
  } else {
    stopi->val = 0;
  }
}
#endif

#ifdef CONFIG_RV_IMSIC
inline void update_vstopi() {
  vsip_t read_vsip = (vsip_t)get_vsip();
  vsie_t read_vsie = (vsie_t)get_vsie();

#ifdef CONFIG_SHARE
  uint64_t vstopei_val = cpu.fromaia.vstopei;
#else
  uint64_t vstopei_val = imsic_file_topei(imsic_guest_file());
#endif
  bool candidate1 = read_vsip.seip && read_vsie.seie && (hstatus->vgein != 0) && (vstopei_val != 0);
  bool candidate2 = read_vsip.seip && read_vsie.seie && (hstatus->vgein == 0) && (hvictl->iid == 9) && (hvictl->iprio != 0);
  bool candidate3 = read_vsip.seip && read_vsie.seie && !candidate1 && !candidate2;
  bool candidate4 = !hvictl->vti && (read_vsie.val & read_vsip.val & EXCLUDE_SEI_MASK);
  bool candidate5 = hvictl->vti && (hvictl->iid != 9);
  bool candidate_no_valid = !candidate1 && !candidate2 && !candidate3 && !candidate4 && !candidate5;

  uint64_t vstopi_gather = get_vsip() & get_vsie() & EXCLUDE_SEI_MASK;
  set_viprios_sort(vstopi_gather);

  uint8_t vs_iid_idx = high_iprio(cpu.VSIpriosSort, IRQ_VSEIP);
  uint8_t vs_iid_num = interrupt_default_prio[vs_iid_idx];
  uint8_t vs_prio_num = cpu.VSIpriosSort->ipriosEnable[vs_iid_idx].priority;

  bool candidate123 = candidate1 || candidate2 || candidate3;
  bool candidate45 = candidate4 || candidate5;

  bool onlyC1Enable = candidate1 & !candidate45;
  bool onlyC2Enable = candidate2 & !candidate45;
  bool onlyC3Enable = candidate3 & !candidate45;
  bool onlyC4Enable = candidate4 & !candidate123;
  bool onlyC5Enable = candidate5 & !candidate123;
  bool C1C4Enable = candidate1 & candidate4;
  bool C1C5Enable = candidate1 & candidate5;
  bool C2C4Enable = candidate2 & candidate4;
  bool C3C4Enable = candidate3 & candidate4;
  bool C3C5Enable = candidate3 & candidate5;

  uint16_t iidOnlyC1 = IRQ_SEIP;
  uint16_t iidOnlyC4 = vs_iid_num;
  uint16_t iidOnlyC5 = hvictl->iid;

  uint8_t hvictlDPR = hvictl->dpr ? 0xff : 0;

  vstopei_t vstopei_tmp = (vstopei_t)vstopei_val;
  bool C1GreaterThan255 = vstopei_tmp.iprio > 0xff;
  bool C4IsZero = vs_prio_num == 0;
  bool C2C5IsZero = hvictl->iprio == 0;
  bool C4HighVSEI = vs_iid_idx < get_prio_idx_in_group(IRQ_VSEIP);
  bool SEIHighC4 = get_prio_idx_in_group(IRQ_SEIP) < vs_iid_idx;

  uint16_t iprioC1 = vstopei_tmp.iprio;
  uint16_t iprioC2C5 = hvictl->iprio;
  uint16_t iprioC4 = vs_prio_num;

  uint8_t iprioC1Tmp = iprioC1 & 0xff;
  uint8_t iprioC4Tmp = C4IsZero ? C4HighVSEI ? 0 : 0xff : iprioC4;
  uint8_t iprioC3C5Tmp = C2C5IsZero ? hvictlDPR : iprioC2C5;

  uint8_t iprioC1GreaterThan255 = C1GreaterThan255 ? 0xff : iprioC1Tmp;

  uint8_t iprioOnlyC1 = iprioC1GreaterThan255;
  uint8_t iprioOnlyC2 = iprioC2C5;
  uint8_t iprioOnlyC3 = 0xff;
  uint8_t iprioOnlyC4 = iprioC4Tmp;
  uint8_t iprioOnlyC5 = iprioC3C5Tmp;

  uint16_t iidC1C4 = 0;
  uint8_t iprioC1C4 = 0;
  if (C4IsZero) {
    iidC1C4 = C4HighVSEI ? iidOnlyC4 : iidOnlyC1;
    iprioC1C4 = C4HighVSEI ? 0 : iprioC1GreaterThan255;
  } else if (iprioC1 < iprioC4) {
    iidC1C4 = iidOnlyC1;
    iprioC1C4 = iprioC1Tmp;
  } else if (iprioC1 == iprioC4) {
    iidC1C4 = SEIHighC4 ? iidOnlyC1 : iidOnlyC4;
    iprioC1C4 = SEIHighC4 ? iprioC1Tmp : iprioC4;
  } else {
    iidC1C4 = iidOnlyC4;
    iprioC1C4 = iprioC4;
  }

  uint16_t iidC1C5 = 0;
  uint8_t iprioC1C5 = 0;
  iidC1C5 = hvictl->dpr ? iidOnlyC1 : iidOnlyC5;
  if (C2C5IsZero) {
    iprioC1C5 = hvictl->dpr ? iprioC1GreaterThan255 : 0;
  } else if (iprioC1 < iprioC2C5) {
    iidC1C5 = iidOnlyC1;
    iprioC1C5 = iprioC1Tmp;
  } else if (iprioC1 == iprioC2C5) {
    iprioC1C5 = hvictl->dpr ? iprioC1Tmp : iprioC2C5;
  } else {
    iidC1C5 = iidOnlyC5;
    iprioC1C5 = iprioC3C5Tmp;
  }

  uint16_t iidC2C4 = 0;
  uint8_t iprioC2C4 = 0;
  if (C4IsZero) {
    iidC2C4 = C4HighVSEI ? iidOnlyC4 : iidOnlyC1;
    iprioC2C4 = C4HighVSEI ? 0 : iprioC2C5;
  } else if (iprioC2C5 < iprioC4) {
    iidC2C4 = iidOnlyC1;
    iprioC2C4 = iprioC2C5;
  } else if (iprioC2C5 == iprioC4) {
    iidC2C4 = SEIHighC4 ? iidOnlyC1 : iidOnlyC4;
    iprioC2C4 = SEIHighC4 ? iprioC2C5 : iprioC4;
  } else {
    iidC2C4 = iidOnlyC4;
    iprioC2C4 = iprioC4;
  }

  uint16_t iidC3C4 = C4IsZero ? C4HighVSEI ? iidOnlyC4 : iidOnlyC1 : iidOnlyC4;
  uint8_t iprioC3C4 = iprioC4Tmp;
  uint16_t iidC3C5 = C2C5IsZero ? hvictl->dpr ? iidOnlyC5 : iidOnlyC1 : iidOnlyC5;
  uint8_t iprioC3C5 = iprioC3C5Tmp;

  if (candidate_no_valid) {
    vstopi->val = 0;
  } else {
    if (candidate123 & !candidate45) {
      vstopi->iid = iidOnlyC1;
    } else if (onlyC4Enable) {
      vstopi->iid = iidOnlyC4;
    } else if (onlyC5Enable) {
      vstopi->iid = iidOnlyC5;
    } else if (C1C4Enable) {
      vstopi->iid = iidC1C4;
    } else if (C1C5Enable) {
      vstopi->iid = iidC1C5;
    } else if (C2C4Enable) {
      vstopi->iid = iidC2C4;
    } else if (C3C4Enable) {
      vstopi->iid = iidC3C4;
    } else if (C3C5Enable) {
      vstopi->iid = iidC3C5;
    }

    if (hvictl->ipriom == 0) {
      vstopi->iprio = 1;
    } else {
      if (onlyC1Enable) {
        vstopi->iprio = iprioOnlyC1;
      } else if (onlyC2Enable) {
        vstopi->iprio = iprioOnlyC2;
      } else if (onlyC3Enable) {
        vstopi->iprio = iprioOnlyC3;
      } else if (onlyC4Enable) {
        vstopi->iprio = iprioOnlyC4;
      } else if (onlyC5Enable) {
        vstopi->iprio = iprioOnlyC5;
      } else if (C1C4Enable) {
        vstopi->iprio = iprioC1C4;
      } else if (C1C5Enable) {
        vstopi->iprio = iprioC1C5;
      } else if (C2C4Enable) {
        vstopi->iprio = iprioC2C4;
      } else if (C3C4Enable) {
        vstopi->iprio = iprioC3C4;
      } else if (C3C5Enable) {
        vstopi->iprio = iprioC3C5;
      }
    }
  }
}
#endif

/**
 * Read/Write about *iregi in NEMU, when *iselect in
 * AIA      Window: vsiregi is inaccessable in spec.
 * IMISC    Window: miregi/vsiregi/siregi is not unimplemented.
 * SMCDELEG Window: mhpmcounter mapped sireg is not unimplemented(read-only zero in NEMU).
 * OTHER    Window: rise II exception.
 * For the above cases, NEMU returns 0 when read and ignore the write or raise exception.
 * CTR Window(feature) : When vsiselect holds a value in 0x200..0x2FF, the vsireg* registers provide
 *                       access to the same CTR entry register state as the analogous sireg* registers.
 *                       There is not a separate set of entry registers for V=1.
 */

#ifdef CONFIG_RV_IMSIC
bool iselect_is_major_ip(uint64_t iselect) {
  return (iselect > ISELECT_2F_MASK) && (iselect <= ISELECT_3F_MASK) && !(iselect & 0x1);
}
#endif

#if defined(CONFIG_RV_SMCSRIND)
static inline bool iselect_is_imsic_window(uint64_t iselect) {
  return iselect > ISELECT_6F_MASK && iselect <= ISELECT_MAX_MASK;
}
#endif

#ifdef CONFIG_RV_SMCSRIND
static inline bool iselect_is_smcdeleg(uint64_t iselect) {
  return iselect >= SISELECT_SMCDELEG_START && iselect <= SISELECT_SMCDELEG_END;
}
#endif

#ifdef CONFIG_RV_SMCDELEG
static inline bool smcdeleg_counter_delegated(uint64_t iselect) {
  if (!iselect_is_smcdeleg(iselect) || iselect == SISELECT_SMCDELEG_UNUSED) {
    return false;
  }
  return (mcounteren->val >> (iselect - SISELECT_SMCDELEG_START)) & 0x1;
}

static inline word_t smcdeleg_read_sireg(uint64_t iselect) {
  if (iselect == SISELECT_SMCDELEG_START) {
    difftest_skip_ref();
    return get_mcycle();
  }
  else if (iselect == SISELECT_SMCDELEG_INSTRET) {
    difftest_skip_ref();
    return get_minstret();
  }
  else if (iselect >= SISELECT_SMCDELEG_HPMCOUNTER_3 && iselect <= SISELECT_SMCDELEG_END) {
    difftest_skip_ref();
    return csr_array[CSR_MHPMCOUNTER_BASE + (iselect - SISELECT_SMCDELEG_HPMCOUNTER_3)];
  } // Return 0 for unimplemented mhpmcounteri.
  return 0;
}

static inline word_t smcdeleg_read_sireg2(uint64_t iselect) {
  if (iselect == SISELECT_SMCDELEG_START) {
    return mcyclecfg->val & SMCDELEG_CFG_MASK;
  }
  else if (iselect == SISELECT_SMCDELEG_INSTRET) {
    return minstretcfg->val & SMCDELEG_CFG_MASK;
  }
  else if (iselect >= SISELECT_SMCDELEG_HPMEVENT_3 && iselect <= SISELECT_SMCDELEG_END) {
    return csr_array[CSR_MHPMEVENT_BASE + (iselect - SISELECT_SMCDELEG_HPMEVENT_3)] & SMCDELEG_HPMEVENT_MASK;
  }
  return 0;
}
#endif // CONFIG_RV_SMCDELEG

static word_t csr_read(uint32_t csrid) {
  word_t *src = csr_decode(csrid);
  switch (csrid) {
    /************************* Unprivileged and User-Level CSRs *************************/
#ifndef CONFIG_FPU_NONE
    case CSR_FFLAGS: return fcsr->fflags.val & FFLAGS_MASK;
    case CSR_FRM: return fcsr->frm & FRM_MASK;
    case CSR_FCSR: return fcsr->val & FCSR_MASK;
#endif // CONFIG_FPU_NONE

#ifdef CONFIG_RV_CFI
    case CSR_SSP: return ssp->val & SSP_MASK;
#endif

#ifdef CONFIG_RVV
    case CSR_VCSR: return (vxrm->val & 0x3) << 1 | (vxsat->val & 0x1);
#endif // CONFIG_RVV

#ifdef CONFIG_RV_ZICNTR
    case CSR_CYCLE:
      // NEMU emulates a hart with CPI = 1.
      difftest_skip_ref();
      return get_mcycle();
#ifdef CONFIG_RV_CSR_TIME
    case CSR_TIME:
      difftest_skip_ref();
      IFDEF(CONFIG_RVH, if (cpu.v) return get_htime());
      return get_mtime();
#endif // CONFIG_RV_CSR_TIME
    case CSR_INSTRET:
      // The number of retired instruction should be the same between dut and ref.
      // But instruction counter of NEMU is not accurate when enabling Performance optimization.
      difftest_skip_ref();
      return get_minstret();
#endif // CONFIG_RV_ZICNTR

#ifdef CONFIG_RVV
    case CSR_VLENB: return VLEN >> 3;
#endif // CONFIG_RVV

    /************************* Supervisor-Level CSRs *************************/
    case CSR_SSTATUS: return sstatus_read(false, false);

#ifdef CONFIG_RV_CFI
    case CSR_SENVCFG:
    {
      word_t senvcfg_out = senvcfg->val;
      if (!menvcfg->sse) {
        senvcfg_out &= ~SENVCFG_WMASK_SSE;
      }
#ifdef CONFIG_RVH
      if (cpu.v && !henvcfg->sse) {
        senvcfg_out &= ~SENVCFG_WMASK_SSE;
      }
#endif // CONFIG_RVH
      return senvcfg_out & SENVCFG_WMASK;
    }
#endif // CONFIG_RV_CFI

#ifdef CONFIG_RV_SMSTATEEN
    case CSR_SSTATEEN0 ... CSR_SSTATEEN3:
    {
      mstateen1_t *mstateenx = (mstateen1_t *)&csr_array[CSR_MSTATEEN0 + (csrid - CSR_SSTATEEN0)];
      sstateen1_t *sstateenx = (sstateen1_t *)&csr_array[CSR_SSTATEEN0 + (csrid - CSR_SSTATEEN0)];
#ifdef CONFIG_RVH
      hstateen1_t *hstateenx = (hstateen1_t *)&csr_array[CSR_HSTATEEN0 + (csrid - CSR_SSTATEEN0)];
      if (cpu.v) return sstateenx->val & hstateenx->val & mstateenx->val;
#endif // CONFIG_RVH
      return sstateenx->val & mstateenx->val;
    }
#endif // CONFIG_RV_SMSTATEEN

    case CSR_SIE:
      IFDEF(CONFIG_RVH, if (cpu.v) return get_vsie());
      return non_vmode_get_sie();
    case CSR_STVEC:
      IFDEF(CONFIG_RVH, if (cpu.v) return vstvec->val);
      return stvec->val;
    case CSR_SSCRATCH:
      IFDEF(CONFIG_RVH, if (cpu.v) return vsscratch->val);
      return sscratch->val;
    case CSR_SEPC:
      IFDEF(CONFIG_RVH, if (cpu.v) return vsepc->val);
      return sepc->val;
    case CSR_SCAUSE:
      IFDEF(CONFIG_RVH, if (cpu.v) return vscause->val);
      return scause->val;
    case CSR_STVAL:
      IFDEF(CONFIG_RVH, if (cpu.v) return vstval->val);
      return stval->val;
    case CSR_SIP:
      IFDEF(CONFIG_RVH, if (cpu.v) return get_vsip());
      IFNDEF(CONFIG_RVH, difftest_skip_ref());
      return non_vmode_get_sip();
#ifdef CONFIG_RV_SSTC
    case CSR_STIMECMP:
      IFDEF(CONFIG_RVH, if (cpu.v) return vstimecmp->val);
      return stimecmp->val;
#endif // CONFIG_RV_SSTC
#ifdef CONFIG_RV_SMCDELEG
    case CSR_SCOUNTINHIBIT:
      return mcountinhibit->val & mcounteren->val & MCOUNTINHIBIT_MASK;
#endif // CONFIG_RV_SMCDELEG
#ifdef CONFIG_RV_SSCOFPMF
    case CSR_SCOUNTOVF:
      if (cpu.mode == MODE_M) return scountovf->val;
      IFDEF(CONFIG_RVH, else if (cpu.v && cpu.mode == MODE_S) return (mcounteren->val & hcounteren->val & scountovf->val));
      else if (cpu.mode == MODE_S) return (mcounteren->val & scountovf->val);
#endif // CONFIG_RV_SSCOFPMF

#ifdef CONFIG_RV_IMSIC
    case CSR_STOPI:
      if (cpu.v) return cpu.old_vstopi;
      return cpu.old_stopi;
    case CSR_STOPEI:
      if (cpu.v) return imsic_read_topei(imsic_guest_file(), cpu.old_vstopei);
      return imsic_read_topei(cpu.imsic_s, cpu.old_stopei);
#endif // CONFIG_RV_IMSIC

#ifdef CONFIG_RV_SMCSRIND
    case CSR_SISELECT:
      IFDEF(CONFIG_RVH, if (cpu.v) return vsiselect->val);
      return siselect->val;
    case CSR_SIREG:
    { // VS-mode sireg accesses the selected guest interrupt file.
      if (cpu.v) {
#ifdef CONFIG_RV_IMSIC
        if (iselect_is_imsic_window(vsiselect->val)) {
          return imsic_indirect_read(imsic_guest_file(), vsiselect->val);
        }
#endif // CONFIG_RV_IMSIC
        return 0;
      }
#ifdef CONFIG_RV_SMCDELEG
      if (iselect_is_smcdeleg(siselect->val)) {
        return smcdeleg_read_sireg(siselect->val);
      }
#endif // CONFIG_RV_SMCDELEG
#ifdef CONFIG_RV_IMSIC
      if (iselect_is_major_ip(siselect->val)) {
        return cpu.SIprios_rdata->iprios[(siselect->val - ISELECT_2F_MASK - 1) >> 1].val;
      }
      if (iselect_is_imsic_window(siselect->val)) {
        return imsic_indirect_read(cpu.imsic_s, siselect->val);
      }
#endif // CONFIG_RV_IMSIC
      return 0;
    }

#ifdef CONFIG_RV_SMCDELEG
    case CSR_SIREG2:
    { // Don't care vsireg2, and vsireg2 in SMCDELEG window is inaccessible.
      if (cpu.v) { return 0; }
      return smcdeleg_read_sireg2(siselect->val);
    }
#endif // CONFIG_RV_SMCDELEG
#endif // CONFIG_RV_SMCSRIND
    case CSR_SATP:
      IFDEF(CONFIG_RVH, if (cpu.v) return vsatp->val);
      return satp->val;

#ifdef CONFIG_RV_SDTRIG
    case CSR_SCONTEXT: return scontext->val & SCONTEXT_MASK;
#endif // CONFIG_RV_SDTRIG

    /************************* Hypervisor and VS CSRs *************************/
#ifdef CONFIG_RVH
    case CSR_VSSTATUS: return sstatus_read(true, false);

    case CSR_VSIE: return get_vsie();
    case CSR_VSIP: return get_vsip();
    case CSR_HEDELEG: return hedeleg->val & HEDELEG_MASK;
    case CSR_HIDELEG: return get_hideleg();
    case CSR_HIE: return get_hie();
    case CSR_HGEIE: return hgeie->val & HGEIE_MASK;
#ifdef CONFIG_RV_AIA
    case CSR_HVIEN: return hvien->val & HVIEN_MASK;
#endif
    case CSR_HENVCFG:
    {
      uint64_t henvcfg_out = henvcfg->val;
      /* henvcfg fields are read-only zero when the corresponding menvcfg
       * field is disabled. */
      henvcfg_out &= menvcfg->val |
        ~(MENVCFG_RMASK_STCE | MENVCFG_RMASK_DTE | MENVCFG_RMASK_PBMTE |
          MENVCFG_RMASK_SSE);
      return henvcfg_out & HENVCFG_WMASK;
    }

#ifdef CONFIG_RV_SMSTATEEN
    case CSR_HSTATEEN0 ... CSR_HSTATEEN3:
    {
      mstateen1_t *mstateenx = (mstateen1_t *)&csr_array[CSR_MSTATEEN0 + (csrid - CSR_HSTATEEN0)];
      hstateen1_t *hstateenx = (hstateen1_t *)&csr_array[CSR_HSTATEEN0 + (csrid - CSR_HSTATEEN0)];
      return hstateenx->val & mstateenx->val;
    }
#endif // CONFIG_RV_SMSTATEEN

    case CSR_HIP: return get_hip();
    case CSR_HVIP: return hvip->val & HVIP_MASK;

#ifdef CONFIG_RV_SDTRIG
    case CSR_HCONTEXT: return mcontext->val & MCONTEXT_MASK;
#endif // CONFIG_RV_SDTRIG

#ifdef CONFIG_RV_IMSIC
    case CSR_HGEIP: return get_hgeip();
#else
    case CSR_HGEIP: return hgeip->val & HGEIP_MASK;
#endif
#ifdef CONFIG_RV_IMSIC
    case CSR_VSTOPI: return cpu.old_vstopi;
    case CSR_VSTOPEI: return imsic_read_topei(imsic_guest_file(), cpu.old_vstopei);
    case CSR_VSIREG: return imsic_indirect_read(imsic_guest_file(), vsiselect->val);
#endif
#endif // CONFIG_RVH

    /************************* Machine-Level CSRs *************************/
    case CSR_MENVCFG: return menvcfg->val & MENVCFG_RMASK;
    case CSR_MSTATUS: return mstatus_read();

#ifdef CONFIG_RV_AIA
    case CSR_MVIEN: return mvien->val & MVIEN_MASK;
    case CSR_MVIP: return get_mvip();
#ifdef CONFIG_RV_IMSIC
    case CSR_MTOPI: return cpu.old_mtopi;
    case CSR_MTOPEI: return imsic_read_topei(cpu.imsic_m, cpu.old_mtopei);
    case CSR_MIREG:
    {
      bool miselect_is_major_ip = iselect_is_major_ip(miselect->val);
      if (miselect_is_major_ip) {
        return cpu.MIprios_rdata->iprios[(miselect->val - ISELECT_2F_MASK - 1) >> 1].val;
      }
      if (iselect_is_imsic_window(miselect->val)) {
        return imsic_indirect_read(cpu.imsic_m, miselect->val);
      }
      return 0;
    }
#endif
#endif // CONFIG_RV_AIA

    case CSR_MIP:
#ifndef CONFIG_RVH
        difftest_skip_ref();
        return mip->val;
#else
        return get_mip();
#endif

#ifdef CONFIG_RV_PMP_CSR
    case CSR_PMPADDR_BASE ... CSR_PMPADDR_BASE+CSR_PMPADDR_MAX_NUM-1:
    {
      int idx = (src - &csr_array[CSR_PMPADDR_BASE]);
      if (idx >= CONFIG_RV_PMP_ACTIVE_NUM) {
        // CSRs of inactive pmp entries are read-only zero.
        return 0;
      }

      uint8_t cfg = pmpcfg_from_index(idx);
        ref_log_cpu("pmp addr read %d : 0x%016lx", idx,
          (cfg & PMP_A) >= PMP_NAPOT ? *src | (~pmp_tor_mask() >> 1) : *src & pmp_tor_mask());
      if ((cfg & PMP_A) >= PMP_NAPOT)
        return *src | (~pmp_tor_mask() >> 1);
      else
        return *src & pmp_tor_mask();


    // No need to handle read pmpcfg specifically, because
    // - pmpcfg CSRs are all initialized to zero.
    // - writing to inactive pmpcfg CSRs is handled.
    }
#endif // CONFIG_RV_PMP_CSR

#ifdef CONFIG_RV_PMA_CSR
    case CSR_PMAADDR_BASE ... CSR_PMAADDR_BASE+CSR_PMAADDR_MAX_NUM-1:
    {
      int idx = (src - &csr_array[CSR_PMAADDR_BASE]);
      if (idx >= CONFIG_RV_PMA_ACTIVE_NUM) {
        return 0;
      }

      uint8_t cfg = pmacfg_from_index(idx);
      ref_log_cpu("pma addr read %d : 0x%016lx", idx,
          (cfg & PMA_A) >= PMA_NAPOT ? *src | (~pma_tor_mask() >> 1) : *src & pma_tor_mask());
      if ((cfg & PMA_A) >= PMA_NAPOT)
        return *src | (~pma_tor_mask() >> 1);
      else
        return *src & pma_tor_mask();

      // No need to handle read pmacfg specifically, because
      // - pmacfg CSRs are all initialized in init_pma().
      // - writing to inactive pmacfg CSRs is handled.
    }
#endif // CONFIG_RV_PMA_CSR

#ifdef CONFIG_RV_SMRNMI
    case CSR_MNEPC: return mnepc->val & (~0x1UL) ;
    case CSR_MNSTATUS: return mnstatus->val & MNSTATUS_MASK;
#endif // CONFIG_RV_SMRNMI

#ifdef CONFIG_RV_SDTRIG
    case CSR_TINFO: return get_tinfo();
    case CSR_TDATA1: return get_tdata1(cpu.TM);
    case CSR_TDATA2: return get_tdata2(cpu.TM);
    case CSR_MCONTEXT: return mcontext->val & MCONTEXT_MASK;
    case CSR_TDATA3: return get_tdata3(cpu.TM);
#endif // CONFIG_RV_SDTRIG

    case CSR_MCYCLE:
      // NEMU emulates a hart with CPI = 1.
      difftest_skip_ref();
      return get_mcycle();
    case CSR_MINSTRET:
      // The number of retired instruction should be the same between dut and ref.
      // But instruction counter of NEMU is not accurate when enabling Performance optimization.
      difftest_skip_ref();
      return get_minstret();
    /************************* All Others Normal CSRs *************************/
    default: return *src;
  }
}

#ifdef CONFIG_RVV
void vcsr_write(uint32_t addr,  rtlreg_t *src) {
  word_t *dest = csr_decode(addr);
  *dest = *src;
}
void vcsr_read(uint32_t addr,  rtlreg_t *dest) {
  word_t *src = csr_decode(addr);
  *dest = *src;
}
#endif // CONFIG_RVV

void disable_time_intr() {
#ifdef CONFIG_RVH
  if (cpu.v) {
    Log("Disabled virtualized-supervisor time interruption\n");
    mie->vstie = 0;
    return;
  }
#endif
  Log("Disabled machine/supervisor/virtualized-supervisor time interruption\n");
  mie->mtie = 0;
  mie->stie = 0;
  mie->vstie = 0;
}

#ifdef CONFIG_RVH
void update_vsatp(const vsatp_t new_val) {
#ifdef CONFIG_RV_SV48
  if (new_val.mode == SATP_MODE_BARE || new_val.mode == SATP_MODE_Sv39 || new_val.mode == SATP_MODE_Sv48)
#else
  if (new_val.mode == SATP_MODE_BARE || new_val.mode == SATP_MODE_Sv39)
#endif // CONFIG_RV_SV48
    vsatp->mode = new_val.mode;
  vsatp->asid = new_val.asid;
  switch (hgatp->mode) {
    case HGATP_MODE_BARE:
      vsatp->ppn = new_val.ppn & VSATP_PPN_HGATP_BARE_MASK;
      break;
    case HGATP_MODE_Sv39x4:
      vsatp->ppn = new_val.ppn & VSATP_PPN_HGATP_Sv39x4_MASK;
      break;
#ifdef CONFIG_RV_SV48
    case HGATP_MODE_Sv48x4:
      vsatp->ppn = new_val.ppn & VSATP_PPN_HGATP_Sv48x4_MASK;
      break;
#endif // CONFIG_RV_SV48
    default:
      panic("HGATP.mode is illegal value(%lx), when write vsatp\n", (uint64_t)hgatp->mode);
      break;
  }
}
#endif

static void csr_write(uint32_t csrid, word_t src) {
  word_t *dest = csr_decode(csrid);
  IFDEF(CONFIG_SHARE, csr_difftest_mark_dirty());
  switch (csrid) {
    /************************* Unprivileged and User-Level CSRs *************************/
#ifndef CONFIG_FPU_NONE
    case CSR_FFLAGS:
      *dest = src & FFLAGS_MASK;
      fcsr->val = (frm->val)<<5 | fflags->val;
      break;
    case CSR_FRM:
      *dest = src & FRM_MASK;
      fcsr->val = (frm->val)<<5 | fflags->val;
      break;
    case CSR_FCSR:
      *dest = src & FCSR_MASK;
      fflags->val = src & FFLAGS_MASK;
      frm->val = ((src)>>5) & FRM_MASK;
      break;
#endif // CONFIG_FPU_NONE

#ifdef CONFIG_RV_CFI
    case CSR_SSP:
      ssp->val = src & SSP_MASK;
      break;
#endif

#ifdef CONFIG_RVV
    case CSR_VSTART: *dest = src & (VLEN - 1); break;
    case CSR_VXSAT: *dest = src & 0b1; vcsr->val = (vxrm->val) << 1 | vxsat->val; break;
    case CSR_VXRM: *dest = src & 0b11; vcsr->val = (vxrm->val) << 1 | vxsat->val; break;
    case CSR_VCSR: *dest = src & 0b111; vxrm->val = (src >> 1) & 0b11; vxsat->val = src & 0b1; break;
#endif // CONFIG_RVV

#ifdef CONFIG_RV_AME
    case CSR_XMCSR:
      *dest = src & 0xfff;
      msaten->val = (src >> 11) & 0b1;
      mfrm->val = (src >> 8) & 0b111;
      mfflags->val = (src >> 3) & 0b11111;
      msat->val = (src >> 2) & 0b1;
      mxrm->val = src & 0b11;
      break;
    case CSR_XMXRM:
      *dest = src & 0b11;
      mcsr->val = (msaten->val) << 11 | (mfrm->val) << 8 | (mfflags->val) << 3 | (msat->val) << 2 | mxrm->val;
      break;
    case CSR_XMSAT:
      *dest = src & 0b1;
      mcsr->val = (msaten->val) << 11 | (mfrm->val) << 8 | (mfflags->val) << 3 | (msat->val) << 2 | mxrm->val;
      break;
    case CSR_XMFFLAGS:
      *dest = src & 0b11111;
      mcsr->val = (msaten->val) << 11 | (mfrm->val) << 8 | (mfflags->val) << 3 | (msat->val) << 2 | mxrm->val;
      break;
    case CSR_XMFRM:
      *dest = src & 0b111;
      mcsr->val = (msaten->val) << 11 | (mfrm->val) << 8 | (mfflags->val) << 3 | (msat->val) << 2 | mxrm->val;
      break;
    case CSR_XMSATEN:
      *dest = src & 0b1;
      mcsr->val = (msaten->val) << 11 | (mfrm->val) << 8 | (mfflags->val) << 3 | (msat->val) << 2 | mxrm->val;
      break;
#endif // CONFIG_RV_AME

    /************************* Supervisor-Level CSRs *************************/
    case CSR_SSTATUS:
    {
      IFDEF(CONFIG_RV_SSDBLTRP, bool write_sdt = false);
      sstatus_t new_val = (sstatus_t)src;
#ifdef CONFIG_RVH
      if (cpu.v) {
        uint64_t sstatus_wmask = SSTATUS_WMASK;
#ifdef CONFIG_RV_SSDBLTRP
        // when menvcfg or henvcfg.DTE close,  vsstatus.SDT is read-only
        write_sdt = new_val.sdt && menvcfg->dte && henvcfg->dte;
        if (!(menvcfg->dte && henvcfg->dte)) {
          sstatus_wmask &= ~SSTATUS_SDT;
        }
#endif //CONFIG_RV_SSDBLTRP
        vsstatus->val = mask_bitset(vsstatus->val, sstatus_wmask, new_val.val);
#ifdef CONFIG_RV_SSDBLTRP
        if (write_sdt) { vsstatus->sie = 0; }
#endif //CONFIG_RV_SSDBLTRP
        break;
      }
#endif // CONFIG_RVH
      uint64_t sstatus_wmask = SSTATUS_WMASK;
#ifdef CONFIG_RV_SSDBLTRP
      // when menvcfg or henvcfg.DTE close,  vsstatus.SDT is read-only
      write_sdt = new_val.sdt;
      if (menvcfg->dte == 0 ) {
        sstatus_wmask &= ~SSTATUS_SDT;
        write_sdt = mstatus->sdt;
      }
#endif //CONFIG_RV_SSDBLTRP
      mstatus->val = mask_bitset(mstatus->val, sstatus_wmask, new_val.val); // xiangshan pass mstatus.rdata ,so clear mstatus->sdt
#ifdef CONFIG_RV_SSDBLTRP
      if (write_sdt) { mstatus->sie = 0; }
#endif //CONFIG_RV_SSDBLTRP
      break;
    }

    case CSR_SCOUNTEREN: scounteren->val = mask_bitset(scounteren->val, COUNTEREN_MASK, src); break;

    case CSR_SENVCFG:
    {
      word_t senvcfg_wmask =
        SENVCFG_WMASK & (~MENVCFG_WMASK_CBIE) & (~SENVCFG_WMASK_PMM);
#ifdef CONFIG_RV_CFI
      if (!menvcfg->sse) {
        senvcfg_wmask &= ~SENVCFG_WMASK_SSE;
      }
#ifdef CONFIG_RVH
      if (cpu.v && !henvcfg->sse) {
        senvcfg_wmask &= ~SENVCFG_WMASK_SSE;
      }
#endif // CONFIG_RVH
#endif // CONFIG_RV_CFI
      senvcfg->val = mask_bitset(senvcfg->val, senvcfg_wmask, src);
      if (((senvcfg_t*)&src)->cbie != 0b10) { // 0b10 is reserved
        senvcfg->val = mask_bitset(senvcfg->val, MENVCFG_WMASK_CBIE, src);
      }
      if (((senvcfg_t*)&src)->pmm != 0b01) { // 0b01 is reserved
        senvcfg->val = mask_bitset(senvcfg->val, SENVCFG_WMASK_PMM, src);
      }
      riscv64_zicfilp_refresh_elp();
      break;
    }

#ifdef CONFIG_RV_SMCDELEG
    case CSR_SCOUNTINHIBIT:
    {
      word_t scountinhibit_mask = mcounteren->val & MCOUNTINHIBIT_MASK;
      word_t new_mcountinhibit = mask_bitset(mcountinhibit->val, scountinhibit_mask, src);
      update_counter_inhibit(new_mcountinhibit & MCOUNTINHIBIT_MASK, CSR_MCOUNTINHIBIT);
      mcountinhibit->val = new_mcountinhibit;
      break;
    }
#endif // CONFIG_RV_SMCDELEG

#ifdef CONFIG_RV_SMSTATEEN
    case CSR_SSTATEEN0: *dest = src & SSTATEEN0_WMASK; break;
    case CSR_SSTATEEN1 ... CSR_SSTATEEN3: *dest = src & SSTATEENX_WMASK; break;

#endif // CONFIG_RV_SMSTATEEN

    case CSR_SIE:
      IFDEF(CONFIG_RVH, if (cpu.v) {set_vsie(src); break;});
      non_vmode_set_sie(src);
      break;

    case CSR_STVEC:
      IFDEF(CONFIG_RVH, if (cpu.v) {set_tvec((word_t*)vstvec, src); break;});
      set_tvec(dest, src);
      break;

    case CSR_SSCRATCH:
      IFDEF(CONFIG_RVH, if (cpu.v) {vsscratch->val = src; break;});
      sscratch->val = src;
      break;

    case CSR_SEPC:
      IFDEF(CONFIG_RVH, if(cpu.v) {vsepc->val = src & (~0x1UL); break;});
      sepc->val = src & (~0x1UL);
      break;

    case CSR_SCAUSE:
      IFDEF(CONFIG_RVH, if (cpu.v) {vscause->val = src; break;});
      scause->val = src;
      break;

    case CSR_STVAL:
      IFDEF(CONFIG_RVH, if (cpu.v) {vstval->val = src; break;});
      stval->val = src;
      break;

    case CSR_SIP:
      IFDEF(CONFIG_RVH, if (cpu.v) {set_vsip(src); break;});
      non_vmode_set_sip(src);
      break;

#ifdef CONFIG_RV_SSTC
    case CSR_STIMECMP:
      IFDEF(CONFIG_RVH, if (cpu.v) {vstimecmp->val = src; break;});
      stimecmp->val = src;
      break;
#endif // CONFIG_RV_SSTC

#ifdef CONFIG_RV_IMSIC
    case CSR_SISELECT:
      #ifdef CONFIG_RVH
      if (cpu.v) {
        if (src <= VSISELECT_MAX) {
          vsiselect->val = src;
        }
        break;
      }
      #endif // CONFIG_RVH
      if (src <= SISELECT_MAX) siselect->val = src;
      break;
#endif // CONFIG_RV_IMSIC


    case CSR_SATP:
#ifdef CONFIG_RVH
      if (cpu.v) {
        vsatp_t new_val;
        new_val.val = src;
        // legal mode
#ifdef CONFIG_RV_SV48
        if (new_val.mode == SATP_MODE_BARE || new_val.mode == SATP_MODE_Sv39 || new_val.mode == SATP_MODE_Sv48)
#else
        if (new_val.mode == SATP_MODE_BARE || new_val.mode == SATP_MODE_Sv39)
#endif // CONFIG_RV_SV48
        {
          update_vsatp(new_val);
        }
        break;
      }
#endif // CONFIG_RVH

      // Only support Sv39 && Sv48(can configure), ignore write that sets other mode
#ifdef CONFIG_RV_SV48
      if ((src & SATP_SV39_MASK) >> 60 == 9 || (src & SATP_SV39_MASK) >> 60 == 8 || (src & SATP_SV39_MASK) >> 60 == 0)
#else
      if ((src & SATP_SV39_MASK) >> 60 == 8 || (src & SATP_SV39_MASK) >> 60 == 0)
#endif // CONFIG_RV_SV48
        *dest = MASKED_SATP(src);
      break;

    case CUSTOM_CSR_SBPCTL: *dest = src & CUSTOM_CSR_SBPCTL_WMASK; break;
    case CUSTOM_CSR_SPFCTL: *dest = src & CUSTOM_CSR_SPFCTL_WMASK; break;
    case CUSTOM_CSR_SLVPREDCTL: *dest = src & CUSTOM_CSR_SLVPREDCTL_WMASK; break;
    case CUSTOM_CSR_SMBLOCKCTL: *dest = src & CUSTOM_CSR_SMBLOCKCTL_WMASK; break;
    IFDEF(CONFIG_RV_SVINVAL, case CUSTOM_CSR_SRNCTL: *dest = src & CUSTOM_CSR_SRNCTL_WMASK; break;)

#ifdef CONFIG_RV_IMSIC
    case CSR_STOPI: return;
    case CSR_STOPEI:
    {
      if (cpu.v) {
        ImsicFile *file = imsic_guest_file();
        uint64_t topei = imsic_read_topei(file, cpu.old_vstopei);
        imsic_claim_topei(file, topei);
      } else {
        uint64_t topei = imsic_read_topei(cpu.imsic_s, cpu.old_stopei);
        imsic_claim_topei(cpu.imsic_s, topei);
      }
      break;
    }
#endif // CONFIG_RV_IMSIC

#ifdef CONFIG_RV_SMCSRIND
    case CSR_SIREG:
    {
      if (cpu.v) {
#ifdef CONFIG_RV_IMSIC
        if (iselect_is_imsic_window(vsiselect->val)) {
          imsic_indirect_write(imsic_guest_file(), vsiselect->val, src);
        }
#endif // CONFIG_RV_IMSIC
        break;
      }
#ifdef CONFIG_RV_SMCDELEG
      if (iselect_is_smcdeleg(siselect->val)) {
        if (siselect->val == SISELECT_SMCDELEG_START) {
          mcycle->val = set_mcycle(src);
        }
        else if (siselect->val == SISELECT_SMCDELEG_INSTRET) {
          minstret->val = set_minstret(src);
        }
        else if (siselect->val >= SISELECT_SMCDELEG_HPMCOUNTER_3 && siselect->val <= SISELECT_SMCDELEG_END) {
          csr_array[CSR_MHPMCOUNTER_BASE + (siselect->val - SISELECT_SMCDELEG_HPMCOUNTER_3)] = src;
        } // only-read 0 for unimplemented mhpmcounters.
        break;
      }
#endif // CONFIG_RV_SMCDELEG
#ifdef CONFIG_RV_IMSIC
      if (iselect_is_major_ip(siselect->val)) {
        cpu.SIprios->iprios[(siselect->val - ISELECT_2F_MASK - 1) >> 1].val = src;
        update_siprios();
      } else if (iselect_is_imsic_window(siselect->val)) {
        imsic_indirect_write(cpu.imsic_s, siselect->val, src);
      }
#endif // CONFIG_RV_IMSIC
      break;
    }
    case CSR_SIREG2:
    {
      if (cpu.v) { break; } // Don't care vsireg2.
#ifdef CONFIG_RV_SMCDELEG
      if (iselect_is_smcdeleg(siselect->val)) {
        if (siselect->val == SISELECT_SMCDELEG_START) {
          word_t new_val = mask_bitset(mcyclecfg->val, SMCDELEG_CFG_MASK, src);
          update_counter_inhibit(new_val, CSR_MCYCLECFG);
          mcyclecfg->val = new_val;
        }
        else if (siselect->val == SISELECT_SMCDELEG_INSTRET) {
          word_t new_val = mask_bitset(minstretcfg->val, SMCDELEG_CFG_MASK, src);
          update_counter_inhibit(new_val, CSR_MINSTRETCFG);
          minstretcfg->val = new_val;
        }
        else if (siselect->val >= SISELECT_SMCDELEG_HPMEVENT_3 && siselect->val <= SISELECT_SMCDELEG_END) {
          word_t *mhpmevent_dest = &csr_array[CSR_MHPMEVENT_BASE + (siselect->val - SISELECT_SMCDELEG_HPMEVENT_3)];
          mhpmevent3_t *mhpmevent = (mhpmevent3_t *)mhpmevent_dest;
          unsigned pre_op0 = mhpmevent->optype0;
          unsigned pre_op1 = mhpmevent->optype1;
          unsigned pre_op2 = mhpmevent->optype2;
          mhpmevent3_t new_val;
          new_val.val = mask_bitset(*mhpmevent_dest, SMCDELEG_HPMEVENT_MASK, src);
          *mhpmevent_dest = mask_bitset(*mhpmevent_dest, SMCDELEG_HPMEVENT_MASK, new_val.val);
          if (!hpmevent_op_islegal(new_val.optype0)) {
            mhpmevent->optype0 = pre_op0;
          }
          if (!hpmevent_op_islegal(new_val.optype1)) {
            mhpmevent->optype1 = pre_op1;
          }
          if (!hpmevent_op_islegal(new_val.optype2)) {
            mhpmevent->optype2 = pre_op2;
          }
#ifdef CONFIG_RV_SSCOFPMF
          scountovf->ofvec = (scountovf->ofvec & ~(1 << (siselect->val - SISELECT_SMCDELEG_HPMEVENT_3))) | (mhpmevent->of << (siselect->val - SISELECT_SMCDELEG_HPMEVENT_3));
#endif // CONFIG_RV_SSCOFPMF
        }
      }
#endif // CONFIG_RV_SMCDELEG
      break;
    }
#endif // CONFIG_RV_SMCSRIND

#ifdef CONFIG_RV_SDTRIG
    case CSR_SCONTEXT:
      *dest = src & SCONTEXT_MASK;
      // Execute triggers are checked during decode, so context updates must
      // invalidate cached decodes before the next instruction.
      set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
      break;
#endif // CONFIG_RV_SDTRIG

    /************************* Hypervisor and VS CSRs *************************/
#ifdef CONFIG_RVH

    case CSR_VSSTATUS:
    {
      uint64_t vsstatus_wmask = SSTATUS_WMASK;
      vsstatus_t new_val = (vsstatus_t)src;
#ifdef CONFIG_RV_SSDBLTRP
      // when menvcfg or henvcfg.DTE close,  vsstatus.SDT is read-only
      bool write_sdt = new_val.sdt && menvcfg->dte && henvcfg->dte;
      if (!(menvcfg->dte && henvcfg->dte)) {
        vsstatus_wmask &= ~SSTATUS_SDT;
      }
#endif //CONFIG_RV_SSDBLTRP
      vsstatus->val = mask_bitset(vsstatus->val, vsstatus_wmask, new_val.val);
#ifdef CONFIG_RV_SSDBLTRP
      if (write_sdt) { vsstatus->sie = 0; }
#endif //CONFIG_RV_SSDBLTRP
      break;
    }

    case CSR_VSIE: set_vsie(src); break;
    case CSR_VSTVEC: set_tvec(dest, src); break;
    case CSR_VSEPC: vsepc->val = src & (~0x1UL); break;
    case CSR_VSIP: set_vsip(src); break;

#ifdef CONFIG_RV_SMCSRIND
    case CSR_VSISELECT:
      if (src <= VSISELECT_MAX) *dest = src;
      break;
#endif // CONFIG_RV_SMCSRIND

    case CSR_VSATP:
    {
      vsatp_t vsatp_new_val;
      vsatp_new_val.val = src;
      // Update vsatp without checking if vsatp.mode is legal, when hart is not in MODE_VS.
      update_vsatp(vsatp_new_val);
      set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
      break;
    }
    case CSR_HEDELEG: hedeleg->val = mask_bitset(hedeleg->val, HEDELEG_MASK, src); break;
    case CSR_HIDELEG: set_hideleg(src); break;
    case CSR_HSTATUS:
      hstatus->val = mask_bitset(hstatus->val, HSTATUS_WMASK & (~HSTATUS_WMASK_HUPMM), src);
      if (((hstatus_t*)&src)->hupmm != 0b01) { // 0b01 is reserved
        hstatus->val = mask_bitset(hstatus->val, HSTATUS_WMASK_HUPMM, src);
      }
      break;
    case CSR_HIE: mie->val = mask_bitset(mie->val, HIE_WMASK & (mideleg->val | MIDELEG_FORCED_MASK), src); break;
    case CSR_HCOUNTEREN: hcounteren->val = mask_bitset(hcounteren->val, COUNTEREN_MASK, src); break;

#ifdef CONFIG_RV_AIA
    case CSR_HVIEN: hvien->val = mask_bitset(hvien->val, HVIEN_MASK, src); break;
#endif // CONFIG_RV_AIA

    case CSR_HENVCFG:
    {
      word_t henvcfg_wmask =
        HENVCFG_WMASK & (~MENVCFG_WMASK_CBIE) & (~HENVCFG_WMASK_PMM);
#ifdef CONFIG_RV_CFI
      if (!menvcfg->sse) {
        henvcfg_wmask &= ~HENVCFG_WMASK_SSE;
      }
#endif // CONFIG_RV_CFI
      henvcfg->val = mask_bitset(henvcfg->val, henvcfg_wmask, src);
      if ((src & MENVCFG_WMASK_CBIE) != (0x20 & MENVCFG_WMASK_CBIE)) {
        henvcfg->val = mask_bitset(henvcfg->val, MENVCFG_WMASK_CBIE, src);
      }
      if (((henvcfg_t*)&src)->pmm != 0b01) { // 0b01 is reserved
        henvcfg->val = mask_bitset(henvcfg->val, HENVCFG_WMASK_PMM, src);
      }
#ifdef CONFIG_RV_SSDBLTRP
      if(henvcfg->dte == 0) {
        vsstatus->sdt = 0;
      }
#endif // CONFIG_RV_SSDBLTRP
      riscv64_zicfilp_refresh_elp();
      break;
    }

#ifdef CONFIG_RV_SMSTATEEN
    case CSR_HSTATEEN0: *dest = src & HSTATEEN0_WMASK; break;
    case CSR_HSTATEEN1 ... CSR_HSTATEEN3: *dest = src & HSTATEENX_WMASK; break;
#endif // CONFIG_RV_SMSTATEEN

    case CSR_HGATP:
    {
      hgatp_t hgatp_new_val;
      hgatp_new_val.val = src;
      // vmid and ppn WARL in the normal way, regardless of hgatp_new_val.mode
      hgatp->vmid = hgatp_new_val.vmid;
      // Make PPN[1:0] read only zero
      hgatp->ppn = hgatp_new_val.ppn & ~(rtlreg_t)3 & BITMASK(CONFIG_PADDRBITS - PAGE_SHIFT);

      // Only support Sv39x4 && Sv48x4(can configure), ignore write that sets other mode
#ifdef CONFIG_RV_SV48
      if (hgatp_new_val.mode == HGATP_MODE_Sv48x4 || hgatp_new_val.mode == HGATP_MODE_Sv39x4 || hgatp_new_val.mode == HGATP_MODE_BARE)
#else
      if (hgatp_new_val.mode == HGATP_MODE_Sv39x4 || hgatp_new_val.mode == HGATP_MODE_BARE)
#endif // CONFIG_RV_SV48
        hgatp->mode = hgatp_new_val.mode;
      // When MODE=Bare, software should set the remaining fields in hgatp to zeros, not hardware.
      set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
      break;
    }

    case CSR_HIP: hvip->val = mask_bitset(hvip->val, HIP_WMASK & (mideleg->val | MIDELEG_FORCED_MASK), src); break;
    case CSR_HVIP: hvip->val = mask_bitset(hvip->val, HVIP_MASK, src); break;

#ifdef CONFIG_RV_SDTRIG
    case CSR_HCONTEXT:
      mcontext->val = src & MCONTEXT_MASK;
      set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
      break;
#endif // CONFIG_RV_SDTRIG



#ifdef CONFIG_RV_IMSIC
    case CSR_VSTOPI: return;
    case CSR_VSTOPEI:
    {
      ImsicFile *file = imsic_guest_file();
      uint64_t topei = imsic_read_topei(file, cpu.old_vstopei);
      imsic_claim_topei(file, topei);
      break;
    }
    case CSR_VSIREG:
      imsic_indirect_write(imsic_guest_file(), vsiselect->val, src);
      break;
#endif // CONFIG_RV_IMSIC

#endif // CONFIG_RVH

    /************************* Machine-Level CSRs *************************/
    case CSR_MSTATUS:
    {
#ifdef CONFIG_RVH
      uint64_t mstatus_wmask = MSTATUS_WMASK;
      mstatus_t new_val = (mstatus_t) src;
      unsigned prev_mpp = mstatus->mpp;
      // only when reg.MDT is zero or wdata.MDT is zero , MIE can be explicitly written by 1
#ifdef CONFIG_RV_SMDBLTRP
      bool write_mdt = new_val.mdt;
#endif //CONFIG_RV_SMDBLTRP
#ifdef CONFIG_RV_SSDBLTRP
      // when menvcfg->DTE is zero, SDT field is read-only zero(allow write but read 0)
      bool write_sdt = new_val.sdt;
#endif //CONFIG_RV_SSDBLTRP
      mstatus->val = mask_bitset(mstatus->val, mstatus_wmask, new_val.val);
      if (mstatus->mpp == MODE_RS) {
        // MODE_RS is reserved. write will not take effect.
        mstatus->mpp = prev_mpp;
      }
      update_mmu_state(); // maybe write update mprv, mpp or mpv
#ifdef CONFIG_RV_SMDBLTRP
      // when MDT is explicitly written by 1, clear MIE
      if (write_mdt) { mstatus->mie = 0; }
#endif // CONFIG_RV_SMDBLTRP
#ifdef CONFIG_RV_SSDBLTRP
      if (write_sdt) { mstatus->sie = 0; }
#endif // CONFIG_RV_SSDBLTRP
#else // !CONFIG_RVH
      unsigned prev_mpp = mstatus->mpp;
      mstatus->val = mask_bitset(mstatus->val, MSTATUS_WMASK, src);
      // Need to do an extra check for mstatus.MPP:
      // xPP fields are WARL fields that can hold only privilege mode x
      // and any implemented privilege mode lower than x.
      // M-mode software can determine whether a privilege mode is implemented
      // by writing that mode to MPP then reading it back. If the machine
      // provides only U and M modes, then only a single hardware storage bit
      // is required to represent either 00 or 11 in MPP.
      if (mstatus->mpp == MODE_RS) {
        // MODE_RS is reserved. The write will not take effect.
        mstatus->mpp = prev_mpp;
      }
#endif // CONFIG_RVH
      break;
    }

#ifdef CONFIG_MISA_UNCHANGEABLE
    case CSR_MISA: break;
#endif // CONFIG_MISA_UNCHANGEABLE

    case CSR_MEDELEG: medeleg->val = mask_bitset(medeleg->val, MEDELEG_MASK, src); break;
    case CSR_MIDELEG: mideleg->val = mask_bitset(mideleg->val, MIDELEG_WMASK, src); break;
    case CSR_MIE: mie->val = mask_bitset(mie->val, MIE_MASK_BASE | MIE_MASK_H | LCOFI, src); break;
    case CSR_MTVEC: set_tvec(dest, src); break;
    case CSR_MCOUNTEREN: mcounteren->val = mask_bitset(mcounteren->val, COUNTEREN_MASK, src); break;

#ifdef CONFIG_RV_AIA
    case CSR_MVIEN: mvien->val = mask_bitset(mvien->val, MVIEN_MASK, src); break;
    case CSR_MVIP: set_mvip(src); break;
#endif // CONFIG_RV_AIA

    case CSR_MENVCFG:
      menvcfg->val = mask_bitset(menvcfg->val, MENVCFG_WMASK & (~MENVCFG_WMASK_CBIE) & (~MENVCFG_WMASK_PMM), src);
      if (((menvcfg_t*)&src)->cbie != 0b10) { // 0b10 is reserved
        menvcfg->val = mask_bitset(menvcfg->val, MENVCFG_WMASK_CBIE, src);
      }
      if (((menvcfg_t*)&src)->pmm != 0b01) { // 0b01 is reserved
        menvcfg->val = mask_bitset(menvcfg->val, MENVCFG_WMASK_PMM, src);
      }
      riscv64_zicfilp_refresh_elp();
      break;

#ifdef CONFIG_RV_CSR_MSECCFG
    case CSR_MSECCFG:
      mseccfg->val = mask_bitset(mseccfg->val, MSECCFG_WMASK & (~MSECCFG_WMASK_PMM), src);
      if (((mseccfg_t*)&src)->pmm != 0b01) { // 0b01 is reserved
        mseccfg->val = mask_bitset(mseccfg->val, MSECCFG_WMASK_PMM, src);
      }
      riscv64_zicfilp_refresh_elp();
      IFDEF(CONFIG_RV_CFI, set_sys_state_flag(SYS_STATE_UPDATE));
      break;
#endif // CONFIG_RV_CSR_MSECCFG

#ifdef CONFIG_RV_SMSTATEEN
    case CSR_MSTATEEN0: *dest = src & MSTATEEN0_WMASK; break;
    case CSR_MSTATEEN1 ... CSR_MSTATEEN3: *dest = src & MSTATEENX_WMASK; break;
#endif // CONFIG_RV_SMSTATEEN

#ifdef CONFIG_RV_CSR_MCOUNTINHIBIT
    case CSR_MCOUNTINHIBIT:
      update_counter_inhibit(src & MCOUNTINHIBIT_MASK, CSR_MCOUNTINHIBIT);
      mcountinhibit->val = mask_bitset(mcountinhibit->val, MCOUNTINHIBIT_MASK, src);
      break;
#endif // CONFIG_RV_CSR_MCOUNTINHIBIT

#ifdef CONFIG_RV_ZIHPM
    case CSR_MHPMEVENT_BASE ... CSR_MHPMEVENT_BASE+CSR_MHPMEVENT_NUM-1:
    {
      mhpmevent3_t *mhpmevent = (mhpmevent3_t *)dest;
      unsigned pre_op0 = mhpmevent->optype0;
      unsigned pre_op1 = mhpmevent->optype1;
      unsigned pre_op2 = mhpmevent->optype2;
      mhpmevent3_t new_val;
      new_val.val = src;
      *dest = src & MHPMEVENT_WMASK;
      if (!hpmevent_op_islegal(new_val.optype0)) {
        mhpmevent->optype0 = pre_op0;
      }
      if (!hpmevent_op_islegal(new_val.optype1)) {
        mhpmevent->optype1 = pre_op1;
      }
      if (!hpmevent_op_islegal(new_val.optype2)) {
        mhpmevent->optype2 = pre_op2;
      }
#ifdef CONFIG_RV_SSCOFPMF
      scountovf->ofvec = (scountovf->ofvec & ~(1 << (csrid - CSR_MHPMEVENT_BASE))) | (new_val.of << (csrid - CSR_MHPMEVENT_BASE));
#endif // CONFIG_RV_SSCOFPMF
      break;
    }
#endif // CONFIG_RV_ZIHPM

#ifdef CONFIG_RV_SMCNTRPMF
    case CSR_MCYCLECFG:
      update_counter_inhibit(src & SMCNTRPMF_WMASK, CSR_MCYCLECFG);
      *dest = src & SMCNTRPMF_WMASK;
      break;
    case CSR_MINSTRETCFG:
      update_counter_inhibit(src & SMCNTRPMF_WMASK, CSR_MINSTRETCFG);
      *dest = src & SMCNTRPMF_WMASK;
      break;
#endif // CONFIG_RV_SMCNTRPMF

    case CSR_MEPC: *dest = src & (~0x1UL); break;
    case CSR_MIP: set_mip(src); break;

#ifdef CONFIG_RV_SMCSRIND
    case CSR_MISELECT:
      if (src <= MISELECT_MAX) *dest = src;
      break;
#endif // CONFIG_RV_SMCSRIND

#ifdef CONFIG_RV_PMP_CSR
    case CSR_PMPCFG_BASE ... CSR_PMPCFG_BASE+CSR_PMPCFG_MAX_NUM-1:
    {
      // Logtr("Writing pmp config");

      int idx_base = (dest - &csr_array[CSR_PMPCFG_BASE]) * 4;

      int xlen = 64;
      word_t cfg_data = 0;
      for (int i = 0; i < xlen / 8; i ++ ) {
        if (idx_base + i >= CONFIG_RV_PMP_ACTIVE_NUM) {
          // CSRs of inactive pmp entries are read-only zero.
          break;
        }
        word_t oldCfg = pmpcfg_from_index(idx_base + i);
    #ifndef CONFIG_PMPTABLE_EXTENSION
        word_t cfg = ((src >> (i*8)) & 0xff) & (PMP_R | PMP_W | PMP_X | PMP_A | PMP_L);
    #endif // CONFIG_PMPTABLE_EXTENSION
    #ifdef CONFIG_PMPTABLE_EXTENSION
        /*
          * Consider the T-bit and C-bit of pmptable extension,
          * cancel original pmpcfg bit limit.
          */
        word_t cfg = ((src >> (i*8)) & 0xff);
    #endif // CONFIG_PMPTABLE_EXTENSION
        if ((oldCfg & PMP_L) == 0) {
          cfg &= ~PMP_W | ((cfg & PMP_R) ? PMP_W : 0); // Disallow R=0 W=1
          if (CONFIG_PMP_GRANULARITY != PMP_SHIFT && (cfg & PMP_A) == PMP_NA4)
            cfg |= PMP_NAPOT; // Disallow A=NA4 when granularity > 4
          cfg_data |= (cfg << (i*8));
        } else {
          cfg_data |= (oldCfg << (i*8));
        }
      }
      int idx = dest - &csr_array[CSR_PMPCFG_BASE];
      ref_log_cpu("write pmpcfg%d to %016lx", idx, cfg_data);

      *dest = cfg_data;
      mmu_refresh_pmp_cache();

      mmu_tlb_flush(0);
      break;
    }

    case CSR_PMPADDR_BASE ... CSR_PMPADDR_BASE+CSR_PMPADDR_MAX_NUM-1:
    {
      Logtr("Writing pmp addr");

      int idx = dest - &csr_array[CSR_PMPADDR_BASE];
      if (idx >= CONFIG_RV_PMP_ACTIVE_NUM) {
        // CSRs of inactive pmp entries are read-only zero.
        return;
      }

      word_t cfg = pmpcfg_from_index(idx);
      bool locked = cfg & PMP_L;
      // Note that the last pmp cfg do not have next_locked or next_tor
      bool next_locked = idx < (CONFIG_RV_PMP_ACTIVE_NUM - 1) && (pmpcfg_from_index(idx+1) & PMP_L);
      bool next_tor = idx < (CONFIG_RV_PMP_ACTIVE_NUM - 1) && (pmpcfg_from_index(idx+1) & PMP_A) == PMP_TOR;
      if (idx < CONFIG_RV_PMP_ACTIVE_NUM && !locked && !(next_locked && next_tor)) {
        *dest = src & (((word_t)1 << (CONFIG_PADDRBITS - PMP_SHIFT)) - 1);
      }
      ref_log_cpu("write pmp addr%d to %016lx",idx, *dest);
      mmu_refresh_pmp_cache();
      mmu_tlb_flush(0);
      break;
    }
#endif // CONFIG_RV_PMP_CSR

#ifdef CONFIG_RV_PMA_CSR
    case CSR_PMACFG_BASE ... CSR_PMACFG_BASE+CSR_PMACFG_MAX_NUM-1:
    {
      // Logtr("Writing pma config");

      int idx_base = (dest - &csr_array[CSR_PMACFG_BASE]) * 4;

      int xlen = 64;
      word_t cfg_data = 0;
      for (int i = 0; i < xlen / 8; i++) {
        if (idx_base + i >= CONFIG_RV_PMA_ACTIVE_NUM) {
          break;
        }
        word_t oldCfg = pmacfg_from_index(idx_base + i);
        word_t cfg = ((src >> (i*8)) & 0xff);
        if ((oldCfg & PMA_L) == 0) {
          cfg &= ~PMA_W | ((cfg & PMA_R) ? PMA_W : 0);
          if (CONFIG_PMA_GRANULARITY != PMA_SHIFT && (cfg & PMA_A) == PMA_NA4)
            cfg |= PMA_NAPOT;
          cfg_data |= (cfg << (i*8));
        } else {
          cfg_data |= (oldCfg << (i*8));
        }
      }
      int idx = dest - &csr_array[CSR_PMACFG_BASE];
      ref_log_cpu("write pmacfg%d to %016lx", idx, cfg_data);

      *dest = cfg_data;
      mmu_refresh_pma_cache();

      mmu_tlb_flush(0);
      break;
    }

    case CSR_PMAADDR_BASE ... CSR_PMAADDR_BASE+CSR_PMAADDR_MAX_NUM-1:
    {
      Logtr("Writing pma addr");

      int idx = dest - &csr_array[CSR_PMAADDR_BASE];
      if (idx >= CONFIG_RV_PMA_ACTIVE_NUM) {
        return;
      }

      word_t cfg = pmacfg_from_index(idx);
      bool locked = cfg & PMA_L;
      // Note that the last pma cfg do not have next_locked or next_tor
      bool next_locked = idx < (CONFIG_RV_PMA_ACTIVE_NUM - 1) && (pmacfg_from_index(idx+1) & PMA_L);
      bool next_tor = idx < (CONFIG_RV_PMA_ACTIVE_NUM - 1) && (pmacfg_from_index(idx+1) & PMA_A) == PMA_TOR;
      if (idx < CONFIG_RV_PMA_ACTIVE_NUM && !locked && !(next_locked && next_tor)) {
        *dest = src & (((word_t)1 << (CONFIG_PADDRBITS - PMA_SHIFT)) - 1);
      }
      ref_log_cpu("write pma addr%d to %016lx", idx, *dest);
      mmu_refresh_pma_cache();
      mmu_tlb_flush(0);
      break;
    }
#endif // CONFIG_RV_PMA_CSR

#ifdef CONFIG_RV_SMRNMI
    case CSR_MNEPC: *dest = src & (~0x1UL); break;
    case CSR_MNSTATUS:
    {
      word_t mnstatus_mask = MNSTATUS_MASK;
      unsigned pre_mnpp = mnstatus->mnpp;
      if ((src & MNSTATUS_NMIE) == 0) {
        mnstatus_mask &= ~MNSTATUS_NMIE;
      }
      mnstatus->val = mask_bitset(mnstatus->val, mnstatus_mask, src);
      if (mnstatus->mnpp == MODE_RS) {
        mnstatus->mnpp = pre_mnpp;
      }
      break;
    }
#endif //CONFIG_RV_SMRNMI

#ifdef CONFIG_RV_SDTRIG
    case CSR_TSELECT:
      *dest = src < CONFIG_TRIGGER_NUM ? src : tselect->val;
      break;
    case CSR_TDATA1:
    {
      // not write to dest
      tdata1_t* tdata1_reg = &cpu.TM->triggers[tselect->val].tdata1.common;
      trig_type_t old_type = tdata1_reg->type;
      tdata1_t tdata1_wdata = *(tdata1_t*)&src;
      if (!(get_tinfo() & (1ULL << tdata1_wdata.type))) {
        tdata1_wdata.type = TRIG_TYPE_DISABLE;
      }
      // Software owns the new state; this write must not decrement it.
      if (tselect->val == 0) cpu.TM->icount_matched = false;
      switch (tdata1_wdata.type)
      {
      case TRIG_TYPE_NONE: // write type 0 to disable this trigger
      case TRIG_TYPE_DISABLE:
        tdata1_reg->type = TRIG_TYPE_DISABLE;
        tdata1_reg->data = 0;
        break;
      case TRIG_TYPE_ICOUNT:
        icount_checked_write(&cpu.TM->triggers[tselect->val].tdata1.icount, &src);
        break;
      case TRIG_TYPE_ITRIG:
        itrigger_checked_write(&cpu.TM->triggers[tselect->val].tdata1.itrigger, &src);
        break;
      case TRIG_TYPE_ETRIG:
        etrigger_checked_write(&cpu.TM->triggers[tselect->val].tdata1.etrigger, &src);
        break;
      case TRIG_TYPE_MCONTROL6:
        mcontrol6_checked_write(&cpu.TM->triggers[tselect->val].tdata1.mcontrol6, &src, cpu.TM);
        break;
      default:
        // do nothing for not supported trigger type
        break;
      }
      if (old_type == TRIG_TYPE_MCONTROL6 || tdata1_reg->type == TRIG_TYPE_MCONTROL6) {
        set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
      }
      if (old_type != tdata1_reg->type) trigger_mark_state_dirty(cpu.TM);
#if defined(CONFIG_TDATA1_ICOUNT) && (defined(CONFIG_PERF_OPT) || defined(CONFIG_PERF_OPT_SHARE))
      // Settle the current BB before switching the cached helper table.
      if (tselect->val == 0 && (old_type == TRIG_TYPE_ICOUNT || tdata1_reg->type == TRIG_TYPE_ICOUNT)) {
        set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
      }
#endif
      break;
    }
    case CSR_TDATA2:
    {
      // not write to dest
      tdata2_t* tdata2_reg = &cpu.TM->triggers[tselect->val].tdata2;
      tdata2_t tdata2_wdata = *(tdata2_t*)&src;
      tdata2_reg->val = tdata2_wdata.val;
      if (cpu.TM->triggers[tselect->val].tdata1.common.type == TRIG_TYPE_MCONTROL6) {
        set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
      }
      break;
    }
    case CSR_TDATA3:
    {
      tdata3_t* tdata3_reg = &cpu.TM->triggers[tselect->val].tdata3;
      tdata3_t tdata3_wdata = *(tdata3_t*)&src;
      tdata3_reg->val = legalize_tdata3(tdata3_wdata.val, tdata3_reg->val);
      if (cpu.TM->triggers[tselect->val].tdata1.common.type == TRIG_TYPE_MCONTROL6) {
        set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
      }
      break;
    }
    case CSR_MCONTEXT:
      *dest = src & MCONTEXT_MASK;
      set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
      break;
    case CSR_TINFO: break;
#endif // CONFIG_RV_SDTRIG

    case CSR_MCYCLE: mcycle->val = set_mcycle(src); break;
    case CSR_MINSTRET: minstret->val = set_minstret(src); break;

#ifdef CONFIG_RV_ZIHPM
    case CSR_MHPMCOUNTER_BASE ... CSR_MHPMCOUNTER_BASE+CSR_MHPMCOUNTER_NUM-1: break;
#endif // CONFIG_RV_ZIHPM

    case CUSTOM_CSR_MCOREPWR: *dest = mask_bitset(*dest, CUSTOM_CSR_MCOREPWR_WMASK, src); break;
    case CUSTOM_CSR_MFLUSHPWR: *dest = mask_bitset(*dest, CUSTOM_CSR_MFLUSHPWR_WMASK, src); break;

#ifdef CONFIG_RV_MBMC
    case CUSTOM_CSR_MBMC:
    {
      bool BME_dest = mbmc->val & MBMC_BME;
      uint64_t mbmc_mask;
      if (BME_dest == 1) {
        mbmc_mask = 0x1;
      } else {
        mbmc_mask = 0xffffffffffffffc5ULL;
      }
      mbmc->val = mask_bitset(mbmc->val, mbmc_mask, src);
      break;
    }
#endif

#ifdef CONFIG_RV_IMSIC
    case CSR_MTOPI: return;
    case CSR_MTOPEI:
    {
      uint64_t topei = imsic_read_topei(cpu.imsic_m, cpu.old_mtopei);
      imsic_claim_topei(cpu.imsic_m, topei);
      break;
    }
    case CSR_MIREG:
    {
      if (iselect_is_major_ip(miselect->val)) {
        cpu.MIprios->iprios[(miselect->val - ISELECT_2F_MASK - 1) >> 1].val = src;
        update_miprios();
      } else if (iselect_is_imsic_window(miselect->val)) {
        imsic_indirect_write(cpu.imsic_m, miselect->val, src);
      }
      break;
    }
#endif // CONFIG_RV_IMSIC

    /************************* All Others Normal CSRs *************************/
    default: *dest = src;
  }

 // Next is the side effect of writing CSRs
#ifndef CONFIG_FPU_NONE
  if (is_write(fflags) || is_write(frm) || is_write(fcsr)) {
    fp_set_dirty();
    fp_update_rm_cache(fcsr->frm);
  }
#endif

#ifdef CONFIG_RVV
  if (is_write(vcsr) || is_write(vstart) || is_write(vxsat) || is_write(vxrm)) {
    vp_set_dirty();
  }
#endif //CONFIG_RVV

#ifdef CONFIG_RV_AME
  if (is_write(mcsr) || is_write(mxrm) || is_write(msat) || is_write(mfflags) || is_write(mfrm) || is_write(msaten)) {
    mp_set_dirty();
  }
#endif // CONFIG_RV_AME

#ifdef CONFIG_RVH
  if (is_write(mstatus) || is_write(satp) || is_write(vsatp)
      || is_write(hgatp) || is_write(senvcfg) || is_write(menvcfg)
      || is_write(mseccfg)
      || MUXDEF(CONFIG_RV_SMRNMI, is_write(mnstatus), false)) { update_mmu_state(); }
  if (is_write(hstatus)) {
    set_sys_state_flag(SYS_STATE_FLUSH_TCACHE); // maybe change virtualization mode
  }
#else
  if (is_write(mstatus) || is_write(satp) || is_write(senvcfg)
      || MUXDEF(CONFIG_RV_SMRNMI, is_write(mnstatus), false)) { update_mmu_state(); }
#endif
  if (is_write(satp)) {
    MUXDEF(CONFIG_RISCV_JIT, mmu_tlb_flush_satp, mmu_tlb_flush)(0); // when satp is changed, flush tlb.
  }
#ifdef CONFIG_RV_MPT_CHECK
  if (is_write(mmpt)) { mmu_tlb_flush(0); } // when mmpt is changed, flush tlb.
#endif
  if (is_write(mstatus) || is_write(sstatus) || is_write(satp) ||
      is_write(mie) || is_write(sie) || is_write(mip) || is_write(sip)
#ifdef CONFIG_RV_IMSIC
      || is_write(mireg) || is_write(sireg) || is_write(vsireg) ||
      is_write(mtopei) || is_write(stopei) || is_write(vstopei) ||
      is_write(hgeie)
#endif
      ) {
    set_sys_state_flag(SYS_STATE_UPDATE);
  }

#ifdef CONFIG_RV_IMSIC
  if (is_write(mideleg) || is_write(hideleg) ||
      is_write(mstatus) || is_write(sstatus) || is_write(vsstatus) || is_write(hstatus) || is_write(hvictl) ||
      is_write(mip) || is_write(mvip) || is_write(hvip) || is_write(hip) || is_write(sip) || is_write(vsip) ||
      is_write(mie) || is_write(mvien) || is_write(hvien) || is_write(hie) || is_write(sie) || is_write(vsie) ||
      is_write(mireg) || is_write(sireg) || is_write(vsireg) ||
      is_write(mtopei) || is_write(stopei) || is_write(vstopei) || is_write(hgeie)) {
    update_mtopi();
    update_stopi();
    update_vstopi();
  }
  if (is_write(mie) || is_write(sie) || is_write(vsie)) {
    update_miprios();
    update_siprios();
  }
#endif
}

#ifdef CONFIG_RV_CFI
void riscv64_raise_software_check(word_t tval) {
  cpu.trapInfo.tval = tval;
  longjmp_exception(EX_SWC);
}
#endif

#ifdef CONFIG_RV_CFI
void riscv64_priv_sspush(Decode *s, rtlreg_t src) {
  CFI_LOG_SHADOW_STACK(s, s->snpc - s->pc == 2 ? "c.sspush x1" :
      (s->isa.instr.val == MATCH_SSPUSH_X1 ? "sspush x1" : "sspush x5"),
      "ssp=" FMT_WORD, ssp->val);
  const int len = sizeof(word_t);
  word_t addr = ssp->val - len;
  bool old_shadow_stack_access = cpu.shadow_stack_access;

  if (unlikely((addr & (len - 1)) != 0)) {
    cpu.trapInfo.tval = addr;
    cpu.amo = false;
    longjmp_exception(EX_SAF);
  }

  cpu.shadow_stack_access = true;
  rtl_sm(s, &src, &addr, 0, len, MMU_DYNAMIC);
  cpu.shadow_stack_access = old_shadow_stack_access;
  ssp->val = addr;
  csr_difftest_mark_dirty();
}

void riscv64_priv_sspopchk(Decode *s, rtlreg_t src) {
  CFI_LOG_SHADOW_STACK(s, s->snpc - s->pc == 2 ? "c.sspopchk x5" :
      (s->isa.instr.val == MATCH_SSPOPCHK_X1 ? "sspopchk x1" : "sspopchk x5"),
      "ssp=" FMT_WORD, ssp->val);
  const int len = sizeof(word_t);
  word_t addr = ssp->val;
  rtlreg_t shadow_value;
  bool old_amo = cpu.amo;
  bool old_shadow_stack_access = cpu.shadow_stack_access;

  if (unlikely((addr & (len - 1)) != 0)) {
    cpu.trapInfo.tval = addr;
    cpu.amo = false;
    longjmp_exception(EX_SAF);
  }

  // SSPOPCHK performs a load, but all of its memory faults are store/AMO
  // faults. The MMU uses cpu.amo to select that exception class.
  cpu.amo = true;
  cpu.shadow_stack_access = true;
  rtl_lm(s, &shadow_value, &addr, 0, len, MMU_DYNAMIC);
  cpu.amo = old_amo;
  cpu.shadow_stack_access = old_shadow_stack_access;

  if (unlikely(shadow_value != src)) {
    CFI_LOG(s, "fail", "return address mismatch ssp=" FMT_WORD " register=" FMT_WORD " shadow=" FMT_WORD,
        addr, src, shadow_value);
    riscv64_raise_software_check(SHADOW_STACK_FAULT);
  }

  ssp->val = addr + len;
  csr_difftest_mark_dirty();
}
#endif // CONFIG_RV_CFI

static inline bool satp_permit_check(const word_t *dest_access){
  bool has_vi = false;
  if (is_access(satp)){
    #ifdef CONFIG_RVH
    // HS access satp when mstatus.tvm = 1 will cause EX_II
    if (!cpu.v && cpu.mode == MODE_S && mstatus->tvm) {
      longjmp_exception(EX_II);
    }
    // VS access satp when hstatus.vtvm = 1 will cause EX_VI
    if (cpu.v && cpu.mode == MODE_S && hstatus->vtvm) {
      has_vi = true;
    }
    #else // CONFIG_RVH
    // HS access satp when mstatus.tvm = 1 will cause EX_II
    if (cpu.mode == MODE_S && mstatus->tvm) {
      longjmp_exception(EX_II);
    }
    #endif // CONFIG_RVH
  }
  #ifdef CONFIG_RVH
  else if (is_access(hgatp)) {
    // HS access hgatp when mstatus.tvm = 1 will cause EX_II
    if(!cpu.v && cpu.mode == MODE_S && mstatus->tvm) {
      longjmp_exception(EX_II);
    }
  }
  #endif // CONFIG_RVH
  return has_vi;
}

// VS/VU access stateen should be EX_II when mstateen0->se0 is false.
#ifdef CONFIG_RV_SMSTATEEN
static inline bool smstateen_extension_permit_check(const uint32_t addr) {
  word_t *dest_access = csr_decode(addr);
  bool has_vi = false;

  // SE0 bit 63
  if (is_access(sstateen0) || is_access(sstateen1) || is_access(sstateen2) || is_access(sstateen3)) {
    mstateen1_t *mstateenx = (mstateen1_t *)&csr_array[CSR_MSTATEEN0 + (addr - CSR_SSTATEEN0)];
#ifdef CONFIG_RVH
    hstateen1_t *hstateenx = (hstateen1_t *)&csr_array[CSR_HSTATEEN0 + (addr - CSR_SSTATEEN0)];
#endif // CONFIG_RVH
    if ((cpu.mode < MODE_M) && (!mstateenx->se)) { longjmp_exception(EX_II); }
    IFDEF(CONFIG_RVH, else if (cpu.v && !hstateenx->se) { has_vi = true; })
  }
#ifdef CONFIG_RVH
  else if (is_access(hstateen0) || is_access(hstateen1) || is_access(hstateen2) || is_access(hstateen3)) {
    mstateen1_t *mstateenx = (mstateen1_t *)&csr_array[CSR_MSTATEEN0 + (addr - CSR_HSTATEEN0)];
    if ((cpu.mode < MODE_M) && (!mstateenx->se)) { longjmp_exception(EX_II); }
  }
#endif // CONFIG_RVH

  // ENVCFG bit 62
  else if (is_access(senvcfg)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->envcfg)) { longjmp_exception(EX_II); }
    IFDEF(CONFIG_RVH, else if (cpu.v && !hstateen0->envcfg) { has_vi = true; })
  }
#ifdef CONFIG_RVH
  else if (is_access(henvcfg)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->envcfg)) { longjmp_exception(EX_II); }
  }
#endif // CONFIG_RVH

#if defined (CONFIG_RV_SMCSRIND) || defined (CONFIG_RV_AIA)
  // CSRIND bit 60
  else if (addr >= CSR_SISELECT && addr <= CSR_SIREG6) {
    // siph is also within this range, but if the accessed CSR is miph,
    // it will directly raise an illegal instruction exception
    // during the earlier check for the existence of the CSR.
    if ((cpu.mode < MODE_M) && (!mstateen0->csrind)) { longjmp_exception(EX_II); }
    IFDEF(CONFIG_RVH, else if (cpu.v && !hstateen0->csrind) { has_vi = true; })
  }
#ifdef CONFIG_RVH
  else if (addr >= CSR_VSISELECT && addr <= CSR_VSIREG6) {
    if ((cpu.mode < MODE_M) && (!mstateen0->csrind)) { longjmp_exception(EX_II); }
  }
#endif // CONFIG_RVH
#endif // CONFIG_RV_SMCSRIND || CONFIG_RV_AIA

#ifdef CONFIG_RV_AIA
  // AIA bit 59
  else if (is_access(stopi)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->aia)) { longjmp_exception(EX_II); }
    IFDEF(CONFIG_RVH, else if (cpu.v && !hstateen0->aia) { has_vi = true; })
  }
  else if (is_access(vstopi) || is_access(hvien) || is_access(hvictl) || is_access(hviprio1) || is_access(hviprio2)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->aia)) { longjmp_exception(EX_II); }
  }
#endif // CONFIG_RV_AIA

#ifdef CONFIG_RV_IMSIC
  // IMISC bit 58
  else if (is_access(stopei)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->imsic)) { longjmp_exception(EX_II); }
    IFDEF(CONFIG_RVH, else if (cpu.v && !hstateen0->imsic) { has_vi = true; })
  }
  else if (is_access(vstopei)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->imsic)) { longjmp_exception(EX_II); }
  }
#endif // CONFIG_RV_IMSIC

#ifdef CONFIG_RV_SDTRIG
  // Context bit 57
  else if (is_access(scontext)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->context)) { longjmp_exception(EX_II); }
    IFDEF(CONFIG_RVH, else if (cpu.v && !hstateen0->context) { has_vi = true; })
  }
#ifdef CONFIG_RVH
  else if (is_access(hcontext)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->context)) { longjmp_exception(EX_II); }
  }
#endif // CONFIG_RVH
#endif // CONFIG_RV_SDTRIG

  // Custom bit 0
  else if (is_S_custom_csr(addr)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->c)) { longjmp_exception(EX_II); }
    IFDEF(CONFIG_RVH, else if (cpu.v && !hstateen0->c) { has_vi = true; })
  }
#ifdef CONFIG_RVH
  else if (is_H_custom_csr(addr)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->c)) { longjmp_exception(EX_II); }
  }
#endif // CONFIG_RVH
  else if (is_U_custom_csr(addr)) {
    if ((cpu.mode < MODE_M) && (!mstateen0->c)) { longjmp_exception(EX_II); }
#ifdef CONFIG_RVH
    else if (cpu.v && (!hstateen0->c)) { has_vi = true; }
    else if (cpu.v && (cpu.mode == MODE_U) && (!sstateen0->c)) { has_vi = true; }
#endif // CONFIG_RVH
    else if ((cpu.mode == MODE_U) && (!sstateen0->c)) { longjmp_exception(EX_II); }
  }

  return has_vi;
}
#endif // CONFIG_RV_SMSTATEEN

// AIA extension check
// !!! Only support in RVH
#ifdef CONFIG_RV_IMSIC
static bool aia_extension_permit_check(const word_t *dest_access, bool is_write) {
  bool has_vi = false;
  if (is_access(stopei)) {
    if (!cpu.v && (cpu.mode == MODE_S) && mvien->seie) {
      longjmp_exception(EX_II);
    }
    else if (cpu.v && (cpu.mode == MODE_S) && (hstatus->vgein == 0 || hstatus->vgein > CONFIG_GEILEN)) {
      has_vi = true;
    }
  }
  if (is_access(vstopei)) {
    if ((cpu.mode == MODE_M || (!cpu.v && cpu.mode == MODE_S)) && (hstatus->vgein == 0 || hstatus->vgein > CONFIG_GEILEN)) {
      longjmp_exception(EX_II);
    }
  }
  if (is_access(sip) || is_access(sie)) {
    if (cpu.v && (cpu.mode == MODE_S) && hvictl->vti) {
      has_vi = true;
    }
  }
#ifdef CONFIG_RV_SSTC
  if (is_access(stimecmp)) {
    if (cpu.v && (cpu.mode == MODE_S) && hvictl->vti && is_write) {
      has_vi = true;
    }
  }
#endif // CONFIG_RV_SSTC
  return has_vi;
}
#endif // CONFIG_RV_IMSIC

// Fp Vec CSR check
/**
 * Fp CSRs: fflags, frm, fcsr
 * Access fp CSRs raise EX_II
 *          1. when mstatus.FS is OFF in non Virt Mode
 *          2. when mstatus.FS or vsstatus.FS is OFF in Virt Mode
 *
 * Vec CSRs: vstart, vxsat, vxrm, vcsr, vl, vtype, vlenb
 * Access Vec CSRs raise EX_II
 *          1. when mstatus.VS is OFF in non Virt Mode
 *          2. when mstatus.VS or vsstatus.VS is OFF in Virt Mode
*/
#ifndef CONFIG_FPU_NONE
static inline bool fp_permit_check(const word_t *dest_access) {
  if (is_access(fcsr) || is_access(fflags) || is_access(frm)) {
    if (!require_fs()) { longjmp_exception(EX_II); }
  }
  return false;
}
#endif // CONFIG_FPU_NONE

#ifdef CONFIG_RVV
static inline bool vec_permit_check(const word_t *dest_access) {
  if (is_access(vcsr) || is_access(vlenb) || is_access(vstart) || is_access(vxsat) || is_access(vxrm) || is_access(vl) || is_access(vtype)) {
    if (!require_vs()) { longjmp_exception(EX_II); }
  }
  return false;
}
#endif // CONFIG_RVV

#ifdef CONFIG_RV_AME
static inline bool matrix_permit_check(const word_t *dest_access) {
  if (is_access(mnsync)    || is_access(tlenb) || is_access(trlenb) ||
      is_access(alenb)   || is_access(mtilem) || is_access(mtilen)  || is_access(mtilek) ||
      is_access(mcsr)    || is_access(mxrm)  || is_access(msat)   ||
      is_access(mfflags) || is_access(mfrm)  || is_access(msaten)) {
    if (!require_ms()) { longjmp_exception(EX_II); }
  }
  return false;
}
#endif // CONFIG_RV_AME

#if defined CONFIG_RV_SMCSRIND
static inline bool iselect_is_aia_window(uint64_t iselect) {
  return iselect > ISELECT_2F_MASK && iselect <= ISELECT_3F_MASK;
}

static inline uint64_t csrind_effective_sireg_select() {
#ifdef CONFIG_RVH
  return cpu.v ? vsiselect->val : siselect->val;
#else
  return siselect->val;
#endif
}

static inline bool csrind_aia_window_permit_check(const uint32_t addr) {
  word_t *dest_access = csr_decode(addr);
  bool has_vi = false;

  if (is_access(mireg) || (addr >= CSR_MIREG2 && addr <= CSR_MIREG6)) {
#ifdef CONFIG_RV_AIA
    if (is_access(mireg) && (miselect->val & 0x1)) {
      longjmp_exception(EX_II);
    }
    if (addr >= CSR_MIREG2 && addr <= CSR_MIREG6) {
      longjmp_exception(EX_II);
    }
#else // !CONFIG_RV_AIA
    longjmp_exception(EX_II);
#endif // CONFIG_RV_AIA
  }
  else if (is_access(sireg)) {
    if (MUXDEF(CONFIG_RVH, !cpu.v, 1)) {
#ifdef CONFIG_RV_AIA
      if (siselect->val & 0x1) {
        longjmp_exception(EX_II);
      }
#ifdef CONFIG_RV_SMSTATEEN
      if (!(cpu.mode == MODE_M) && !mstateen0->aia) {
        longjmp_exception(EX_II);
      }
#endif // CONFIG_RV_SMSTATEEN
#else // !CONFIG_RV_AIA
      longjmp_exception(EX_II);
#endif // CONFIG_RV_AIA
    }
#ifdef CONFIG_RVH
    if (cpu.v) {
#ifdef CONFIG_RV_AIA
      has_vi = true;
#else // !CONFIG_RV_AIA
      longjmp_exception(EX_II);
#endif // CONFIG_RV_AIA
    }
#endif // CONFIG_RVH
  }
  else if (addr >= CSR_SIREG2 && addr <= CSR_SIREG6) {
    if (MUXDEF(CONFIG_RVH, cpu.v, 0)) {
#ifdef CONFIG_RV_AIA
      has_vi = true;
#else // !CONFIG_RV_AIA
      longjmp_exception(EX_II);
#endif // CONFIG_RV_AIA
    } else {
      longjmp_exception(EX_II);
    }
  }
#ifdef CONFIG_RVH
  else if (is_access(vsireg) || (addr >= CSR_VSIREG2 && addr <= CSR_VSIREG6)) {
    longjmp_exception(EX_II);
  }
#endif // CONFIG_RVH

  return has_vi;
}

static inline bool csrind_smcdeleg_window_permit_check(const uint32_t addr) {
  word_t *dest_access = csr_decode(addr);
  bool has_vi = false;

  if (is_access(mireg) || (addr >= CSR_MIREG2 && addr <= CSR_MIREG6)) {
    longjmp_exception(EX_II);
  }
  else if (is_access(sireg) || is_access(sireg2)) {
    if (MUXDEF(CONFIG_RVH, !cpu.v, 1)) {
#ifdef CONFIG_RV_SMCDELEG
      if (
        !menvcfg->cde ||
        !smcdeleg_counter_delegated(siselect->val) ||
        (siselect->val == SISELECT_SMCDELEG_UNUSED)
      ) {
        longjmp_exception(EX_II);
      }
#else
      longjmp_exception(EX_II);
#endif
    }
#ifdef CONFIG_RVH
    if (cpu.v) {
#ifdef CONFIG_RV_SMCDELEG
      if (!menvcfg->cde) {
        longjmp_exception(EX_II);
      }
      has_vi = true;
#else // !CONFIG_RV_SMCDELEG
      longjmp_exception(EX_II);
#endif // CONFIG_RV_SMCDELEG
    }
#endif // CONFIG_RVH
  }
  else if (addr >= CSR_SIREG3 && addr <= CSR_SIREG6) {
    longjmp_exception(EX_II);
  }
#ifdef CONFIG_RVH
  else if (is_access(vsireg) || (addr >= CSR_VSIREG2 && addr <= CSR_VSIREG6)) {
    longjmp_exception(EX_II);
  }
#endif // CONFIG_RVH

  return has_vi;
}

static inline bool csrind_imsic_window_permit_check(const uint32_t addr) {
  word_t *dest_access = csr_decode(addr);
  bool has_vi = false;

  if (is_access(mireg)) {
#ifdef CONFIG_RV_IMSIC
    if (miselect->val > ISELECT_7F_MASK && (miselect->val & 0x1)) {
      longjmp_exception(EX_II);
    }
#else // !CONFIG_RV_IMSIC
    longjmp_exception(EX_II);
#endif // CONFIG_RV_IMSIC
  }
  else if (addr >= CSR_MIREG2 && addr <= CSR_MIREG6) {
    longjmp_exception(EX_II);
  }
  else if (is_access(sireg)) {
    if (MUXDEF(CONFIG_RVH, !cpu.v, 1)) {
#ifdef CONFIG_RV_IMSIC
      if (
        ((cpu.mode == MODE_S) && mvien->seie) ||
        (siselect->val > ISELECT_7F_MASK && (siselect->val & 0x1))
      ) {
        longjmp_exception(EX_II);
      }
#ifdef CONFIG_RV_SMSTATEEN
      if (!(cpu.mode == MODE_M) && !mstateen0->imsic) {
        longjmp_exception(EX_II);
      }
#endif // CONFIG_RV_SMSTATEEN
#else // !CONFIG_RV_IMSIC
      longjmp_exception(EX_II);
#endif // CONFIG_RV_IMSIC
    }
#ifdef CONFIG_RVH
    if (cpu.v) {
#ifdef CONFIG_RV_IMSIC
      IFDEF(CONFIG_RV_SMSTATEEN, if (!mstateen0->imsic) longjmp_exception(EX_II);)
      if (
        (hstatus->vgein == 0 || hstatus->vgein > CONFIG_GEILEN) ||
        (vsiselect->val > ISELECT_7F_MASK && (vsiselect->val & 0x1))
      ) {
        has_vi = true;
      }
#ifdef CONFIG_RV_SMSTATEEN
      if (!hstateen0->imsic) {
        has_vi = true;
      }
#endif // CONFIG_RV_SMSTATEEN
#else // !CONFIG_RV_IMSIC
      longjmp_exception(EX_II);
#endif // CONFIG_RV_IMSIC
    }
#endif // CONFIG_RVH
  }
  else if (addr >= CSR_SIREG2 && addr <= CSR_SIREG6) {
    if (MUXDEF(CONFIG_RVH, cpu.v, 0)) {
#ifdef CONFIG_RV_IMSIC
      has_vi = true;
#else // !CONFIG_RV_IMSIC
      longjmp_exception(EX_II);
#endif // CONFIG_RV_IMSIC
    } else {
      longjmp_exception(EX_II);
    }
  }
#ifdef CONFIG_RVH
  else if (is_access(vsireg)) {
#ifdef CONFIG_RV_IMSIC
    if (
      (hstatus->vgein == 0 || hstatus->vgein > CONFIG_GEILEN) ||
      (vsiselect->val > ISELECT_7F_MASK && (vsiselect->val & 0x1))
    ) {
      longjmp_exception(EX_II);
    }
#ifdef CONFIG_RV_SMSTATEEN
    if (!(cpu.mode == MODE_M) && !mstateen0->imsic) {
      longjmp_exception(EX_II);
    }
#endif // CONFIG_RV_SMSTATEEN
#else // !CONFIG_RV_IMSIC
    longjmp_exception(EX_II);
#endif // CONFIG_RV_IMSIC
  }
  else if (addr >= CSR_VSIREG2 && addr <= CSR_VSIREG6) {
    longjmp_exception(EX_II);
  }
#endif // CONFIG_RVH

  return has_vi;
}

static inline bool csrind_permit_check(const uint32_t addr) {
#ifndef CONFIG_RV_SMCSRIND_EXTRA_REGS
  // Preserve virtual-instruction traps for unimplemented VS interrupt windows.
  if ((addr >= CSR_MIREG2 && addr <= CSR_MIREG6) ||
      (addr >= CSR_VSIREG2 && addr <= CSR_VSIREG6)) {
    longjmp_exception(EX_II);
  }
  if (addr >= CSR_SIREG2 && addr <= CSR_SIREG6) {
    uint64_t iselect = csrind_effective_sireg_select();
    if (MUXDEF(CONFIG_RVH, cpu.v, false) &&
        (iselect_is_aia_window(iselect) || iselect_is_imsic_window(iselect))) {
      return true;
    }
    longjmp_exception(EX_II);
  }
#endif
  word_t *dest_access = csr_decode(addr);
  uint64_t iselect = 0;

  if (is_access(mireg) || (addr >= CSR_MIREG2 && addr <= CSR_MIREG6)) {
    iselect = miselect->val;
  }
  else if (is_access(sireg) || (addr >= CSR_SIREG2 && addr <= CSR_SIREG6)) {
    iselect = csrind_effective_sireg_select();
  }
#ifdef CONFIG_RVH
  else if (is_access(vsireg) || (addr >= CSR_VSIREG2 && addr <= CSR_VSIREG6)) {
    iselect = vsiselect->val;
  }
#endif // CONFIG_RVH
  else {
    return false;
  }

  if (iselect_is_aia_window(iselect)) {
    return csrind_aia_window_permit_check(addr);
  }
  else if (iselect_is_smcdeleg(iselect)) {
    return csrind_smcdeleg_window_permit_check(addr);
  }
  else if (iselect_is_imsic_window(iselect)) {
    return csrind_imsic_window_permit_check(addr);
  }
  else longjmp_exception(EX_II); // other windows are not defined, directly raise illegal instruction exception.
  return false;
}
#endif // CONFIG_RV_SMCSRIND

static inline void csr_permit_check(uint32_t addr, bool is_write) {
  bool has_vi = false; // virtual instruction
  word_t *dest_access = csr_decode(addr);
  // check csr_exit, priv
  has_vi |= csr_normal_permit_check(addr);

  // check csr_readonly
  has_vi |= csr_readonly_permit_check(addr, is_write);

#ifdef CONFIG_RV_CFI
  if (addr == CSR_SSP) {
    if (cpu.mode != MODE_M && !menvcfg->sse) {
      longjmp_exception(EX_II);
    }
#ifdef CONFIG_RVH
    if (cpu.v) {
      if ((cpu.mode == MODE_S && !henvcfg->sse) ||
          (cpu.mode == MODE_U && (!henvcfg->sse || !senvcfg->sse))) {
        has_vi = true;
      }
    } else
#endif // CONFIG_RVH
    if (cpu.mode == MODE_U && !senvcfg->sse) {
      longjmp_exception(EX_II);
    }
  }
#endif // CONFIG_RV_CFI

  // Attempts to access unprivileged counters without s/h/mcounteren
  if ((addr >= 0xC00 && addr <= 0xC1F) || (addr == 0x14D) || (addr == 0x24D)) {
    has_vi |= csr_counter_enable_check(addr);
  }
  // check smstateen
  IFDEF(CONFIG_RV_SMSTATEEN, has_vi |= smstateen_extension_permit_check(addr));

  // check aia
  IFDEF(CONFIG_RV_IMSIC, has_vi |= aia_extension_permit_check(dest_access, is_write));

  //check satp(satp & hgatp)
  has_vi |= satp_permit_check(dest_access);

  //check fp
  IFNDEF(CONFIG_FPU_NONE, has_vi |= fp_permit_check(dest_access));
  //check vec
  IFDEF(CONFIG_RVV, has_vi |= vec_permit_check(dest_access));
  //check matrix
  // IFDEF(CONFIG_RV_AME, has_vi |= matrix_permit_check(dest_access));

#ifdef CONFIG_RV_SMCDELEG
  if (addr == CSR_SCOUNTINHIBIT && !menvcfg->cde) {
    longjmp_exception(EX_II);
  }
#ifdef CONFIG_RVH
  if (cpu.v && menvcfg->cde && addr == CSR_SCOUNTINHIBIT) {
    has_vi = true;
  }
#endif // CONFIG_RVH
#endif // CONFIG_RV_SMCDELEG

#if defined(CONFIG_RV_SMCDELEG) && defined(CONFIG_RV_SSCOFPMF) && defined(CONFIG_RVH)
  if (cpu.v && menvcfg->cde && addr == CSR_SCOUNTOVF && !is_write) {
    has_vi = true;
  }
#endif // CONFIG_RV_SMCDELEG && CONFIG_RV_SSCOFPMF && CONFIG_RVH

  if (has_vi) longjmp_exception(EX_VI);

  // We should first check whether the CSR exists, is read-only, has proper permissions, and is enabled/disabled
  // before proceeding to check indirect CSR accesses.
#if defined (CONFIG_RV_SMCSRIND)
  has_vi |= csrind_permit_check(addr);
#endif // CONFIG_RV_SMCSRIND
  if (has_vi) longjmp_exception(EX_VI);
}

#ifdef CONFIG_RV_IMSIC
static void sync_old_xtopei() {
  cpu.old_mtopei = cpu.fromaia.mtopei;
  cpu.old_stopei = cpu.fromaia.stopei;
  cpu.old_vstopei = cpu.fromaia.vstopei;
}

static void sync_old_xtopi() {
  cpu.old_mtopi = mtopi->val;
  cpu.old_stopi = stopi->val;
  cpu.old_vstopi = vstopi->val;
}
#endif // CONFIG_RV_IMSIC

void riscv64_priv_csrrw(rtlreg_t *dest, word_t val, word_t csrid, word_t rd) {
  csr_permit_check(csrid, true);
  if (rd) {
    *dest = csr_read(csrid);
  }
  csr_write(csrid, val);
#ifdef CONFIG_RV_IMSIC
  sync_old_xtopei();
  sync_old_xtopi();
#endif // CONFIG_RV_IMSIC
}

// MIP.SEIP returns the interrupt-controller signal to rd, but only the
// software pending bit participates in CSRRS/CSRRC read-modify-write.
static inline word_t csr_rmw_value(uint32_t csrid, word_t rdata) {
  if (csrid == CSR_MIP) {
    rdata = mask_bitset(rdata, MIP_SEIP, MUXDEF(CONFIG_RV_AIA, mvip->val, mip->val));
  }
  return rdata;
}

void riscv64_priv_csrrs(rtlreg_t *dest, word_t val, word_t csrid, word_t rs1) {
  csr_permit_check(csrid, rs1 != 0);
  *dest = csr_read(csrid);
  if (rs1) {
    csr_write(csrid, val | csr_rmw_value(csrid, *dest));
  }
#ifdef CONFIG_RV_IMSIC
  sync_old_xtopei();
  sync_old_xtopi();
#endif // CONFIG_RV_IMSIC
}

void riscv64_priv_csrrc(rtlreg_t *dest, word_t val, word_t csrid, word_t rs1) {
  csr_permit_check(csrid, rs1 != 0);
  *dest = csr_read(csrid);
  if (rs1) {
    csr_write(csrid, (~val) & csr_rmw_value(csrid, *dest));
  }
#ifdef CONFIG_RV_IMSIC
  sync_old_xtopei();
  sync_old_xtopi();
#endif // CONFIG_RV_IMSIC
}

static bool execIn (cpu_mode_t mode) {
  switch (mode) {
    case CPU_MODE_M:
      return cpu.mode == MODE_M;
    case CPU_MODE_S:
      return cpu.mode == MODE_S && MUXDEF(CONFIG_RVH, !cpu.v, 1);
  #ifdef CONFIG_RVH
    case CPU_MODE_VS:
      return cpu.mode == MODE_S && cpu.v;
    case CPU_MODE_VU:
      return cpu.mode == MODE_U && cpu.v;
  #endif
    case CPU_MODE_U:
      return cpu.mode == MODE_U && MUXDEF(CONFIG_RVH, !cpu.v, 1);
    default:
      assert(0);
  }
}

static bool mretTo (cpu_mode_t mode) {
  switch (mode) {
    case CPU_MODE_M:
      return mstatus->mpp == MODE_M;
    case CPU_MODE_S:
      return mstatus->mpp == MODE_S && MUXDEF(CONFIG_RVH, !mstatus->mpv, 1);
  #ifdef CONFIG_RVH
    case CPU_MODE_VS:
      return mstatus->mpp == MODE_S && mstatus->mpv;
    case CPU_MODE_VU:
      return mstatus->mpp == MODE_U && mstatus->mpv;
  #endif
    case CPU_MODE_U:
      return mstatus->mpp == MODE_U && MUXDEF(CONFIG_RVH, !mstatus->mpv, 1);
    default:
      assert(0);
  }
}

#ifdef CONFIG_RV_SMRNMI
static bool mnretTo (cpu_mode_t mode) {
  switch (mode) {
    case CPU_MODE_M:
      return mnstatus->mnpp == MODE_M;
    case CPU_MODE_S:
      return mnstatus->mnpp == MODE_S && MUXDEF(CONFIG_RVH, !mnstatus->mnpv, 1);
  #ifdef CONFIG_RVH
    case CPU_MODE_VS:
      return mnstatus->mnpp == MODE_S && mnstatus->mnpv;
    case CPU_MODE_VU:
      return mnstatus->mnpp == MODE_U && mnstatus->mnpv;
  #endif
    case CPU_MODE_U:
      return mnstatus->mnpp == MODE_U &&  MUXDEF(CONFIG_RVH, !mnstatus->mnpv, 1);
    default:
      assert(0);
  }
}
#endif

static bool sretTo (cpu_mode_t mode) {
  assert(execIn(CPU_MODE_S) || execIn(CPU_MODE_M));
  switch (mode) {
    case CPU_MODE_S:
      return mstatus->spp == MODE_S && MUXDEF(CONFIG_RVH, !hstatus->spv, 1);
  #ifdef CONFIG_RVH
    case CPU_MODE_VS:
      return mstatus->spp == MODE_S && hstatus->spv;
    case CPU_MODE_VU:
      return mstatus->spp == MODE_U && hstatus->spv;
  #endif
    case CPU_MODE_U:
      return mstatus->spp == MODE_U && MUXDEF(CONFIG_RVH, !hstatus->spv, 1);
    default:
      assert(0);
  }
}

// exec sret in VS
#ifdef CONFIG_RVH
static bool __attribute__((unused)) vsretTo (cpu_mode_t mode) {
  switch (mode) {
    case CPU_MODE_VS:
      return vsstatus->spp == MODE_S;
    case CPU_MODE_VU:
      return vsstatus->spp == MODE_U;
    default:
      assert(0);
  }
}
#endif

/// @brief Do RISC-V 64 privileged instruction: SRET
/// @return the next PC after SRET
word_t riscv64_priv_sret() {
  IFDEF(CONFIG_SHARE, csr_difftest_mark_dirty());
#ifdef CONFIG_RVH
  if (cpu.v == 1){
    if((cpu.mode == MODE_S && hstatus->vtsr) || cpu.mode < MODE_S){
      longjmp_exception(EX_VI);
    }
    if (ISDEF(CONFIG_RV_SSDBLTRP)) {
      vsstatus->sdt = 0;
    }
#ifdef CONFIG_RV_CFI
    bool target_zicfilp_en = riscv64_zicfilp_enabled(vsstatus->spp, true);
#endif
    cpu.mode = vsstatus->spp;
    vsstatus->spp  = MODE_U;
    vsstatus->sie  = vsstatus->spie;
    vsstatus->spie = 1;
#ifdef CONFIG_RV_CFI
    cpu.elp = target_zicfilp_en ? vsstatus->spelp : ELP_NO_LP_EXPECTED;
    vsstatus->spelp = ELP_NO_LP_EXPECTED;
#endif
    return vsepc->val;
  }
#endif // CONFIG_RVH
  // cpu.v = 0
  if ((cpu.mode == MODE_S && mstatus->tsr) || cpu.mode < MODE_S) {
    longjmp_exception(EX_II);
  }
  if (execIn(CPU_MODE_M) && ISDEF(CONFIG_RV_SMDBLTRP)) {
    if (ISDEF(CONFIG_RV_SSDBLTRP) && (sretTo(CPU_MODE_VU) || sretTo(CPU_MODE_VS) || sretTo(CPU_MODE_U))) {
      mstatus->sdt = 0;
    }
    if (ISDEF(CONFIG_RV_SSDBLTRP) && sretTo(CPU_MODE_VU)) {
      IFDEF(CONFIG_RVH,vsstatus->sdt = 0;)
    }
    mstatus->mdt = 0;
  } else if (execIn(CPU_MODE_S) && ISDEF(CONFIG_RV_SSDBLTRP) ) {
    mstatus->sdt = 0;
    if (sretTo(CPU_MODE_VU)) {
      IFDEF(CONFIG_RVH,vsstatus->sdt = 0;)
    }
  }
#ifdef CONFIG_RV_CFI
  uint32_t target_mode = mstatus->spp;
  bool target_virtual = MUXDEF(CONFIG_RVH, (mstatus->spp != MODE_M && hstatus->spv), false);
#endif
#ifdef CONFIG_RVH
  cpu.v = hstatus->spv;
  hstatus->spv = 0;
  set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
#endif //CONFIG_RVH
  mstatus->sie = mstatus->spie;
  mstatus->spie = (ISDEF(CONFIG_DIFFTEST_REF_QEMU) ? 0 // this is bug of QEMU
      : 1);
  if (mstatus->spp != MODE_M) { mstatus->mprv = 0; }
  cpu.mode = mstatus->spp;
  mstatus->spp = MODE_U;
  update_mmu_state();
#ifdef CONFIG_RV_CFI
  cpu.elp = riscv64_zicfilp_enabled(target_mode, target_virtual) ? mstatus->spelp : ELP_NO_LP_EXPECTED;
  mstatus->spelp = ELP_NO_LP_EXPECTED;
#endif
  return sepc->val;
}

/// @brief Do RISC-V 64 privileged instruction: MRET
/// @return the next PC after MRET
word_t riscv64_priv_mret() {
  if (cpu.mode < MODE_M) {
    longjmp_exception(EX_II);
  }
  IFDEF(CONFIG_SHARE, csr_difftest_mark_dirty());
#ifdef CONFIG_RV_CFI
  uint32_t target_mode = mstatus->mpp;
  bool target_virtual = MUXDEF(CONFIG_RVH, (mstatus->mpp != MODE_M && mstatus->mpv), false);
#endif
  mstatus->mie = mstatus->mpie;
  mstatus->mpie = (ISDEF(CONFIG_DIFFTEST_REF_QEMU) ? 0 // this is bug of QEMU
      : 1);
  if (execIn(CPU_MODE_M)) {
    if (ISDEF(CONFIG_RV_SMDBLTRP) || ISDEF(CONFIG_RV_SSDBLTRP)) {
      if(mretTo(CPU_MODE_U) || mretTo(CPU_MODE_VU) || mretTo(CPU_MODE_VS)) {
        mstatus->sdt = 0;
      }
      if (mretTo(CPU_MODE_VU)) {
        IFDEF(CONFIG_RVH,vsstatus->sdt = 0;)
      }
    }
    if (ISDEF(CONFIG_RV_SMDBLTRP)) {
      mstatus->mdt = 0;
    }
  }
#ifdef CONFIG_RVH
  cpu.v = (mstatus->mpp == MODE_M ? 0 : mstatus->mpv);
  mstatus->mpv = 0;
#endif // CONFIG_RVH
  set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
  if (mstatus->mpp != MODE_M) { mstatus->mprv = 0; }
  cpu.mode = mstatus->mpp;
  mstatus->mpp = MODE_U;
  update_mmu_state();
#ifdef CONFIG_RV_CFI
  cpu.elp = riscv64_zicfilp_enabled(target_mode, target_virtual) ? mstatus->mpelp : ELP_NO_LP_EXPECTED;
  mstatus->mpelp = ELP_NO_LP_EXPECTED;
#endif
  Loge("Executing mret to 0x%lx", mepc->val);
  return mepc->val;
}

#ifdef CONFIG_RV_SMRNMI
/// @brief Do RISC-V 64 privileged instruction: MNRET
/// @return the next PC after MNRET
word_t riscv64_priv_mnret() {
  csr_difftest_mark_dirty();
  if (cpu.mode < MODE_M) {
    longjmp_exception(EX_II);
  }
#ifdef CONFIG_RV_CFI
  uint32_t target_mode = mnstatus->mnpp;
  bool target_virtual = MUXDEF(CONFIG_RVH, (mnstatus->mnpp != MODE_M && mnstatus->mnpv), false);
#endif
  if (mnstatus->mnpp != MODE_M) { mstatus->mprv = 0; }
#ifdef CONFIG_RVH
  cpu.v    = (mnstatus->mnpp == MODE_M ? 0 : mnstatus->mnpv);
#ifndef CONFIG_RV_MNRET_PRESERVE_MNPV_MNPP
  mnstatus->mnpv = 0;
#endif
  // clear vsstatus.SDT when return to VU
  vsstatus->sdt = (mnstatus->mnpp == MODE_U && mnstatus->mnpv == 1 ? 0 : vsstatus->sdt);
  set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
#endif // config_RVH
  // clear MDT when mnret to below M
  if (ISDEF(CONFIG_RV_SMDBLTRP)) {
    if (!mnretTo(CPU_MODE_M)) {
      mstatus->mdt = 0;
    }
    if (ISDEF(CONFIG_RV_SSDBLTRP)) {
      if (mnretTo(CPU_MODE_U) || mnretTo(CPU_MODE_VU) || mnretTo(CPU_MODE_VS)) {
        mstatus->sdt = 0;
      }
      if (mnretTo(CPU_MODE_VU)) {
        IFDEF(CONFIG_RVH,vsstatus->sdt = 0;)
      }
    }
  }
  cpu.mode = mnstatus->mnpp;
#ifndef CONFIG_RV_MNRET_PRESERVE_MNPV_MNPP
  mnstatus->mnpp = MODE_U;
#endif
  mnstatus->nmie = 1;
#ifdef CONFIG_RV_CFI
  cpu.elp = riscv64_zicfilp_enabled(target_mode, target_virtual) ? mnstatus->mnpelp : ELP_NO_LP_EXPECTED;
  mnstatus->mnpelp = ELP_NO_LP_EXPECTED;
#endif
  update_mmu_state();
  Loge("Executing mnret to 0x%lx", mnepc->val);
  return mnepc->val;
}
#endif // CONFIG_RV_SMRNMI

#ifdef CONFIG_RV_SVINVAL
/// @brief Do RISC-V 64 privileged instruction: SFENCE.W.INVAL & SFENCE.INVAL.IR
/// Just check mode and do nothing in NEMU
/// @return no return value
void riscv64_priv_sfence_w_inval_ir() {
  // in VU mode
  if (MUXDEF(CONFIG_RVH, cpu.v, false) && cpu.mode == MODE_U) {
    longjmp_exception(EX_VI);
  }
  // in U mode
  else if (cpu.mode == MODE_U) {
    longjmp_exception(EX_II);
  }
}
#endif // CONFIG_RV_SVINVAL

/// @brief Do RISC-V 64 privileged instruction: WFI
/// @return no return value
void riscv64_priv_wfi() {
#ifdef CONFIG_RVH
  if((cpu.v && cpu.mode == MODE_S && hstatus->vtw == 1 && mstatus->tw == 0)
      ||(cpu.v && cpu.mode == MODE_U && mstatus->tw == 0)){
    longjmp_exception(EX_VI);
  }
#endif
  if ((cpu.mode < MODE_M && mstatus->tw == 1) || (cpu.mode == MODE_U)){
    longjmp_exception(EX_II);
  } // When S-mode is implemented, then executing WFI in U-mode causes an illegal instruction exception

#ifdef CONFIG_HAS_CLINT
  void update_riscv_timer();
  update_riscv_timer();
  if (isa_query_intr() == INTR_EMPTY) {
    void timer_wait_for_interrupt();
    timer_wait_for_interrupt();
  }
#endif // CONFIG_HAS_CLINT

set_sys_state_flag(SYS_STATE_UPDATE);
}

#ifdef CONFIG_RV_ZAWRS
/// @brief Do RISC-V 64 privileged instruction: wrs.nto
/// @return no return value
void riscv64_priv_wrs_nto() {
  if (cpu.mode != MODE_M && mstatus->tw) {
    longjmp_exception(EX_II);
  }
#ifdef CONFIG_RVH
  if (cpu.v && !mstatus->tw && hstatus->vtw) {
    longjmp_exception(EX_VI);
  }
#endif
}
#endif // CONFIG_RV_ZAWRS

/// @brief Do RISC-V 64 privileged instruction: sfence.vma
/// @param vaddr the address to flush
/// @param asid the address space identifier
/// @return no return value
void riscv64_priv_sfence_vma(vaddr_t vaddr, word_t asid) {
  // Described in 3.1.6.5 Virtualization Support in mstatus Register
  // When TVM=1, attempts to read or write the satp CSR or execute an SFENCE.VMA or SINVAL.VMA instruction
  // while executing in S-mode will raise an illegal instruction exception.

#ifdef CONFIG_RVH
  if(cpu.v && (cpu.mode == MODE_U || (cpu.mode == MODE_S && hstatus->vtvm))) {
    longjmp_exception(EX_VI);
  }
  else if (!cpu.v && (cpu.mode == MODE_U || (cpu.mode == MODE_S && mstatus->tvm))) {
    longjmp_exception(EX_II);
  }
#else // CONFIG_RVH
  if ((cpu.mode == MODE_S && mstatus->tvm == 1) || cpu.mode == MODE_U)
    longjmp_exception(EX_II);
#endif // CONFIG_RVH
#ifdef CONFIG_RVH
  // SFENCE.VMA orders only the currently active first-stage translation.
  if (cpu.v) {
    mmu_tlb_flush_guest_vvma(vaddr);
  } else {
    mmu_tlb_flush_host(vaddr);
  }
#else
  mmu_tlb_flush(vaddr);
#endif
}

#ifdef CONFIG_RVH
/// @brief Do RISC-V 64 privileged instruction: hfence.vvma
/// @param vaddr the address to flush
/// @param asid the address space identifier
/// @return no return value
void riscv64_priv_hfence_vvma(vaddr_t vaddr, word_t asid) {
  if(cpu.v) longjmp_exception(EX_VI);
  if(!cpu.v && cpu.mode == MODE_U) longjmp_exception(EX_II);
  mmu_tlb_flush_guest_vvma(vaddr);
}

/// @brief Do RISC-V 64 privileged instruction: hfence.gvma
/// @param vaddr the address to flush
/// @param vmid the virtual machine identifier
/// @return no return value
void riscv64_priv_hfence_gvma(vaddr_t vaddr, word_t vmid) {
  if(cpu.v) longjmp_exception(EX_VI);
  if(!cpu.v && (cpu.mode == MODE_U || (cpu.mode == MODE_S && mstatus->tvm))) longjmp_exception(EX_II);
  mmu_tlb_flush_guest_gvma(vaddr);
}
#endif // CONFIG_RVH

#ifdef CONFIG_RV_MPT_CHECK
void riscv64_mfence() {
  //(paddr_t addr, word_t sdid) { add later
  if (cpu.mode != MODE_M) {
    Log("Mfence not in M mode.\n"); 
    longjmp_exception(EX_II);
  }//EXII if not in M mode
  mmu_tlb_flush(0);
}
#endif // CONFIG_RVH

void isa_hostcall(uint32_t id, rtlreg_t *dest, const rtlreg_t *src1,
    const rtlreg_t *src2, word_t imm) {
  word_t ret = 0;
  switch (id) {
#ifdef CONFIG_MODE_USER
    case HOSTCALL_TRAP:
      Assert(imm == 0x8, "Unsupported exception = %ld", imm);
      uintptr_t host_syscall(uintptr_t id, uintptr_t arg1, uintptr_t arg2,
          uintptr_t arg3, uintptr_t arg4, uintptr_t arg5, uintptr_t arg6);
      cpu.gpr[10]._64 = host_syscall(cpu.gpr[17]._64, cpu.gpr[10]._64, cpu.gpr[11]._64,
          cpu.gpr[12]._64, cpu.gpr[13]._64, cpu.gpr[14]._64, cpu.gpr[15]._64);
      ret = *src1 + 4;
      break;
#else
    case HOSTCALL_TRAP:
      ret = raise_intr(imm, *src1);
      set_sys_state_flag(SYS_STATE_FLUSH_TCACHE);
      break;
#endif
    default: panic("Unsupported hostcall ID = %d", id);
  }
  if (dest) *dest = ret;
}

#ifdef CONFIG_RVH
extern bool hld_st;
int riscv64_priv_hload(Decode *s, rtlreg_t *dest, const rtlreg_t * addr, int len, bool is_signed, bool is_hlvx) {
  if (cpu.v) {
    longjmp_exception(EX_VI);
  }
  if (cpu.mode == MODE_U && hstatus->hu == 0){
    longjmp_exception(EX_II);
  }

  extern bool hlvx;
  hld_st = true;
  hlvx = is_hlvx;
  int mmu_mode = get_hyperinst_mmu_state();
#ifdef CONFIG_TDATA1_MCONTROL6
  trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_LOAD, *addr, TRIGGER_NO_VALUE);
  trigger_handler(TRIG_TYPE_MCONTROL6, action, *addr);
#endif
  if (is_signed) {
    rtl_lms(s, dest, addr, 0, len, mmu_mode);
    IFDEF(CONFIG_RT_CHECK, assert(len == 1 || len == 2 || len == 4 || len == 8));
  } else {
    rtl_lm(s, dest, addr, 0, len, mmu_mode);
    IFDEF(CONFIG_RT_CHECK, assert(len == 1 || len == 2 || len == 4));
  }
  hld_st = false;
  hlvx = false;
  return 0;
}

int riscv64_priv_hstore(Decode *s, rtlreg_t *src, const rtlreg_t * addr, int len) {
  if (cpu.v) {
    longjmp_exception(EX_VI);
  }
  if (cpu.mode == MODE_U && hstatus->hu == 0){
    longjmp_exception(EX_II);
  }

  extern bool hlvx;
  hld_st = true;
  hlvx = false;
  int mmu_mode = get_hyperinst_mmu_state();
#ifdef CONFIG_TDATA1_MCONTROL6
  trig_action_t action = check_triggers_mcontrol6(cpu.TM, TRIG_OP_STORE, *addr, *src);
  trigger_handler(TRIG_TYPE_MCONTROL6, action, *addr);
#endif
  rtl_sm(s, src, addr, 0, len, mmu_mode);
  IFDEF(CONFIG_RT_CHECK, assert(len == 1 || len == 2 || len == 4 || len == 8));
  hld_st = false;
  hlvx = false;
  return 0;
}
#endif
