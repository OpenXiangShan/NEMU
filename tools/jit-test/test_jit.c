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

/* Focused differential boundary tests for CONFIG_RISCV_JIT (Sv39 S-mode).
 * Covers JIT-specific invariants not isolated by standard CI workloads:
 *   1. Sv39 translated loads/stores (all widths) + misaligned + LPF/SPF traps
 *   2. Scalar FP + mstatus.FS=Off illegal-instruction trap
 *   3. Self-modifying code + fence.i exact byte verification
 *   4. 4 KiB & 2 MiB sibling-offset superpage sfence.vma selective invalidation
 *   5. satp context-switch isolation without sfence.vma
 *   6. M->S mret & RVH VS->VU sret privilege isolation
 *   7. RVH HLV.W/HSV.W vs HS-mode ordinary satp HostTLB isolation (both orders)
 *   8. RVV RAM fast path + batched store hash + mid-run jit_run_pool invalidation
 *   9. fork() after hot Sv39 JIT warmup (parent & child bit-exact state + store hash) */

#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "difftest.h"

#define RAM_BASE UINT64_C(0x80000000)

static inline uint32_t r_type(uint32_t f7, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
  return (f7 << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}
static inline uint32_t i_type(int32_t imm, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
  return (((uint32_t)imm & 0xfffu) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}
static inline uint32_t s_type(int32_t imm, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t op) {
  uint32_t u = (uint32_t)imm;
  return (((u >> 5) & 0x7fu) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | ((u & 0x1fu) << 7) | op;
}
static inline uint32_t b_type(int32_t off, uint32_t rs2, uint32_t rs1, uint32_t f3) {
  uint32_t u = (uint32_t)off;
  return (((u >> 12) & 1u) << 31) | (((u >> 5) & 0x3fu) << 25) | (rs2 << 20) |
         (rs1 << 15) | (f3 << 12) | (((u >> 1) & 0xfu) << 8) | (((u >> 11) & 1u) << 7) | 0x63u;
}
static inline uint32_t u_type(uint32_t imm20, uint32_t rd, uint32_t op) {
  return (imm20 & 0xfffff000u) | (rd << 7) | op;
}
static inline uint32_t j_type(int32_t off, uint32_t rd) {
  uint32_t u = (uint32_t)off;
  return (((u >> 20) & 1u) << 31) | (((u >> 1) & 0x3ffu) << 21) |
         (((u >> 11) & 1u) << 20) | (((u >> 12) & 0xffu) << 12) | (rd << 7) | 0x6fu;
}

#define INSN_NOP          i_type(0, 0, 0, 0, 0x13)
#define INSN_ADDI(d,s,i)  i_type((i), (s), 0, (d), 0x13)
#define INSN_ADD(d,a,b)   r_type(0x00, (b), (a), 0, (d), 0x33)
#define INSN_XOR(d,a,b)   r_type(0x00, (b), (a), 4, (d), 0x33)
#define INSN_SLLI(d,s,sh) i_type((sh) & 63, (s), 1, (d), 0x13)
#define INSN_LUI(d,i)     u_type((i), (d), 0x37)
#define INSN_AUIPC(d,i)   u_type((i), (d), 0x17)
#define INSN_JAL(d,o)     j_type((o), (d))
#define INSN_JALR(d,s,i)  i_type((i), (s), 0, (d), 0x67)
#define INSN_BNE(a,b,o)   b_type((o), (b), (a), 1)
#define INSN_LB(d,s,i)    i_type((i), (s), 0, (d), 0x03)
#define INSN_LH(d,s,i)    i_type((i), (s), 1, (d), 0x03)
#define INSN_LW(d,s,i)    i_type((i), (s), 2, (d), 0x03)
#define INSN_LD(d,s,i)    i_type((i), (s), 3, (d), 0x03)
#define INSN_LBU(d,s,i)   i_type((i), (s), 4, (d), 0x03)
#define INSN_LHU(d,s,i)   i_type((i), (s), 5, (d), 0x03)
#define INSN_LWU(d,s,i)   i_type((i), (s), 6, (d), 0x03)
#define INSN_SB(b,s,i)    s_type((i), (b), (s), 0, 0x23)
#define INSN_SH(b,s,i)    s_type((i), (b), (s), 1, 0x23)
#define INSN_SW(b,s,i)    s_type((i), (b), (s), 2, 0x23)
#define INSN_SD(b,s,i)    s_type((i), (b), (s), 3, 0x23)
#define INSN_FLD(d,s,i)   i_type((i), (s), 3, (d), 0x07)
#define INSN_FSD(b,s,i)   s_type((i), (b), (s), 3, 0x27)
#define INSN_FADD_D(d,a,b)  r_type(0x01, (b), (a), 7, (d), 0x53)
#define INSN_FMUL_D(d,a,b)  r_type(0x09, (b), (a), 7, (d), 0x53)
#define INSN_FDIV_D(d,a,b)  r_type(0x0d, (b), (a), 7, (d), 0x53)
#define INSN_FSQRT_D(d,a)   r_type(0x2d, 0, (a), 7, (d), 0x53)
#define INSN_FMADD_D(d,a,b,c) (((c) << 27) | (1u << 25) | ((b) << 20) | ((a) << 15) | (7u << 12) | ((d) << 7) | 0x43u)
#define INSN_CSRRW(d,c,s) i_type((c), (s), 1, (d), 0x73)
#define INSN_CSRRS(d,c,s) i_type((c), (s), 2, (d), 0x73)
#define INSN_CSRRC(d,c,s) i_type((c), (s), 3, (d), 0x73)
#define INSN_MRET         0x30200073u
#define INSN_SRET         0x10200073u
#define INSN_FENCE_I      0x0000100fu
#define INSN_SFENCE_VMA(rs1, rs2) r_type(0x09, (rs2), (rs1), 0, 0, 0x73)
#define INSN_HLV_W(d,s)   r_type(0x34, 0, (s), 4, (d), 0x73)
#define INSN_HSV_W(v,s)   r_type(0x35, (v), (s), 4, 0, 0x73)
#define INSN_VSETIVLI(d,uimm,zimm) ((3u << 30) | (((zimm) & 0x3ffu) << 20) | (((uimm) & 0x1fu) << 15) | (7u << 12) | ((d) << 7) | 0x57u)
#define INSN_VLE32_V(vd,rs1)       ((1u << 25) | ((rs1) << 15) | (6u << 12) | ((vd) << 7) | 0x07u)
#define INSN_VSE32_V(vs3,rs1)      ((1u << 25) | ((rs1) << 15) | (6u << 12) | ((vs3) << 7) | 0x27u)
#define INSN_VADD_VV(vd,vs2,vs1)   ((1u << 25) | ((vs2) << 20) | ((vs1) << 15) | ((vd) << 7) | 0x57u)

#define CSR_FCSR      0x003
#define CSR_SSTATUS   0x100
#define CSR_STVEC     0x105
#define CSR_SEPC      0x141
#define CSR_SCAUSE    0x142
#define CSR_STVAL     0x143
#define CSR_SATP      0x180
#define CSR_VSTVEC    0x205
#define CSR_VSATP     0x280
#define CSR_MSTATUS   0x300
#define CSR_MEDELEG   0x302
#define CSR_MEPC      0x341
#define CSR_PMPCFG0   0x3a0
#define CSR_PMPADDR0  0x3b0
#define CSR_HSTATUS   0x600
#define CSR_HGATP     0x680
#define CSR_MNSTATUS  0x744

#define PTE_V (1ULL << 0)
#define PTE_R (1ULL << 1)
#define PTE_W (1ULL << 2)
#define PTE_X (1ULL << 3)
#define PTE_A (1ULL << 6)
#define PTE_D (1ULL << 7)
#define PTE_RWX (PTE_V | PTE_R | PTE_W | PTE_X | PTE_A | PTE_D)

static inline uint64_t make_pte(uint64_t pa, uint64_t flags) {
  return ((pa >> 12) << 10) | flags;
}

typedef struct {
  void *handle;
  void (*init)(int port);
  void (*memcpy_fn)(uint64_t addr, void *buf, size_t n, bool dir);
  void (*regcpy)(void *dut, bool dir);
  void (*csrcpy)(void *dut, bool dir);
  void (*exec)(uint64_t n);
  void (*set_jit)(bool enabled);
  void (*jit_stats)(uint64_t *dest);
  void (*set_exec_mode)(int mode);
  uint64_t (*get_pc)(void);
  uint64_t (*get_icnt)(void);
  int (*state_hash)(void *dest);
  void (*set_store_hash)(bool enabled);
  void (*store_hash_reset)(void);
  unsigned reg_size;
} NemuApi;

typedef struct {
  uint64_t gpr[32];
  uint64_t pc;
  uint64_t icnt;
  uint64_t jit_stats[3];
  difftest_state_hash_t hash;
  int hash_ok;
  uint64_t mem_out[8];
} TestOutcome;

typedef void (*ScenarioFn)(const NemuApi *api, uint64_t *watch_addr, size_t *watch_words);

static NemuApi load_nemu(const char *so_path, bool jit_enabled) {
  NemuApi a;
  memset(&a, 0, sizeof(a));
  setenv("NEMU_JIT", jit_enabled ? "1" : "0", 1);
  a.handle = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
  if (!a.handle) {
    fprintf(stderr, "dlopen(%s) failed: %s\n", so_path, dlerror());
    exit(2);
  }
  a.init = dlsym(a.handle, "difftest_init");
  a.memcpy_fn = dlsym(a.handle, "difftest_memcpy");
  a.regcpy = dlsym(a.handle, "difftest_regcpy");
  a.csrcpy = dlsym(a.handle, "difftest_csrcpy");
  a.exec = dlsym(a.handle, "difftest_exec");
  a.set_jit = dlsym(a.handle, "difftest_set_jit_enabled");
  a.jit_stats = dlsym(a.handle, "difftest_jit_get_stats");
  a.set_exec_mode = dlsym(a.handle, "difftest_set_exec_mode");
  a.get_pc = dlsym(a.handle, "difftest_get_pc");
  a.get_icnt = dlsym(a.handle, "difftest_get_instr_count");
  a.state_hash = dlsym(a.handle, "difftest_state_hash");
  a.set_store_hash = dlsym(a.handle, "difftest_set_store_hash");
  a.store_hash_reset = dlsym(a.handle, "difftest_store_hash_reset");
  unsigned *rsz = (unsigned *)dlsym(a.handle, "DIFFTEST_REG_SIZE");
  assert(a.init && a.memcpy_fn && a.regcpy && a.exec && a.set_jit && a.jit_stats && rsz);
  a.reg_size = *rsz;
  a.init(0);
  if (a.get_pc && a.get_pc() != RAM_BASE) {
    uint64_t init_pc = a.get_pc();
    uint64_t *rb = calloc(1, a.reg_size);
    assert(rb);
    a.regcpy(rb, DIFFTEST_TO_DUT);
    bool found = false;
    for (size_t i = 32; i < a.reg_size / sizeof(uint64_t); ++i) {
      if (rb[i] == init_pc) { rb[i] = RAM_BASE; found = true; break; }
    }
    assert(found);
    a.regcpy(rb, DIFFTEST_TO_REF);
    free(rb);
    assert(a.get_pc() == RAM_BASE);
  }
  if (a.set_exec_mode) a.set_exec_mode(DIFFTEST_EXEC_FAST);
  if (a.set_store_hash) { a.set_store_hash(true); a.store_hash_reset(); }
  a.set_jit(jit_enabled);
  return a;
}

static size_t emit_li64(uint32_t *p, uint32_t rd, uint64_t val) {
  size_t n = 0;
  uint32_t lo32 = (uint32_t)val;
  if ((int64_t)(int32_t)lo32 == (int64_t)val) {
    int32_t lo12 = (int32_t)(lo32 << 20) >> 20;
    uint32_t up20 = (lo32 - (uint32_t)lo12);
    if (up20) {
      p[n++] = INSN_LUI(rd, up20);
      if (lo12) p[n++] = INSN_ADDI(rd, rd, lo12);
    } else {
      p[n++] = INSN_ADDI(rd, 0, lo12);
    }
    return n;
  }
  p[n++] = INSN_ADDI(rd, 0, (int32_t)((val >> 53) & 0x7ffu)); p[n++] = INSN_SLLI(rd, rd, 11);
  p[n++] = INSN_ADDI(rd, rd, (int32_t)((val >> 42) & 0x7ffu)); p[n++] = INSN_SLLI(rd, rd, 11);
  p[n++] = INSN_ADDI(rd, rd, (int32_t)((val >> 31) & 0x7ffu)); p[n++] = INSN_SLLI(rd, rd, 11);
  p[n++] = INSN_ADDI(rd, rd, (int32_t)((val >> 20) & 0x7ffu)); p[n++] = INSN_SLLI(rd, rd, 11);
  p[n++] = INSN_ADDI(rd, rd, (int32_t)((val >> 9)  & 0x7ffu)); p[n++] = INSN_SLLI(rd, rd, 9);
  p[n++] = INSN_ADDI(rd, rd, (int32_t)(val & 0x1ffu));
  return n;
}

static void exec_steps(const NemuApi *api, uint64_t steps) {
  uint64_t start = api->get_icnt ? api->get_icnt() : 0;
  for (int iter = 0; iter < 16; ++iter) {
    uint64_t done = (api->get_icnt ? api->get_icnt() : 0) - start;
    if (done >= steps) break;
    api->exec(steps - done);
  }
}

static TestOutcome capture_outcome(const NemuApi *api, uint64_t watch_addr, size_t watch_words) {
  TestOutcome out;
  memset(&out, 0, sizeof(out));
  uint8_t *rb = calloc(1, api->reg_size);
  assert(rb);
  api->regcpy(rb, DIFFTEST_TO_DUT);
  memcpy(out.gpr, rb, sizeof(out.gpr));
  free(rb);
  out.pc = api->get_pc ? api->get_pc() : 0;
  out.icnt = api->get_icnt ? api->get_icnt() : 0;
  api->jit_stats(out.jit_stats);
  if (api->state_hash) out.hash_ok = api->state_hash(&out.hash);
  if (watch_addr && watch_words > 0) {
    if (watch_words > 8) watch_words = 8;
    api->memcpy_fn(watch_addr, out.mem_out, watch_words * sizeof(uint64_t), DIFFTEST_TO_DUT);
  }
  return out;
}

static TestOutcome run_in_child(const char *so_path, bool jit_enabled, ScenarioFn fn) {
  int fds[2];
  assert(pipe(fds) == 0);
  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    close(fds[0]);
    NemuApi api = load_nemu(so_path, jit_enabled);
    uint64_t watch_addr = 0;
    size_t watch_words = 0;
    fn(&api, &watch_addr, &watch_words);
    TestOutcome out = capture_outcome(&api, watch_addr, watch_words);
    assert(write(fds[1], &out, sizeof(out)) == (ssize_t)sizeof(out));
    close(fds[1]);
    _exit(0);
  }
  close(fds[1]);
  TestOutcome out;
  memset(&out, 0, sizeof(out));
  assert(read(fds[0], &out, sizeof(out)) == (ssize_t)sizeof(out));
  close(fds[0]);
  int st = 0;
  waitpid(pid, &st, 0);
  assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  return out;
}

static void assert_outcomes_equal(const char *name, const TestOutcome *off, const TestOutcome *on) {
  for (int i = 0; i < 32; ++i) {
    if (off->gpr[i] != on->gpr[i]) {
      fprintf(stderr, "FAIL [%s]: gpr[%d] off=0x%" PRIx64 " on=0x%" PRIx64 "\n", name, i, off->gpr[i], on->gpr[i]);
      exit(1);
    }
  }
  if (off->pc != on->pc || off->icnt != on->icnt ||
      memcmp(off->mem_out, on->mem_out, sizeof(off->mem_out)) != 0 ||
      (off->hash_ok == 0 && on->hash_ok == 0 && memcmp(&off->hash, &on->hash, sizeof(off->hash)) != 0)) {
    fprintf(stderr, "FAIL [%s]: state/mem/hash mismatch (pc 0x%" PRIx64 "/0x%" PRIx64 " icnt %" PRIu64 "/%" PRIu64 ")\n",
            name, off->pc, on->pc, off->icnt, on->icnt);
    exit(1);
  }
  if (on->jit_stats[2] == 0) {
    fprintf(stderr, "FAIL [%s]: expected jit_executed_instructions > 0, got 0\n", name);
    exit(1);
  }
  printf("PASS %-24s | jit_blks=%-4" PRIu64 " jit_insts=%-6" PRIu64 " pc=0x%" PRIx64 " x10=%" PRIu64 " x20=%" PRIu64 "\n",
         name, on->jit_stats[0], on->jit_stats[2], on->pc, on->gpr[10], on->gpr[20]);
}

/* Shared Sv39 page-table and M->S boot helpers */
static void setup_sv39_4k(const NemuApi *api, uint64_t root_pa, uint64_t l1_pa, uint64_t l0_pa,
                          uint64_t va_base, uint64_t pa_base, size_t npages, uint64_t flags) {
  uint64_t l2[512] = {0}, l1[512] = {0}, l0[512] = {0};
  l2[(va_base >> 30) & 0x1ffu] = make_pte(l1_pa, PTE_V);
  l1[(va_base >> 21) & 0x1ffu] = make_pte(l0_pa, PTE_V);
  uint64_t vpn0 = (va_base >> 12) & 0x1ffu;
  for (size_t i = 0; i < npages; ++i) l0[vpn0 + i] = make_pte(pa_base + i * 4096u, flags);
  api->memcpy_fn(root_pa, l2, sizeof(l2), DIFFTEST_TO_REF);
  api->memcpy_fn(l1_pa, l1, sizeof(l1), DIFFTEST_TO_REF);
  api->memcpy_fn(l0_pa, l0, sizeof(l0), DIFFTEST_TO_REF);
}

static void write_mboot_sv39(const NemuApi *api, uint64_t satp_val, uint64_t s_entry,
                             uint64_t medeleg, uint64_t stvec, uint64_t mstatus_extra, bool enter_m_first) {
  uint32_t mboot[64];
  size_t n = 0;
  mboot[n++] = INSN_ADDI(5, 0, 8);
  mboot[n++] = INSN_CSRRW(0, CSR_MNSTATUS, 5);
  n += emit_li64(mboot + n, 5, ~UINT64_C(0));
  mboot[n++] = INSN_CSRRW(0, CSR_PMPADDR0, 5);
  mboot[n++] = INSN_ADDI(5, 0, 0x1f);
  mboot[n++] = INSN_CSRRW(0, CSR_PMPCFG0, 5);
  if (medeleg) { n += emit_li64(mboot + n, 5, medeleg); mboot[n++] = INSN_CSRRW(0, CSR_MEDELEG, 5); }
  if (stvec)   { n += emit_li64(mboot + n, 5, stvec);   mboot[n++] = INSN_CSRRW(0, CSR_STVEC, 5); }
  n += emit_li64(mboot + n, 5, satp_val);
  mboot[n++] = INSN_CSRRW(0, CSR_SATP, 5);
  mboot[n++] = INSN_SFENCE_VMA(0, 0);
  n += emit_li64(mboot + n, 5, (1ULL << 11) | mstatus_extra);
  mboot[n++] = INSN_CSRRW(0, CSR_MSTATUS, 5);
  n += emit_li64(mboot + n, 5, s_entry);
  mboot[n++] = INSN_CSRRW(0, CSR_MEPC, 5);
  mboot[n++] = INSN_ADDI(10, 0, 0);
  mboot[n++] = enter_m_first ? INSN_JALR(0, 5, 0) : INSN_MRET;
  api->memcpy_fn(RAM_BASE, mboot, n * 4, DIFFTEST_TO_REF);
}

/* 1. Sv39 translated loads/stores (all widths) + misaligned + LPF/SPF trap handling */
static void load_sv39_mem_prog(const NemuApi *api, uint64_t *watch_addr, size_t *watch_words) {
  const uint64_t pt_r = RAM_BASE + 0x10000, pt_1 = RAM_BASE + 0x11000, pt_0 = RAM_BASE + 0x12000;
  const uint64_t s_code = RAM_BASE + 0x20000, s_trap = RAM_BASE + 0x21000, s_data = RAM_BASE + 0x22000;
  setup_sv39_4k(api, pt_r, pt_1, pt_0, s_code, s_code, 3, PTE_RWX);
  write_mboot_sv39(api, (UINT64_C(8) << 60) | (pt_r >> 12), s_code,
                   (1ULL << 13) | (1ULL << 15), s_trap, 0, false);

  uint32_t trap[16] = {
    INSN_CSRRS(22, CSR_SCAUSE, 0), INSN_ADD(20, 20, 22),
    INSN_CSRRS(23, CSR_STVAL, 0),  INSN_XOR(21, 21, 23),
    INSN_CSRRS(24, CSR_SEPC, 0),   INSN_ADDI(24, 24, 4),
    INSN_CSRRW(0, CSR_SEPC, 24),   INSN_SRET,
  };
  api->memcpy_fn(s_trap, trap, 8 * 4, DIFFTEST_TO_REF);

  uint32_t sc[128];
  size_t sn = 0;
  sn += emit_li64(sc + sn, 5, s_data);
  sn += emit_li64(sc + sn, 6, UINT64_C(0x112233448899aabb));
  sc[sn++] = INSN_ADDI(20, 0, 0);
  sc[sn++] = INSN_ADDI(21, 0, 0);
  sc[sn++] = INSN_ADDI(7, 0, 32);
  size_t sloop = sn;
  sc[sn++] = INSN_SD(6, 5, 0);  sc[sn++] = INSN_SW(6, 5, 16);
  sc[sn++] = INSN_SH(6, 5, 24); sc[sn++] = INSN_SB(6, 5, 28);
  sc[sn++] = INSN_LD(11, 5, 0); sc[sn++] = INSN_LW(12, 5, 16); sc[sn++] = INSN_LWU(13, 5, 16);
  sc[sn++] = INSN_LH(14, 5, 24); sc[sn++] = INSN_LHU(15, 5, 24);
  sc[sn++] = INSN_LB(16, 5, 28); sc[sn++] = INSN_LBU(17, 5, 28);
  sc[sn++] = INSN_LD(18, 5, 3); /* misaligned slow path */
  for (int r = 11; r <= 18; ++r) sc[sn++] = INSN_XOR(10, 10, r);
  sc[sn++] = INSN_ADDI(6, 6, 13);
  sc[sn++] = INSN_ADDI(7, 7, -1);
  { int32_t off = (int32_t)((sloop - sn) * 4); sc[sn++] = INSN_BNE(7, 0, off); }
  sn += emit_li64(sc + sn, 8, s_data + 0x1000);
  sc[sn++] = INSN_LD(19, 8, 8);  /* LPF: scause=13 */
  sc[sn++] = INSN_SD(10, 8, 16); /* SPF: scause=15 */
  sc[sn++] = INSN_SD(10, 5, 32); sc[sn++] = INSN_SD(20, 5, 40); sc[sn++] = INSN_SD(21, 5, 48);
  sc[sn++] = INSN_JAL(0, 0);
  api->memcpy_fn(s_code, sc, sn * 4, DIFFTEST_TO_REF);
  *watch_addr = s_data;
  *watch_words = 7;
}

static void scen_sv39_mem_and_faults(const NemuApi *api, uint64_t *wa, size_t *ww) {
  load_sv39_mem_prog(api, wa, ww);
  exec_steps(api, 4000);
}

/* 2. Scalar FP (VEX/FMA3 + zero fallback) + mstatus.FS == 0 EX_II trap */
static void scen_scalar_fp_and_fs_off(const NemuApi *api, uint64_t *wa, size_t *ww) {
  const uint64_t pt_r = RAM_BASE + 0x10000, pt_1 = RAM_BASE + 0x11000, pt_0 = RAM_BASE + 0x12000;
  const uint64_t s_code = RAM_BASE + 0x20000, s_trap = RAM_BASE + 0x21000, s_data = RAM_BASE + 0x22000;
  setup_sv39_4k(api, pt_r, pt_1, pt_0, s_code, s_code, 3, PTE_RWX);
  double init_vals[4] = { 1.5, 2.25, 0.0, -3.5 };
  api->memcpy_fn(s_data, init_vals, sizeof(init_vals), DIFFTEST_TO_REF);
  write_mboot_sv39(api, (UINT64_C(8) << 60) | (pt_r >> 12), s_code, (1ULL << 2), s_trap, (1ULL << 13), false);

  uint32_t trap[6] = {
    INSN_CSRRS(22, CSR_SCAUSE, 0), INSN_ADD(20, 20, 22),
    INSN_CSRRS(24, CSR_SEPC, 0),   INSN_ADDI(24, 24, 4),
    INSN_CSRRW(0, CSR_SEPC, 24),   INSN_SRET,
  };
  api->memcpy_fn(s_trap, trap, sizeof(trap), DIFFTEST_TO_REF);

  uint32_t sc[96];
  size_t sn = 0;
  sn += emit_li64(sc + sn, 5, s_data);
  sc[sn++] = INSN_ADDI(20, 0, 0);
  sc[sn++] = INSN_FLD(1, 5, 0); sc[sn++] = INSN_FLD(2, 5, 8);
  sc[sn++] = INSN_FLD(3, 5, 16); sc[sn++] = INSN_FLD(4, 5, 24);
  sc[sn++] = INSN_ADDI(7, 0, 40);
  size_t loop = sn;
  sc[sn++] = INSN_FADD_D(1, 1, 2);
  sc[sn++] = INSN_FMADD_D(5, 1, 2, 4);
  sc[sn++] = INSN_FMADD_D(6, 3, 2, 3); /* zero result fallback */
  sc[sn++] = INSN_FMUL_D(5, 5, 2);
  sc[sn++] = INSN_FDIV_D(1, 5, 2);
  sc[sn++] = INSN_FSQRT_D(2, 2);
  sc[sn++] = INSN_FSD(1, 5, 32); sc[sn++] = INSN_FSD(6, 5, 40);
  sc[sn++] = INSN_ADDI(7, 7, -1);
  { int32_t off = (int32_t)((loop - sn) * 4); sc[sn++] = INSN_BNE(7, 0, off); }
  sc[sn++] = INSN_CSRRS(10, CSR_FCSR, 0);
  sn += emit_li64(sc + sn, 8, (3ULL << 13));
  sc[sn++] = INSN_CSRRC(0, CSR_SSTATUS, 8); /* FS = Off */
  sc[sn++] = INSN_FADD_D(1, 1, 2);         /* MUST trap EX_II */
  sc[sn++] = INSN_SD(10, 5, 48); sc[sn++] = INSN_SD(20, 5, 56);
  sc[sn++] = INSN_JAL(0, 0);
  api->memcpy_fn(s_code, sc, sn * 4, DIFFTEST_TO_REF);
  exec_steps(api, 4000);
  *wa = s_data + 32; *ww = 4;
}

/* 3. Self-modifying code + FENCE.I in Sv39 S-mode */
static void scen_smc_fence_i(const NemuApi *api, uint64_t *wa, size_t *ww) {
  (void)wa; (void)ww;
  const uint64_t pt_r = RAM_BASE + 0x10000, pt_1 = RAM_BASE + 0x11000, pt_0 = RAM_BASE + 0x12000;
  const uint64_t s_code = RAM_BASE + 0x20000, fn_addr = RAM_BASE + 0x21000;
  setup_sv39_4k(api, pt_r, pt_1, pt_0, s_code, s_code, 2, PTE_RWX);
  write_mboot_sv39(api, (UINT64_C(8) << 60) | (pt_r >> 12), s_code, 0, 0, 0, false);

  uint32_t fn_v1[4] = { INSN_ADDI(10, 10, 1), INSN_ADDI(10, 10, 1), INSN_JALR(0, 1, 0), INSN_NOP };
  api->memcpy_fn(fn_addr, fn_v1, sizeof(fn_v1), DIFFTEST_TO_REF);

  uint32_t sc[64];
  size_t sn = 0;
  sn += emit_li64(sc + sn, 5, fn_addr);
  sc[sn++] = INSN_ADDI(6, 0, 20);
  size_t l1 = sn;
  sc[sn++] = INSN_JALR(1, 5, 0);
  sc[sn++] = INSN_ADDI(6, 6, -1);
  { int32_t off = (int32_t)((l1 - sn) * 4); sc[sn++] = INSN_BNE(6, 0, off); }
  sn += emit_li64(sc + sn, 7, (uint64_t)INSN_ADDI(10, 10, 100));
  sc[sn++] = INSN_SW(7, 5, 0);
  sc[sn++] = INSN_FENCE_I;
  sc[sn++] = INSN_ADDI(6, 0, 10);
  size_t l2 = sn;
  sc[sn++] = INSN_JALR(1, 5, 0);
  sc[sn++] = INSN_ADDI(6, 6, -1);
  { int32_t off = (int32_t)((l2 - sn) * 4); sc[sn++] = INSN_BNE(6, 0, off); }
  sc[sn++] = INSN_JAL(0, 0);
  api->memcpy_fn(s_code, sc, sn * 4, DIFFTEST_TO_REF);
  api->exec(2000);
}

/* 4. SFENCE.VMA on 4 KiB page AND sibling-offset 2 MiB superpage remap */
static void scen_sfence_4k_and_2m(const NemuApi *api, uint64_t *wa, size_t *ww) {
  (void)wa; (void)ww;
  const uint64_t pt_r = RAM_BASE + 0x10000, pt_1 = RAM_BASE + 0x11000, pt_0 = RAM_BASE + 0x12000;
  const uint64_t s_main = RAM_BASE + 0x20000, va_4k = RAM_BASE + 0x21000;
  const uint64_t pa_4k_a = RAM_BASE + 0x21000, pa_4k_b = RAM_BASE + 0x22000;
  const uint64_t va_2m = RAM_BASE + 0x200000, pa_2m_a = RAM_BASE + 0x200000, pa_2m_b = RAM_BASE + 0x400000;

  uint64_t l2[512] = {0}, l1[512] = {0}, l0[512] = {0};
  l2[(RAM_BASE >> 30) & 0x1ffu] = make_pte(pt_1, PTE_V);
  l1[0] = make_pte(pt_0, PTE_V);
  l1[1] = make_pte(pa_2m_a, PTE_RWX);
  l0[0x10] = make_pte(pt_r, PTE_RWX); l0[0x11] = make_pte(pt_1, PTE_RWX); l0[0x12] = make_pte(pt_0, PTE_RWX);
  l0[0x20] = make_pte(s_main, PTE_RWX); l0[0x21] = make_pte(pa_4k_a, PTE_RWX);
  api->memcpy_fn(pt_r, l2, sizeof(l2), DIFFTEST_TO_REF);
  api->memcpy_fn(pt_1, l1, sizeof(l1), DIFFTEST_TO_REF);
  api->memcpy_fn(pt_0, l0, sizeof(l0), DIFFTEST_TO_REF);

  uint32_t f11[2] = { INSN_ADDI(10, 10, 11), INSN_JALR(0, 1, 0) };
  uint32_t f22[2] = { INSN_ADDI(10, 10, 22), INSN_JALR(0, 1, 0) };
  uint32_t f33[2] = { INSN_ADDI(10, 10, 33), INSN_JALR(0, 1, 0) };
  uint32_t f44[2] = { INSN_ADDI(10, 10, 44), INSN_JALR(0, 1, 0) };
  api->memcpy_fn(pa_4k_a, f11, 8, DIFFTEST_TO_REF); api->memcpy_fn(pa_4k_b, f22, 8, DIFFTEST_TO_REF);
  api->memcpy_fn(pa_2m_a, f33, 8, DIFFTEST_TO_REF); api->memcpy_fn(pa_2m_b, f44, 8, DIFFTEST_TO_REF);
  write_mboot_sv39(api, (UINT64_C(8) << 60) | (pt_r >> 12), s_main, 0, 0, 0, false);

  uint32_t sc[128];
  size_t sn = 0;
  sn += emit_li64(sc + sn, 5, va_4k);
  sc[sn++] = INSN_ADDI(6, 0, 5);
  size_t l1_idx = sn;
  sc[sn++] = INSN_JALR(1, 5, 0); sc[sn++] = INSN_ADDI(6, 6, -1);
  { int32_t off = (int32_t)((l1_idx - sn) * 4); sc[sn++] = INSN_BNE(6, 0, off); }
  sn += emit_li64(sc + sn, 7, pt_0 + 0x21 * 8);
  sn += emit_li64(sc + sn, 8, make_pte(pa_4k_b, PTE_RWX));
  sc[sn++] = INSN_SD(8, 7, 0); sc[sn++] = INSN_SFENCE_VMA(5, 0); sc[sn++] = INSN_JALR(1, 5, 0);

  sn += emit_li64(sc + sn, 5, va_2m);
  sc[sn++] = INSN_ADDI(6, 0, 5);
  size_t l2_idx = sn;
  sc[sn++] = INSN_JALR(1, 5, 0); sc[sn++] = INSN_ADDI(6, 6, -1);
  { int32_t off = (int32_t)((l2_idx - sn) * 4); sc[sn++] = INSN_BNE(6, 0, off); }
  sn += emit_li64(sc + sn, 7, pt_1 + 8);
  sn += emit_li64(sc + sn, 8, make_pte(pa_2m_b, PTE_RWX));
  sc[sn++] = INSN_SD(8, 7, 0);
  sn += emit_li64(sc + sn, 9, va_2m + 0x10000); /* sibling 4K page in same 2M superpage */
  sc[sn++] = INSN_SFENCE_VMA(9, 0); sc[sn++] = INSN_JALR(1, 5, 0);
  sc[sn++] = INSN_JAL(0, 0);
  api->memcpy_fn(s_main, sc, sn * 4, DIFFTEST_TO_REF);
  api->exec(3000);
}

/* 5. SATP context switch isolation (same VA -> different code, no sfence.vma) */
static void scen_satp_switch_isolation(const NemuApi *api, uint64_t *wa, size_t *ww) {
  (void)wa; (void)ww;
  const uint64_t s_main = RAM_BASE + 0x20000, va_fn = RAM_BASE + 0x21000;
  const uint64_t pa_a = RAM_BASE + 0x21000, pa_b = RAM_BASE + 0x22000;
  const uint64_t ptA_r = RAM_BASE + 0x10000, ptA_1 = RAM_BASE + 0x11000, ptA_0 = RAM_BASE + 0x12000;
  const uint64_t ptB_r = RAM_BASE + 0x14000, ptB_1 = RAM_BASE + 0x15000, ptB_0 = RAM_BASE + 0x16000;

  setup_sv39_4k(api, ptA_r, ptA_1, ptA_0, s_main, s_main, 2, PTE_RWX);
  uint64_t l2[512] = {0}, l1[512] = {0}, l0[512] = {0};
  l2[(s_main >> 30) & 0x1ffu] = make_pte(ptB_1, PTE_V);
  l1[(s_main >> 21) & 0x1ffu] = make_pte(ptB_0, PTE_V);
  l0[(s_main >> 12) & 0x1ffu] = make_pte(s_main, PTE_RWX);
  l0[(va_fn  >> 12) & 0x1ffu] = make_pte(pa_b, PTE_RWX);
  api->memcpy_fn(ptB_r, l2, sizeof(l2), DIFFTEST_TO_REF);
  api->memcpy_fn(ptB_1, l1, sizeof(l1), DIFFTEST_TO_REF);
  api->memcpy_fn(ptB_0, l0, sizeof(l0), DIFFTEST_TO_REF);

  uint32_t fa[2] = { INSN_ADDI(10, 10, 7), INSN_JALR(0, 1, 0) };
  uint32_t fb[2] = { INSN_ADDI(10, 10, 100), INSN_JALR(0, 1, 0) };
  api->memcpy_fn(pa_a, fa, 8, DIFFTEST_TO_REF); api->memcpy_fn(pa_b, fb, 8, DIFFTEST_TO_REF);

  uint64_t satpA = (UINT64_C(8) << 60) | (UINT64_C(1) << 44) | (ptA_r >> 12);
  uint64_t satpB = (UINT64_C(8) << 60) | (UINT64_C(2) << 44) | (ptB_r >> 12);
  write_mboot_sv39(api, satpA, s_main, 0, 0, 0, false);

  uint32_t sc[96];
  size_t sn = 0;
  sn += emit_li64(sc + sn, 5, va_fn);
  sn += emit_li64(sc + sn, 6, satpA);
  sn += emit_li64(sc + sn, 7, satpB);
  sc[sn++] = INSN_ADDI(8, 0, 10);
  size_t loop = sn;
  sc[sn++] = INSN_CSRRW(0, CSR_SATP, 6); sc[sn++] = INSN_JALR(1, 5, 0);
  sc[sn++] = INSN_CSRRW(0, CSR_SATP, 7); sc[sn++] = INSN_JALR(1, 5, 0);
  sc[sn++] = INSN_ADDI(8, 8, -1);
  { int32_t off = (int32_t)((loop - sn) * 4); sc[sn++] = INSN_BNE(8, 0, off); }
  sc[sn++] = INSN_JAL(0, 0);
  api->memcpy_fn(s_main, sc, sn * 4, DIFFTEST_TO_REF);
  api->exec(3000);
}

/* 6. Privilege switches: M->S mret (same VA different PA) + RVH VS->VU sret */
static void scen_priv_mret_and_vsret(const NemuApi *api, uint64_t *wa, size_t *ww) {
  (void)wa; (void)ww;
  const uint64_t pt_r = RAM_BASE + 0x10000, pt_1 = RAM_BASE + 0x11000, pt_0 = RAM_BASE + 0x12000;
  const uint64_t va_same = RAM_BASE + 0x20000, pa_s = RAM_BASE + 0x21000;
  const uint64_t vs_code = RAM_BASE + 0x22000, hs_trap = RAM_BASE + 0x24000;

  setup_sv39_4k(api, pt_r, pt_1, pt_0, va_same, pa_s, 1, PTE_RWX);
  uint64_t l0_extra = make_pte(hs_trap, PTE_RWX);
  api->memcpy_fn(pt_0 + ((hs_trap >> 12) & 0x1ffu) * 8, &l0_extra, 8, DIFFTEST_TO_REF);
  write_mboot_sv39(api, (UINT64_C(8) << 60) | (pt_r >> 12), va_same,
                   (1ULL << 2) | (1ULL << 22), hs_trap, 0, true);

  uint32_t m_at_same[2] = { INSN_ADDI(10, 10, 1), INSN_MRET };
  api->memcpy_fn(va_same, m_at_same, sizeof(m_at_same), DIFFTEST_TO_REF);

  uint32_t s_at_same[48];
  size_t sn = 0;
  s_at_same[sn++] = INSN_ADDI(10, 10, 50);
  s_at_same[sn++] = INSN_CSRRW(0, CSR_VSATP, 0);
  s_at_same[sn++] = INSN_CSRRW(0, CSR_HGATP, 0);
  sn += emit_li64(s_at_same + sn, 5, (1ULL << 7));  s_at_same[sn++] = INSN_CSRRW(0, CSR_HSTATUS, 5);
  sn += emit_li64(s_at_same + sn, 5, (1ULL << 8));  s_at_same[sn++] = INSN_CSRRW(0, CSR_SSTATUS, 5);
  sn += emit_li64(s_at_same + sn, 5, vs_code);      s_at_same[sn++] = INSN_CSRRW(0, CSR_SEPC, 5);
  s_at_same[sn++] = INSN_SRET;
  api->memcpy_fn(pa_s, s_at_same, sn * 4, DIFFTEST_TO_REF);

  uint32_t vsc[32];
  size_t vn = 0;
  vsc[vn++] = INSN_ADDI(10, 10, 100);
  vsc[vn++] = INSN_ADDI(6, 0, 5);
  size_t vloop = vn;
  vsc[vn++] = INSN_ADDI(10, 10, 2); vsc[vn++] = INSN_ADDI(6, 6, -1);
  { int32_t off = (int32_t)((vloop - vn) * 4); vsc[vn++] = INSN_BNE(6, 0, off); }
  vsc[vn++] = INSN_ADDI(5, 0, 1); vsc[vn++] = INSN_SLLI(5, 5, 8);
  vsc[vn++] = INSN_CSRRC(0, CSR_SSTATUS, 5);
  size_t auipc_idx = vn, vu_idx = vn + 4;
  vsc[vn++] = INSN_AUIPC(5, 0);
  vsc[vn++] = INSN_ADDI(5, 5, (int32_t)((vu_idx - auipc_idx) * 4));
  vsc[vn++] = INSN_CSRRW(0, CSR_SEPC, 5); vsc[vn++] = INSN_SRET;
  vsc[vn++] = INSN_CSRRS(11, CSR_SSTATUS, 0); /* VU CSR read -> EX_VI=22 to HS */
  vsc[vn++] = INSN_JAL(0, 0);
  api->memcpy_fn(vs_code, vsc, vn * 4, DIFFTEST_TO_REF);

  uint32_t vtr[4] = { INSN_CSRRS(12, CSR_SCAUSE, 0), INSN_ADDI(10, 10, 1000), INSN_ADD(10, 10, 12), INSN_JAL(0, 0) };
  api->memcpy_fn(hs_trap, vtr, sizeof(vtr), DIFFTEST_TO_REF);
  exec_steps(api, 2000);
}

/* 7. RVH HLV.W/HSV.W vs ordinary HS-mode satp HostTLB isolation (both orders) */
static void scen_rvh_hlv_hsv_isolation(const NemuApi *api, uint64_t *wa, size_t *ww) {
  const uint64_t s_main = RAM_BASE + 0x20000;
  const uint64_t va1 = RAM_BASE + 0x30000, va2 = RAM_BASE + 0x31000;
  const uint64_t pa_h1 = RAM_BASE + 0x30000, pa_h2 = RAM_BASE + 0x31000;
  const uint64_t pa_g1 = RAM_BASE + 0x32000, pa_g2 = RAM_BASE + 0x33000;
  const uint64_t ptH_r = RAM_BASE + 0x10000, ptH_1 = RAM_BASE + 0x11000, ptH_0 = RAM_BASE + 0x12000;
  const uint64_t ptV_r = RAM_BASE + 0x14000, ptV_1 = RAM_BASE + 0x15000, ptV_0 = RAM_BASE + 0x16000;

  uint64_t l2[512] = {0}, l1[512] = {0}, l0[512] = {0};
  l2[(s_main >> 30) & 0x1ffu] = make_pte(ptH_1, PTE_V);
  l1[(s_main >> 21) & 0x1ffu] = make_pte(ptH_0, PTE_V);
  l0[(s_main >> 12) & 0x1ffu] = make_pte(s_main, PTE_RWX);
  l0[(va1    >> 12) & 0x1ffu] = make_pte(pa_h1,  PTE_RWX);
  l0[(va2    >> 12) & 0x1ffu] = make_pte(pa_h2,  PTE_RWX);
  api->memcpy_fn(ptH_r, l2, sizeof(l2), DIFFTEST_TO_REF);
  api->memcpy_fn(ptH_1, l1, sizeof(l1), DIFFTEST_TO_REF);
  api->memcpy_fn(ptH_0, l0, sizeof(l0), DIFFTEST_TO_REF);

  memset(l2, 0, sizeof(l2)); memset(l1, 0, sizeof(l1)); memset(l0, 0, sizeof(l0));
  l2[(va1 >> 30) & 0x1ffu] = make_pte(ptV_1, PTE_V);
  l1[(va1 >> 21) & 0x1ffu] = make_pte(ptV_0, PTE_V);
  l0[(va1 >> 12) & 0x1ffu] = make_pte(pa_g1, PTE_RWX);
  l0[(va2 >> 12) & 0x1ffu] = make_pte(pa_g2, PTE_RWX);
  api->memcpy_fn(ptV_r, l2, sizeof(l2), DIFFTEST_TO_REF);
  api->memcpy_fn(ptV_1, l1, sizeof(l1), DIFFTEST_TO_REF);
  api->memcpy_fn(ptV_0, l0, sizeof(l0), DIFFTEST_TO_REF);

  uint32_t v_h1 = 0x11, v_g1 = 0x22, v_h2 = 0x33, v_g2 = 0x44;
  api->memcpy_fn(pa_h1, &v_h1, 4, DIFFTEST_TO_REF);
  api->memcpy_fn(pa_g1, &v_g1, 4, DIFFTEST_TO_REF);
  api->memcpy_fn(pa_h2, &v_h2, 4, DIFFTEST_TO_REF);
  api->memcpy_fn(pa_g2, &v_g2, 4, DIFFTEST_TO_REF);

  uint64_t satpH = (UINT64_C(8) << 60) | (ptH_r >> 12);
  uint64_t vsatpV = (UINT64_C(8) << 60) | (ptV_r >> 12);
  write_mboot_sv39(api, satpH, s_main, 0, 0, 0, false);

  uint32_t sc[96];
  size_t sn = 0;
  sn += emit_li64(sc + sn, 5, vsatpV);      sc[sn++] = INSN_CSRRW(0, CSR_VSATP, 5);
  sc[sn++] = INSN_CSRRW(0, CSR_HGATP, 0);
  sn += emit_li64(sc + sn, 5, (1ULL << 8)); sc[sn++] = INSN_CSRRW(0, CSR_HSTATUS, 5); /* SPVP=1 */
  sn += emit_li64(sc + sn, 5, va1);
  sn += emit_li64(sc + sn, 6, va2);
  sc[sn++] = INSN_ADDI(13, 0, 0x55);
  sc[sn++] = INSN_ADDI(17, 0, 0x66);
  sc[sn++] = INSN_ADDI(8, 0, 12);
  size_t loop = sn;
  /* Order A: ordinary load warms HostTLB, then HLV/HSV must still translate via vsatp */
  sc[sn++] = INSN_LW(11, 5, 0);
  sc[sn++] = INSN_HLV_W(12, 5);
  sc[sn++] = INSN_HSV_W(13, 5);
  sc[sn++] = INSN_LW(14, 5, 0);
  /* Order B: HLV executes first and must not populate HS HostTLB for subsequent LW/SW */
  sc[sn++] = INSN_HLV_W(15, 6);
  sc[sn++] = INSN_LW(16, 6, 0);
  sc[sn++] = INSN_SW(17, 6, 0);
  sc[sn++] = INSN_HLV_W(18, 6);
  sc[sn++] = INSN_ADD(10, 10, 11); sc[sn++] = INSN_ADD(10, 10, 12);
  sc[sn++] = INSN_ADD(10, 10, 14); sc[sn++] = INSN_ADD(10, 10, 15);
  sc[sn++] = INSN_ADD(10, 10, 16); sc[sn++] = INSN_ADD(10, 10, 18);
  sc[sn++] = INSN_ADDI(8, 8, -1);
  { int32_t off = (int32_t)((loop - sn) * 4); sc[sn++] = INSN_BNE(8, 0, off); }
  sc[sn++] = INSN_JAL(0, 0);
  api->memcpy_fn(s_main, sc, sn * 4, DIFFTEST_TO_REF);

  *wa = pa_h1;
  *ww = 2;
  exec_steps(api, 1000);
}

/* 8. RVV RAM fast path + batched store hash + mid-run jit_run_pool + csrcpy satp switch */
static void scen_rvv_run_and_csrcpy_inval(const NemuApi *api, uint64_t *wa, size_t *ww) {
  const uint64_t ptA_r = RAM_BASE + 0x10000, ptA_1 = RAM_BASE + 0x11000, ptA_0 = RAM_BASE + 0x12000;
  const uint64_t ptB_r = RAM_BASE + 0x14000, ptB_1 = RAM_BASE + 0x15000, ptB_0 = RAM_BASE + 0x16000;
  const uint64_t s_main = RAM_BASE + 0x20000;
  const uint64_t buf_a = RAM_BASE + 0x21000, buf_b = RAM_BASE + 0x22000, buf_a2 = RAM_BASE + 0x23000;

  setup_sv39_4k(api, ptA_r, ptA_1, ptA_0, s_main, s_main, 4, PTE_RWX);
  uint64_t l2[512] = {0}, l1[512] = {0}, l0[512] = {0};
  l2[(s_main >> 30) & 0x1ffu] = make_pte(ptB_1, PTE_V);
  l1[(s_main >> 21) & 0x1ffu] = make_pte(ptB_0, PTE_V);
  l0[(s_main >> 12) & 0x1ffu] = make_pte(s_main, PTE_RWX);
  l0[(buf_a  >> 12) & 0x1ffu] = make_pte(buf_a2, PTE_RWX);
  l0[(buf_b  >> 12) & 0x1ffu] = make_pte(buf_b,  PTE_RWX);
  api->memcpy_fn(ptB_r, l2, sizeof(l2), DIFFTEST_TO_REF);
  api->memcpy_fn(ptB_1, l1, sizeof(l1), DIFFTEST_TO_REF);
  api->memcpy_fn(ptB_0, l0, sizeof(l0), DIFFTEST_TO_REF);

  uint64_t satpA = (UINT64_C(8) << 60) | (UINT64_C(1) << 44) | (ptA_r >> 12);
  uint64_t satpB = (UINT64_C(8) << 60) | (UINT64_C(2) << 44) | (ptB_r >> 12);
  write_mboot_sv39(api, satpA, s_main, 0, 0, 0, false);

  uint32_t init_a[4]  = { 1, 2, 3, 4 };
  uint32_t init_b[4]  = { 10, 20, 30, 40 };
  uint32_t init_a2[4] = { 100, 200, 300, 400 };
  api->memcpy_fn(buf_a,  init_a,  sizeof(init_a),  DIFFTEST_TO_REF);
  api->memcpy_fn(buf_b,  init_b,  sizeof(init_b),  DIFFTEST_TO_REF);
  api->memcpy_fn(buf_a2, init_a2, sizeof(init_a2), DIFFTEST_TO_REF);

  uint32_t sc[64];
  size_t sn = 0;
  sn += emit_li64(sc + sn, 5, (1ULL << 9)); /* mstatus.VS = Initial */
  sc[sn++] = INSN_CSRRS(0, CSR_SSTATUS, 5);
  sc[sn++] = INSN_VSETIVLI(0, 4, 0xd0);     /* vl=4, e32, m1, ta, ma */
  sn += emit_li64(sc + sn, 5, buf_a);
  sn += emit_li64(sc + sn, 6, buf_b);
  sc[sn++] = INSN_ADDI(8, 0, 40);
  size_t loop = sn;
  sc[sn++] = INSN_ADDI(9, 9, 1);            /* 2-insn scalar JIT entry before RVV run */
  sc[sn++] = INSN_ADDI(9, 9, 1);
  sc[sn++] = INSN_VLE32_V(1, 5);
  sc[sn++] = INSN_VLE32_V(2, 6);
  size_t patch_idx = sn;
  sc[sn++] = INSN_VADD_VV(3, 1, 2);         /* mid-run stop PC */
  sc[sn++] = INSN_VSE32_V(3, 5);
  sc[sn++] = INSN_ADDI(8, 8, -1);
  { int32_t off = (int32_t)((loop - sn) * 4); sc[sn++] = INSN_BNE(8, 0, off); }
  sc[sn++] = INSN_LW(11, 5, 0); sc[sn++] = INSN_LW(12, 5, 4);
  sc[sn++] = INSN_LW(13, 5, 8); sc[sn++] = INSN_LW(14, 5, 12);
  sc[sn++] = INSN_ADD(10, 11, 12); sc[sn++] = INSN_ADD(10, 10, 13); sc[sn++] = INSN_ADD(10, 10, 14);
  sc[sn++] = INSN_JAL(0, 0);
  api->memcpy_fn(s_main, sc, sn * 4, DIFFTEST_TO_REF);

  /* Warm up JIT scalar loop + jit_run_pool (25+ iters), then stop mid-slice at patch_pc. */
  const uint64_t patch_pc = s_main + patch_idx * 4;
  exec_steps(api, 220);
  for (int i = 0; i < 32 && api->get_pc() != patch_pc; ++i) {
    exec_steps(api, 1);
  }
  assert(api->get_pc() == patch_pc);

  /* Switch satp mid-slice via difftest_csrcpy at the exact same PC; flushes JIT + HostTLB. */
  if (api->csrcpy) {
    uint64_t csrs[4096];
    api->csrcpy(csrs, DIFFTEST_TO_DUT);
    csrs[CSR_SATP] = satpB;
    api->csrcpy(csrs, DIFFTEST_TO_REF);
  }

  *wa = buf_a2;
  *ww = 2;
  exec_steps(api, 400);
}

/* 9. Fork-after-JIT-warmup safety in Sv39 S-mode (with hot JIT-TLB + store hash) */
static void test_fork_after_warmup(const char *so_path) {
  TestOutcome ref = run_in_child(so_path, false, scen_sv39_mem_and_faults);
  int fds[2];
  assert(pipe(fds) == 0);
  pid_t p = fork();
  assert(p >= 0);
  if (p == 0) {
    close(fds[0]);
    NemuApi api = load_nemu(so_path, true);
    uint64_t wa = 0; size_t ww = 0;
    load_sv39_mem_prog(&api, &wa, &ww);
    exec_steps(&api, 800); /* warm up Sv39 JIT + JIT-TLB in parent */

    int cfds[2];
    assert(pipe(cfds) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
      close(cfds[0]);
      exec_steps(&api, 3200);
      TestOutcome cout = capture_outcome(&api, wa, ww);
      assert(write(cfds[1], &cout, sizeof(cout)) == (ssize_t)sizeof(cout));
      close(cfds[1]);
      _exit(0);
    }
    close(cfds[1]);
    exec_steps(&api, 3200);
    TestOutcome pout = capture_outcome(&api, wa, ww), cout;
    assert(read(cfds[0], &cout, sizeof(cout)) == (ssize_t)sizeof(cout));
    close(cfds[0]);
    int cst = 0;
    waitpid(child, &cst, 0);
    assert(WIFEXITED(cst) && WEXITSTATUS(cst) == 0);
    assert(write(fds[1], &pout, sizeof(pout)) == (ssize_t)sizeof(pout));
    assert(write(fds[1], &cout, sizeof(cout)) == (ssize_t)sizeof(cout));
    close(fds[1]);
    _exit(0);
  }
  close(fds[1]);
  TestOutcome pout, cout;
  assert(read(fds[0], &pout, sizeof(pout)) == (ssize_t)sizeof(pout));
  assert(read(fds[0], &cout, sizeof(cout)) == (ssize_t)sizeof(cout));
  close(fds[0]);
  int pst = 0;
  waitpid(p, &pst, 0);
  assert(WIFEXITED(pst) && WEXITSTATUS(pst) == 0);
  assert_outcomes_equal("fork_parent", &ref, &pout);
  assert_outcomes_equal("fork_child", &ref, &cout);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "Usage: %s <path/to/riscv64-nemu-interpreter-so>\n", argv[0]);
    return 2;
  }
  const char *so = argv[1];
  struct { const char *name; ScenarioFn fn; int reg; uint64_t want; } tests[] = {
    { "sv39_mem_and_faults",   scen_sv39_mem_and_faults,   20, 28   },
    { "scalar_fp_and_fs_off",  scen_scalar_fp_and_fs_off,  20, 2    },
    { "smc_fence_i",           scen_smc_fence_i,           10, 1050 },
    { "sfence_4k_and_2m",      scen_sfence_4k_and_2m,      10, 286  },
    { "satp_switch_isolation",    scen_satp_switch_isolation,    10, 1070 },
    { "priv_mret_and_vsret",      scen_priv_mret_and_vsret,      10, 1183 },
    { "rvh_hlv_hsv_isolation",    scen_rvh_hlv_hsv_isolation,    10, 4182 },
    { "rvv_run_and_csrcpy_inval", scen_rvv_run_and_csrcpy_inval, 10, 4010 },
  };
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
    TestOutcome off = run_in_child(so, false, tests[i].fn);
    TestOutcome on  = run_in_child(so, true,  tests[i].fn);
    assert_outcomes_equal(tests[i].name, &off, &on);
    assert(on.gpr[tests[i].reg] == tests[i].want);
  }
  test_fork_after_warmup(so);
  printf("ALL 10/10 DIFFERENTIAL JIT BOUNDARY TESTS PASSED\n");
  return 0;
}
