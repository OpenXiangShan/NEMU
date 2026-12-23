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

/* Native x86-64 basic-block JIT emitter, block cache, and assembly trampolines.
 *
 * Host Register & ABI Contract inside compiled blocks:
 *   %rbp : &cpu.gpr[16]._64 (gpr[0..31] sit at disp8 [-128..+120]; fpr at offset-128)
 *   %rdi : JitMemoryContext *context (preserved across blocks and helper trampolines)
 *   %r12 : context->table (L1 read JIT-TLB; write TLB at +JIT_HOSTTLB_WRITE_DELTA)
 *   %r13d: remaining instruction budget (decremented on block exit, saved to ctx[20])
 *   %rbx / %r9 / %r8 / %r15 / %r14 : pinned guest GPRs x2(sp), x8(s0), x10(a0), x14(a4), x15(a5)
 *   %rax, %rcx, %rdx, %rsi, %r10, %r11 : caller-saved scratch registers
 *
 * Exit return value (SysV 16B struct JitChainResult in {%rax, %rdx}):
 *   %rax = exit tag (NORMAL/SHORT/INTERP, edge_ptr|PATCH, or target_pc|INDIRECT)
 *   %rdx = next_pc (or tail_pc when %rax encodes INDIRECT)
 *
 * Arena layout (64 MiB):
 *   [0 .. code_used)                : emitted x86-64 code (grows upward)
 *   [metadata_start .. ARENA_SIZE)  : cold JitMemDesc / JitPatchEdge records (grows downward)
 *   Falls back to strict W^X (mprotect RW <-> RX) when RWX mmap is unavailable. */
#include "jit_internal.h"

#ifdef CONFIG_RISCV_JIT
#if defined(__x86_64__) && defined(__linux__)

#include <isa-all-instr.h>
#include <memory/host.h>
#include <memory/paddr.h>
#include <memory/store_log_hash.h>
#include <stddef.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

extern const rtlreg_t rzero;

#define JIT_ARENA_SIZE (64u * 1024u * 1024u)
#define JIT_BYTES_PER_INSTR 448u
#define JIT_IBCACHE_SIZE 4096u
#define JIT_IBCACHE_MASK (JIT_IBCACHE_SIZE - 1u)
#define JIT_BLK_TABLE_SIZE 65536u
#define JIT_BLK_MASK (JIT_BLK_TABLE_SIZE - 1u)
#define JIT_BLK_LIMIT 49152u

enum x86_reg {
  RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7,
  R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15,
  NO_REG = -1
};

enum x86_alu {
  ALU_ADD = 0, ALU_OR = 1, ALU_AND = 4, ALU_SUB = 5, ALU_XOR = 6, ALU_CMP = 7
};

enum jit_op {
  JIT_MOV, JIT_LI, JIT_ADD, JIT_SUB, JIT_AND, JIT_OR, JIT_XOR,
  JIT_SLL, JIT_SRL, JIT_SRA, JIT_SLT, JIT_SLTU,
  JIT_SH1ADD, JIT_SH2ADD, JIT_SH3ADD, JIT_ADDUW,
  JIT_SH1ADDUW, JIT_SH2ADDUW, JIT_SH3ADDUW, JIT_SLLIUW, JIT_MUL, JIT_PACKW,
  JIT_ZEXTB, JIT_ZEXTH, JIT_ZEXTW, JIT_SEXTB, JIT_SEXTH, JIT_NOT,
  JIT_CZERO_EQZ, JIT_CZERO_NEZ,
  /* M-ext & RVB */
  JIT_MULH, JIT_MULHU, JIT_MULHSU, JIT_DIV, JIT_DIVU, JIT_REM, JIT_REMU,
  JIT_ANDN, JIT_ORN, JIT_XNOR, JIT_MIN, JIT_MAX, JIT_MINU, JIT_MAXU,
  JIT_REV8, JIT_ROL, JIT_ROR, JIT_BCLR, JIT_BSET, JIT_BINV, JIT_BEXT,
  JIT_CLZ, JIT_CTZ, JIT_CPOP,
  /* Floating-point (bit-exact VEX/FMA3 + bitwise moves/sign-inject) */
  JIT_FMV_X_D, JIT_FMV_D_X, JIT_FMV_X_W, JIT_FMV_W_X,
  JIT_FSGNJ_D, JIT_FSGNJN_D, JIT_FSGNJX_D,
  JIT_FSGNJ_S, JIT_FSGNJN_S, JIT_FSGNJX_S,
  JIT_FEQ_D, JIT_FLT_D, JIT_FLE_D, JIT_FEQ_S, JIT_FLT_S, JIT_FLE_S,
  JIT_FCVT_D_W, JIT_FCVT_D_WU, JIT_FCVT_D_L, JIT_FCVT_D_S, JIT_FCVT_S_D,
  JIT_FADD_D, JIT_FSUB_D, JIT_FMUL_D, JIT_FDIV_D, JIT_FSQRT_D,
  JIT_FMADD_D, JIT_FMSUB_D, JIT_FNMSUB_D, JIT_FNMADD_D,
  JIT_FADD_S, JIT_FSUB_S, JIT_FMUL_S, JIT_FDIV_S, JIT_FSQRT_S,
  JIT_FMADD_S, JIT_FMSUB_S, JIT_FNMSUB_S, JIT_FNMADD_S,
  /* Control & Memory */
  JIT_BEQ, JIT_BNE, JIT_BLT, JIT_BGE, JIT_BLTU, JIT_BGEU,
  JIT_JAL, JIT_JR, JIT_JALR,
  JIT_LB, JIT_LH, JIT_LW, JIT_LD, JIT_LBU, JIT_LHU, JIT_LWU,
  JIT_SB, JIT_SH, JIT_SW, JIT_SD, JIT_FLD, JIT_FLW, JIT_FSD, JIT_FSW,
};

#ifdef CONFIG_QUERY_REF
typedef struct {
  bool valid;
  bool is_load;
  int base_off;
  uint64_t imm;
  vaddr_t pc;
} pending_query_t;
#endif

typedef struct {
  enum jit_op op;
  int dest, src1, src2, src3;
  bool word, immediate, supported, masked;
  uint8_t fp_rm;
  uint64_t imm;
  size_t entry, entry_jump;
  size_t tlb_miss, resume;
  size_t fp_slow[6];
  uint8_t fp_slow_cnt;
#ifdef CONFIG_PERF_OPT_SHARE
  size_t hash_slow, hash_done;
#endif
#ifdef CONFIG_QUERY_REF
  pending_query_t miss_pq;
#endif
} jit_instr_t;

typedef struct {
  uint8_t *base;
  size_t size, used;
  bool failed;
} emitter_t;

struct JitPatchEdge {
  uint8_t *patch_loc;
  bool masked;
};

typedef struct {
  uint64_t pc;
  void *chain_entry;
} JitIbEntry;

static uint8_t *code_arena;
static size_t code_used, page_size, metadata_start = JIT_ARENA_SIZE;
static bool initialized, usable, cache_full, wx_strict, host_fp_usable;
static jit_instr_t scratch[JIT_MAX_BLOCK_INSTRS];

static JitIbEntry jit_ibcache[2][JIT_IBCACHE_SIZE];
static uint64_t jit_ib_space[2];
static uint32_t jit_ib_flags[2];
static bool jit_ib_valid[2];
static JitBlock jit_blk_table[JIT_BLK_TABLE_SIZE];
static uint32_t jit_blk_count;
static uint32_t jit_blk_gen = 1;

static void protection_failure(const char *phase, void *address, size_t length) {
  int error = errno;
  static bool reported;
  if (!reported) {
    fprintf(stderr, "NEMU JIT disabled: mprotect %s address=%p length=%zu errno=%d (%s)\n",
            phase, address, length, error, strerror(error));
    reported = true;
  }
  usable = jit_is_enabled = false;
}

static int gpr_offset(const rtlreg_t *reg) {
  uintptr_t address = (uintptr_t)reg;
  uintptr_t base = (uintptr_t)&cpu.gpr[0]._64;
  if (address < base || address >= base + sizeof(cpu.gpr) ||
      (address - base) % sizeof(cpu.gpr[0]) != 0) return -1;
  return (int)(address - base);
}

static int source_offset(const rtlreg_t *reg) {
  return reg == &rzero ? -2 : gpr_offset(reg);
}

static inline int pinned_reg(int offset) {
  switch (offset) {
    case 2 * 8:  return RBX; /* x2 / sp */
    case 8 * 8:  return R9;  /* x8 / s0 */
    case 10 * 8: return R8;  /* x10 / a0 */
    case 14 * 8: return R15; /* x14 / a4 */
    case 15 * 8: return R14; /* x15 / a5 */
    default:     return NO_REG;
  }
}

static bool is_load(enum jit_op op) {
  return (op >= JIT_LB && op <= JIT_LWU) || op == JIT_FLD || op == JIT_FLW;
}

static bool is_fp_load(enum jit_op op) {
  return op == JIT_FLD || op == JIT_FLW;
}

#ifndef CONFIG_FPU_NONE
static bool is_fp_store(enum jit_op op) {
  return op == JIT_FSD || op == JIT_FSW;
}

static bool is_fp_op(enum jit_op op) {
  return op >= JIT_FMV_X_D && op <= JIT_FNMADD_S;
}

static bool is_fp_rm_op(enum jit_op op) {
  return op == JIT_FCVT_D_L || op == JIT_FCVT_S_D ||
         (op >= JIT_FADD_D && op <= JIT_FNMADD_S);
}

static int fpr_offset(const rtlreg_t *reg) {
  uintptr_t target = (uintptr_t)reg;
  uintptr_t base = (uintptr_t)&cpu.fpr[0]._64;
  if (target < base || target >= base + sizeof(cpu.fpr) ||
      (target - base) % sizeof(cpu.fpr[0]) != 0) return -1;
  return (int)(target - (uintptr_t)&cpu.gpr[0]._64);
}
#endif

#ifdef CONFIG_QUERY_REF
static bool is_unsigned_load(enum jit_op op) {
  return op >= JIT_LBU && op <= JIT_LWU;
}
#endif

static bool is_store(enum jit_op op) {
  return (op >= JIT_SB && op <= JIT_SD) || op == JIT_FSD || op == JIT_FSW;
}

static bool is_memory(enum jit_op op) {
  return is_load(op) || is_store(op);
}

static unsigned memory_width(enum jit_op op) {
  if (op == JIT_FLD || op == JIT_FSD) return 8;
  if (op == JIT_FLW || op == JIT_FSW) return 4;
  return 1u << ((op - (is_store(op) ? JIT_SB : JIT_LB)) & 3);
}

static bool is_branch(enum jit_op op) {
  return op >= JIT_BEQ && op <= JIT_BGEU;
}

static bool is_indirect(enum jit_op op) {
  return op == JIT_JR || op == JIT_JALR;
}

static bool is_control(enum jit_op op) {
  return is_branch(op) || op == JIT_JAL || is_indirect(op);
}

/* ==================== Instruction Description ==================== */

/* Translate one decoded sequential RISC-V instruction into a compact jit_instr_t.
 * Returns false for unsupported ops (CSR, RVV, AMO, system, etc.) so the compiler
 * terminates the run cleanly before them and hands off to the interpreter. */
static bool describe(const Decode *s, int exec_id, uint32_t ctx_flags, jit_instr_t *out) {
  (void)ctx_flags;
  const rtlreg_t *src1 = s->src1.preg;
  const rtlreg_t *src2 = s->src2.preg;
  bool immediate = false, word = false, unary = false;
  uint64_t imm = s->src2.imm;
  enum jit_op op;
  if (s->type != INSTR_TYPE_N) return false;

#define UNARY(name, operation) case EXEC_ID_##name: op = JIT_##operation; unary = true; break
#define REG(name, operation) case EXEC_ID_##name: op = JIT_##operation; break
#define WORD(name, operation) case EXEC_ID_##name: op = JIT_##operation; word = true; break
#define IMM(name, operation) case EXEC_ID_##name: op = JIT_##operation; immediate = true; break
#define WIMM(name, operation) case EXEC_ID_##name: op = JIT_##operation; immediate = true; word = true; break
#define CREG(name, operation) case EXEC_ID_##name: op = JIT_##operation; src1 = s->dest.preg; break
#define CWORD(name, operation) case EXEC_ID_##name: op = JIT_##operation; src1 = s->dest.preg; word = true; break
#define CIMM(name, operation) case EXEC_ID_##name: op = JIT_##operation; src1 = s->dest.preg; immediate = true; break
  switch (exec_id) {
    REG(add, ADD); REG(sub, SUB); REG(and, AND); REG(or, OR); REG(xor, XOR);
    REG(sll, SLL); REG(srl, SRL); REG(sra, SRA); REG(slt, SLT); REG(sltu, SLTU);
    REG(mul, MUL); WORD(mulw, MUL);
    REG(mulh, MULH); REG(mulhu, MULHU); REG(mulhsu, MULHSU);
    REG(div, DIV); REG(divu, DIVU); REG(rem, REM); REG(remu, REMU);
    WORD(divw, DIV); WORD(divuw, DIVU); WORD(remw, REM); WORD(remuw, REMU);
#ifdef CONFIG_RV_ZICOND
    REG(czero_eqz, CZERO_EQZ); REG(czero_nez, CZERO_NEZ);
#endif
#ifdef CONFIG_MODE_SYSTEM
    case EXEC_ID_lb_mmu: case EXEC_ID_lh_mmu: case EXEC_ID_lw_mmu: case EXEC_ID_ld_mmu: {
      if (!jit_fast_mode()) return false;
      op = exec_id == EXEC_ID_lb_mmu ? JIT_LB : exec_id == EXEC_ID_lh_mmu ? JIT_LH :
           exec_id == EXEC_ID_lw_mmu ? JIT_LW : JIT_LD;
      uint32_t raw = s->isa.instr.val;
      if ((raw & 3) == 3) {
        if ((raw & 0x7f) != 0x03 || ((raw >> 12) & 7) != (unsigned)(op - JIT_LB))
          return false;
      } else if ((raw & 1) || op < JIT_LW || ((raw >> 13) & 7) != (unsigned)(op - JIT_LB)) {
        return false;
      }
      immediate = true;
      break;
    }
    case EXEC_ID_lbu_mmu: case EXEC_ID_lhu_mmu: case EXEC_ID_lwu_mmu: {
      if (!jit_fast_mode() || ISDEF(CONFIG_AME_MEM_ACCESS_CHECK)) return false;
      if (!vaddr_read_uses_builtin()) return false;
      op = exec_id == EXEC_ID_lbu_mmu ? JIT_LBU :
           exec_id == EXEC_ID_lhu_mmu ? JIT_LHU : JIT_LWU;
      if ((s->isa.instr.val & 0x707f) != (0x03u | ((unsigned)(op - JIT_LB) << 12)))
        return false;
      immediate = true;
      break;
    }
#ifndef CONFIG_FPU_NONE
    case EXEC_ID_fld_mmu: case EXEC_ID_flw_mmu:
    case EXEC_ID_fsd_mmu: case EXEC_ID_fsw_mmu: {
      if (!jit_fast_mode() || !(ctx_flags & (1u << 7))) return false;
      op = exec_id == EXEC_ID_fld_mmu ? JIT_FLD :
           exec_id == EXEC_ID_flw_mmu ? JIT_FLW :
           exec_id == EXEC_ID_fsd_mmu ? JIT_FSD : JIT_FSW;
      if (is_fp_load(op) && !vaddr_read_uses_builtin()) return false;
      if (is_fp_store(op) && !vaddr_write_uses_builtin()) return false;
      immediate = true;
      break;
    }
#endif
    case EXEC_ID_sb_mmu: case EXEC_ID_sh_mmu: case EXEC_ID_sw_mmu: case EXEC_ID_sd_mmu: {
      if (!jit_fast_mode() || !vaddr_write_uses_builtin()) return false;
      op = exec_id == EXEC_ID_sb_mmu ? JIT_SB : exec_id == EXEC_ID_sh_mmu ? JIT_SH :
           exec_id == EXEC_ID_sw_mmu ? JIT_SW : JIT_SD;
      unsigned width = op - JIT_SB;
      uint32_t raw = s->isa.instr.val;
      if ((raw & 3) == 3) {
        if ((raw & 0x7f) != 0x23 || ((raw >> 12) & 7) != width) return false;
      } else if ((raw & 1) || width < 2 || ((raw >> 13) & 7) != width + 4) {
        return false;
      }
      immediate = true;
      break;
    }
#endif
#ifdef CONFIG_RVB
    REG(sh1add, SH1ADD); REG(sh2add, SH2ADD); REG(sh3add, SH3ADD);
    REG(adduw, ADDUW); REG(sh1adduw, SH1ADDUW); REG(sh2adduw, SH2ADDUW); REG(sh3adduw, SH3ADDUW);
    IMM(slliuw, SLLIUW);
    UNARY(sext_b, SEXTB); UNARY(sext_h, SEXTH); UNARY(zext_h, ZEXTH);
    WORD(packw, PACKW);
    REG(andn, ANDN); REG(orn, ORN); REG(xnor, XNOR);
    REG(min, MIN); REG(max, MAX); REG(minu, MINU); REG(maxu, MAXU);
    UNARY(rev8, REV8);
    REG(rol, ROL); WORD(rolw, ROL);
    REG(ror, ROR); IMM(rori, ROR); WORD(rorw, ROR); WIMM(roriw, ROR);
    REG(bclr, BCLR); IMM(bclri, BCLR);
    REG(bset, BSET); IMM(bseti, BSET);
    REG(binv, BINV); IMM(binvi, BINV);
    REG(bext, BEXT); IMM(bexti, BEXT);
    UNARY(clz, CLZ); case EXEC_ID_clzw: op = JIT_CLZ; unary = true; word = true; break;
    UNARY(ctz, CTZ); case EXEC_ID_ctzw: op = JIT_CTZ; unary = true; word = true; break;
    UNARY(cpop, CPOP); case EXEC_ID_cpopw: op = JIT_CPOP; unary = true; word = true; break;
#endif
#if !defined(CONFIG_FPU_NONE) && !defined(CONFIG_DIFFTEST_DIRTY_FS_VS)
    case EXEC_ID_fmv_x_d: case EXEC_ID_fmv_d_x: case EXEC_ID_fmv_x_w: case EXEC_ID_fmv_w_x:
    case EXEC_ID_fsgnjd: case EXEC_ID_fsgnjnd: case EXEC_ID_fsgnjxd:
    case EXEC_ID_fsgnjs: case EXEC_ID_fsgnjns: case EXEC_ID_fsgnjxs:
    case EXEC_ID_feqd: case EXEC_ID_fltd: case EXEC_ID_fled:
    case EXEC_ID_feqs: case EXEC_ID_flts: case EXEC_ID_fles:
    case EXEC_ID_fcvt_d_w: case EXEC_ID_fcvt_d_wu: case EXEC_ID_fcvt_d_l:
    case EXEC_ID_fcvt_d_s: case EXEC_ID_fcvt_s_d:
    case EXEC_ID_faddd: case EXEC_ID_fsubd: case EXEC_ID_fmuld: case EXEC_ID_fdivd: case EXEC_ID_fsqrtd:
    case EXEC_ID_fmaddd: case EXEC_ID_fmsubd: case EXEC_ID_fnmsubd: case EXEC_ID_fnmaddd:
    case EXEC_ID_fadds: case EXEC_ID_fsubs: case EXEC_ID_fmuls: case EXEC_ID_fdivs: case EXEC_ID_fsqrts:
    case EXEC_ID_fmadds: case EXEC_ID_fmsubs: case EXEC_ID_fnmsubs: case EXEC_ID_fnmadds: {
      if (!jit_fast_mode() || !(ctx_flags & (1u << 7))) return false;
      bool need_vex = true;
      bool d_fpr = true, s1_fpr = true, s2_fpr = false, has_s3 = false;
      switch (exec_id) {
        case EXEC_ID_fmv_x_d:  op = JIT_FMV_X_D;  need_vex = false; d_fpr = false; break;
        case EXEC_ID_fmv_d_x:  op = JIT_FMV_D_X;  need_vex = false; s1_fpr = false; break;
        case EXEC_ID_fmv_x_w:  op = JIT_FMV_X_W;  need_vex = false; d_fpr = false; break;
        case EXEC_ID_fmv_w_x:  op = JIT_FMV_W_X;  need_vex = false; s1_fpr = false; break;
        case EXEC_ID_fsgnjd:   op = JIT_FSGNJ_D;  need_vex = false; s2_fpr = true; break;
        case EXEC_ID_fsgnjnd:  op = JIT_FSGNJN_D; need_vex = false; s2_fpr = true; break;
        case EXEC_ID_fsgnjxd:  op = JIT_FSGNJX_D; need_vex = false; s2_fpr = true; break;
        case EXEC_ID_fsgnjs:   op = JIT_FSGNJ_S;  need_vex = false; s2_fpr = true; break;
        case EXEC_ID_fsgnjns:  op = JIT_FSGNJN_S; need_vex = false; s2_fpr = true; break;
        case EXEC_ID_fsgnjxs:  op = JIT_FSGNJX_S; need_vex = false; s2_fpr = true; break;
        case EXEC_ID_feqd:     op = JIT_FEQ_D;    d_fpr = false; s2_fpr = true; break;
        case EXEC_ID_fltd:     op = JIT_FLT_D;    d_fpr = false; s2_fpr = true; break;
        case EXEC_ID_fled:     op = JIT_FLE_D;    d_fpr = false; s2_fpr = true; break;
        case EXEC_ID_feqs:     op = JIT_FEQ_S;    d_fpr = false; s2_fpr = true; break;
        case EXEC_ID_flts:     op = JIT_FLT_S;    d_fpr = false; s2_fpr = true; break;
        case EXEC_ID_fles:     op = JIT_FLE_S;    d_fpr = false; s2_fpr = true; break;
        case EXEC_ID_fcvt_d_w:  op = JIT_FCVT_D_W;  s1_fpr = false; break;
        case EXEC_ID_fcvt_d_wu: op = JIT_FCVT_D_WU; s1_fpr = false; break;
        case EXEC_ID_fcvt_d_l:  op = JIT_FCVT_D_L;  s1_fpr = false; break;
        case EXEC_ID_fcvt_d_s:  op = JIT_FCVT_D_S;  break;
        case EXEC_ID_fcvt_s_d:  op = JIT_FCVT_S_D;  break;
        case EXEC_ID_faddd:    op = JIT_FADD_D;   s2_fpr = true; break;
        case EXEC_ID_fsubd:    op = JIT_FSUB_D;   s2_fpr = true; break;
        case EXEC_ID_fmuld:    op = JIT_FMUL_D;   s2_fpr = true; break;
        case EXEC_ID_fdivd:    op = JIT_FDIV_D;   s2_fpr = true; break;
        case EXEC_ID_fsqrtd:   op = JIT_FSQRT_D;  break;
        case EXEC_ID_fmaddd:   op = JIT_FMADD_D;  s2_fpr = true; has_s3 = true; break;
        case EXEC_ID_fmsubd:   op = JIT_FMSUB_D;  s2_fpr = true; has_s3 = true; break;
        case EXEC_ID_fnmsubd:  op = JIT_FNMSUB_D; s2_fpr = true; has_s3 = true; break;
        case EXEC_ID_fnmaddd:  op = JIT_FNMADD_D; s2_fpr = true; has_s3 = true; break;
        case EXEC_ID_fadds:    op = JIT_FADD_S;   s2_fpr = true; break;
        case EXEC_ID_fsubs:    op = JIT_FSUB_S;   s2_fpr = true; break;
        case EXEC_ID_fmuls:    op = JIT_FMUL_S;   s2_fpr = true; break;
        case EXEC_ID_fdivs:    op = JIT_FDIV_S;   s2_fpr = true; break;
        case EXEC_ID_fsqrts:   op = JIT_FSQRT_S;  break;
        case EXEC_ID_fmadds:   op = JIT_FMADD_S;  s2_fpr = true; has_s3 = true; break;
        case EXEC_ID_fmsubs:   op = JIT_FMSUB_S;  s2_fpr = true; has_s3 = true; break;
        case EXEC_ID_fnmsubs:  op = JIT_FNMSUB_S; s2_fpr = true; has_s3 = true; break;
        case EXEC_ID_fnmadds:  op = JIT_FNMADD_S; s2_fpr = true; has_s3 = true; break;
        default: return false;
      }
      if (need_vex && !host_fp_usable) return false;
      uint8_t fp_rm = 0;
      if (is_fp_rm_op(op)) {
        fp_rm = (uint8_t)((s->isa.instr.val >> 12) & 7u);
        if (fp_rm != 0 && fp_rm != 7) return false;
      }
      int dest = d_fpr ? fpr_offset(s->dest.preg) : gpr_offset(s->dest.preg);
      int o1 = s1_fpr ? fpr_offset(src1) : source_offset(src1);
      int o2 = s2_fpr ? fpr_offset(src2) : -2;
      int o3 = has_s3 ? fpr_offset(&cpu.fpr[s->isa.instr.fp.funct5]._64) : -2;
      if (dest < 0 || (!d_fpr && dest == 0) || o1 == -1 || o2 == -1 || o3 == -1) return false;
      *out = (jit_instr_t) { .op = op, .dest = dest, .src1 = o1, .src2 = o2, .src3 = o3,
          .supported = true, .fp_rm = fp_rm };
      return true;
    }
#endif
#ifdef CONFIG_RV_ZCB
    REG(c_mul, MUL);
    UNARY(c_zext_b, ZEXTB); UNARY(c_sext_b, SEXTB);
    UNARY(c_zext_h, ZEXTH); UNARY(c_sext_h, SEXTH);
    UNARY(c_zext_w, ZEXTW); UNARY(c_not, NOT);
#endif
    WORD(addw, ADD); WORD(subw, SUB); WORD(sllw, SLL); WORD(srlw, SRL); WORD(sraw, SRA);
    IMM(addi, ADD); IMM(andi, AND); IMM(ori, OR); IMM(xori, XOR);
    IMM(slli, SLL); IMM(srli, SRL); IMM(srai, SRA); IMM(slti, SLT); IMM(sltui, SLTU);
    WIMM(addiw, ADD); WIMM(slliw, SLL); WIMM(srliw, SRL); WIMM(sraiw, SRA);
    CREG(c_add, ADD); CREG(c_sub, SUB); CREG(c_and, AND); CREG(c_or, OR); CREG(c_xor, XOR);
    CWORD(c_addw, ADD); CWORD(c_subw, SUB);
    CIMM(c_addi, ADD); CIMM(c_andi, AND); CIMM(c_slli, SLL); CIMM(c_srli, SRL); CIMM(c_srai, SRA);
    case EXEC_ID_c_addiw: op = JIT_ADD; src1 = s->dest.preg; immediate = word = true; break;
    case EXEC_ID_p_inc: op = JIT_ADD; src1 = s->dest.preg; immediate = true; imm = 1; break;
    case EXEC_ID_p_dec: op = JIT_ADD; src1 = s->dest.preg; immediate = true; imm = UINT64_MAX; break;
    case EXEC_ID_c_mv: op = JIT_MOV; break;
    case EXEC_ID_p_sext_w: op = JIT_MOV; word = true; break;
    case EXEC_ID_p_li_0: op = JIT_LI; imm = 0; break;
    case EXEC_ID_p_li_1: op = JIT_LI; imm = 1; break;
    case EXEC_ID_c_li: op = JIT_LI; break;
    case EXEC_ID_auipc:
    case EXEC_ID_lui: op = JIT_LI; imm = s->src1.imm; break;
    default: return false;
  }
#undef UNARY
#undef REG
#undef WORD
#undef IMM
#undef WIMM
#undef CREG
#undef CWORD
#undef CIMM

  int dest = is_store(op) ? source_offset(s->dest.preg) : gpr_offset(s->dest.preg);
#ifndef CONFIG_FPU_NONE
  if (is_fp_load(op) || is_fp_store(op)) {
    uintptr_t target = (uintptr_t)s->dest.preg;
    uintptr_t base = (uintptr_t)&cpu.fpr[0]._64;
    if (target < base || target >= base + sizeof(cpu.fpr) ||
        (target - base) % sizeof(cpu.fpr[0]) != 0) return false;
    dest = (int)(target - (uintptr_t)&cpu.gpr[0]._64);
  }
#endif
  int offset1 = op == JIT_LI ? -2 : source_offset(src1);
  int offset2 = immediate || unary || op == JIT_LI || op == JIT_MOV ? -2 : source_offset(src2);
  if ((is_store(op) ? dest == -1 : dest < 0) ||
      offset1 == -1 || offset2 == -1 || (is_load(op) && dest == 0)) return false;
  *out = (jit_instr_t) { .op = op, .dest = dest, .src1 = offset1, .src2 = offset2,
      .word = word, .immediate = immediate, .supported = true,
      .imm = immediate || op == JIT_LI ? imm : 0 };
  return true;
}

static bool describe_control(const Decode *s, int exec_id, jit_instr_t *out) {
#ifdef CONFIG_BR_LOG
  (void)s; (void)out;
  return false;
#else
  uint32_t raw = s->isa.instr.val;
  if (s->type == INSTR_TYPE_I && jit_fast_mode()) {
    if (exec_id == EXEC_ID_p_ret || exec_id == EXEC_ID_c_jr ||
        (exec_id == EXEC_ID_jalr && ((raw >> 7) & 31) == 0)) {
      int src = exec_id == EXEC_ID_p_ret ? gpr_offset(&cpu.gpr[1]._64) :
                                              source_offset(s->src1.preg);
      if (src == -1) return false;
      *out = (jit_instr_t) { .op = JIT_JR, .dest = -2, .src1 = src, .src2 = -2,
          .supported = true, .imm = exec_id == EXEC_ID_jalr ? s->src2.imm : 0 };
      return true;
    }
    if ((exec_id == EXEC_ID_jalr && ((raw >> 7) & 31) == 1) ||
        (exec_id == EXEC_ID_c_jalr && s->src1.preg != &cpu.gpr[1]._64)) {
      int src = source_offset(s->src1.preg);
      if (src == -1) return false;
      *out = (jit_instr_t) { .op = JIT_JALR, .dest = gpr_offset(&cpu.gpr[1]._64),
          .src1 = src, .src2 = -2, .supported = true,
          .imm = exec_id == EXEC_ID_jalr ? s->src2.imm : 0 };
      return true;
    }
  }
  if (s->type == INSTR_TYPE_J) {
    unsigned rd;
    if ((raw & 0x7f) == 0x6f) rd = (raw >> 7) & 31;
    else if ((raw & 3) == 1 && ((raw >> 13) & 7) == 5) rd = 0;
    else return false;
    int dest = rd == 0 ? -2 : gpr_offset(rd == 1 ? &cpu.gpr[1]._64 : s->dest.preg);
    if (dest == -1) return false;
    *out = (jit_instr_t) { .op = JIT_JAL, .dest = dest, .src1 = -2,
        .src2 = -2, .supported = true, .imm = rd == 0 ? 0 : s->src2.imm };
    return true;
  }
  if (s->type != INSTR_TYPE_B) return false;
  const rtlreg_t *src1 = s->src1.preg, *src2 = s->src2.preg;
  enum jit_op op;
  if ((raw & 0x7f) == 0x63) {
    unsigned condition = (raw >> 12) & 7;
    switch (condition) {
      case 0: op = JIT_BEQ; break;
      case 1: op = JIT_BNE; break;
      case 4: op = JIT_BLT; break;
      case 5: op = JIT_BGE; break;
      case 6: op = JIT_BLTU; break;
      case 7: op = JIT_BGEU; break;
      default: return false;
    }
    unsigned rs1 = (raw >> 15) & 31, rs2 = (raw >> 20) & 31;
    if ((condition <= 1 || condition == 4 || condition == 5) && rs2 == 0)
      src2 = &rzero;
    else if ((condition == 4 || condition == 5) && rs1 == 0)
      src1 = &rzero;
  } else if ((raw & 3) == 1 && ((raw >> 13) & 7) >= 6) {
    op = ((raw >> 13) & 7) == 6 ? JIT_BEQ : JIT_BNE;
    src2 = &rzero;
  } else {
    return false;
  }
  int offset1 = source_offset(src1), offset2 = source_offset(src2);
  if (offset1 == -1 || offset2 == -1) return false;
  *out = (jit_instr_t) { .op = op, .dest = -2, .src1 = offset1,
      .src2 = offset2, .supported = true };
  return true;
#endif
}

/* ==================== Low-Level x86-64 Emitters ==================== */

static void bytes(emitter_t *e, const void *data, size_t size) {
  if (e->failed || size > e->size - e->used) { e->failed = true; return; }
  memcpy(e->base + e->used, data, size);
  e->used += size;
}

#define EMIT(e, ...) do { const uint8_t data[] = { __VA_ARGS__ }; bytes(e, data, sizeof(data)); } while (0)

static void imm32(emitter_t *e, uint32_t value) { bytes(e, &value, sizeof(value)); }
static void imm64(emitter_t *e, uint64_t value) { bytes(e, &value, sizeof(value)); }

static void emit_rex(emitter_t *e, bool w, int r, int x, int b) {
  uint8_t v = 0x40 | (w ? 8 : 0) | ((r >= 8) ? 4 : 0) | ((x >= 8) ? 2 : 0) | ((b >= 8) ? 1 : 0);
  if (v != 0x40) EMIT(e, v);
}

static size_t jump(emitter_t *e, uint8_t condition) {
  if (condition) EMIT(e, 0x0f, condition); /* jcc rel32 */
  else EMIT(e, 0xe9); /* jmp rel32 */
  size_t patch = e->used;
  imm32(e, 0);
  return patch;
}

static void patch_jump(emitter_t *e, size_t patch, size_t target) {
  if (e->failed || patch > e->used || e->used - patch < sizeof(int32_t)) {
    e->failed = true;
    return;
  }
  int64_t distance = (int64_t)target - (int64_t)(patch + sizeof(int32_t));
  if (distance < INT32_MIN || distance > INT32_MAX) { e->failed = true; return; }
  int32_t relative = (int32_t)distance;
  memcpy(e->base + patch, &relative, sizeof(relative));
}

static void emit_jump_abs_arena(emitter_t *e, uint8_t condition, void *target) {
  size_t patch = jump(e, condition);
  if (e->failed) return;
  int64_t dist = (uint8_t *)target - (e->base + patch + 4);
  if (dist < INT32_MIN || dist > INT32_MAX) { e->failed = true; return; }
  int32_t rel = (int32_t)dist;
  memcpy(e->base + patch, &rel, sizeof(rel));
}

static void emit_mov_rr(emitter_t *e, int dst, int src, bool w64) {
  if (dst == src && w64) return;
  emit_rex(e, w64, src, 0, dst);
  EMIT(e, 0x89, (uint8_t)(0xc0 | ((src & 7) << 3) | (dst & 7)));
}

static void emit_mov_rm_rbp(emitter_t *e, int dst, int32_t disp, bool w64) {
  emit_rex(e, w64, dst, 0, RBP);
  if (disp >= -128 && disp <= 127) {
    EMIT(e, 0x8b, (uint8_t)(0x45 | ((dst & 7) << 3)), (uint8_t)(int8_t)disp);
  } else {
    EMIT(e, 0x8b, (uint8_t)(0x85 | ((dst & 7) << 3)));
    imm32(e, (uint32_t)disp);
  }
}

static void emit_mov_mr_rbp(emitter_t *e, int32_t disp, int src, bool w64) {
  emit_rex(e, w64, src, 0, RBP);
  if (disp >= -128 && disp <= 127) {
    EMIT(e, 0x89, (uint8_t)(0x45 | ((src & 7) << 3)), (uint8_t)(int8_t)disp);
  } else {
    EMIT(e, 0x89, (uint8_t)(0x85 | ((src & 7) << 3)));
    imm32(e, (uint32_t)disp);
  }
}

static void emit_mov_ri(emitter_t *e, int dst, uint64_t imm) {
  if (imm == 0) {
    emit_rex(e, false, dst, 0, dst);
    EMIT(e, 0x31, (uint8_t)(0xc0 | ((dst & 7) << 3) | (dst & 7)));
  } else if (imm <= UINT32_MAX) {
    emit_rex(e, false, 0, 0, dst);
    EMIT(e, (uint8_t)(0xb8 | (dst & 7)));
    imm32(e, (uint32_t)imm);
  } else if ((uint64_t)(int64_t)(int32_t)imm == imm) {
    emit_rex(e, true, 0, 0, dst);
    EMIT(e, 0xc7, (uint8_t)(0xc0 | (dst & 7)));
    imm32(e, (uint32_t)imm);
  } else {
    emit_rex(e, true, 0, 0, dst);
    EMIT(e, (uint8_t)(0xb8 | (dst & 7)));
    imm64(e, imm);
  }
}

static void emit_mov_mi_rbp(emitter_t *e, int32_t disp, uint64_t imm) {
  if ((uint64_t)(int64_t)(int32_t)imm == imm) {
    EMIT(e, 0x48, 0xc7);
    if (disp >= -128 && disp <= 127) {
      EMIT(e, 0x45, (uint8_t)(int8_t)disp);
    } else {
      EMIT(e, 0x85);
      imm32(e, (uint32_t)disp);
    }
    imm32(e, (uint32_t)imm);
  } else {
    emit_mov_ri(e, RCX, imm);
    emit_mov_mr_rbp(e, disp, RCX, true);
  }
}

static void emit_lea_disp(emitter_t *e, int dst, int base, int32_t disp, bool w64) {
  if (disp == 0) { emit_mov_rr(e, dst, base, w64); return; }
  emit_rex(e, w64, dst, 0, base);
  uint8_t mod = (disp >= -128 && disp <= 127) ? 0x40 : 0x80;
  EMIT(e, 0x8d, (uint8_t)(mod | ((dst & 7) << 3) | (base & 7)));
  if ((base & 7) == 4) EMIT(e, 0x24);
  if (mod == 0x40) EMIT(e, (uint8_t)(int8_t)disp);
  else imm32(e, (uint32_t)disp);
}

static void emit_lea_sib(emitter_t *e, int dst, int base, int idx, unsigned scale, bool w64) {
  emit_rex(e, w64, dst, idx, base);
  uint8_t mod = ((base & 7) == 5) ? 0x40 : 0x00;
  EMIT(e, 0x8d, (uint8_t)(mod | ((dst & 7) << 3) | 4),
       (uint8_t)((scale << 6) | ((idx & 7) << 3) | (base & 7)));
  if (mod == 0x40) EMIT(e, 0);
}

static void emit_alu_rr(emitter_t *e, enum x86_alu op, int dst, int src, bool w64) {
  emit_rex(e, w64, src, 0, dst);
  EMIT(e, (uint8_t)((op << 3) | 0x01), (uint8_t)(0xc0 | ((src & 7) << 3) | (dst & 7)));
}

static void emit_alu_rm_rbp(emitter_t *e, enum x86_alu op, int dst, int32_t disp, bool w64) {
  emit_rex(e, w64, dst, 0, RBP);
  EMIT(e, (uint8_t)((op << 3) | 0x03), (uint8_t)(0x45 | ((dst & 7) << 3)), (uint8_t)(int8_t)disp);
}

static void emit_alu_mr_rbp(emitter_t *e, enum x86_alu op, int32_t disp, int src, bool w64) {
  emit_rex(e, w64, src, 0, RBP);
  EMIT(e, (uint8_t)((op << 3) | 0x01), (uint8_t)(0x45 | ((src & 7) << 3)), (uint8_t)(int8_t)disp);
}

static void emit_alu_ri(emitter_t *e, enum x86_alu op, int dst, int32_t imm, bool w64) {
  emit_rex(e, w64, 0, 0, dst);
  if (imm >= -128 && imm <= 127) {
    EMIT(e, 0x83, (uint8_t)(0xc0 | (op << 3) | (dst & 7)), (uint8_t)(int8_t)imm);
  } else {
    EMIT(e, 0x81, (uint8_t)(0xc0 | (op << 3) | (dst & 7)));
    imm32(e, (uint32_t)imm);
  }
}

static void emit_alu_mi_rbp(emitter_t *e, enum x86_alu op, int32_t disp, int32_t imm, bool w64) {
  emit_rex(e, w64, 0, 0, RBP);
  if (imm >= -128 && imm <= 127) {
    EMIT(e, 0x83, (uint8_t)(0x45 | (op << 3)), (uint8_t)(int8_t)disp, (uint8_t)(int8_t)imm);
  } else {
    EMIT(e, 0x81, (uint8_t)(0x45 | (op << 3)), (uint8_t)(int8_t)disp);
    imm32(e, (uint32_t)imm);
  }
}

static void emit_test_rr(emitter_t *e, int r1, int r2, bool w64) {
  emit_rex(e, w64, r2, 0, r1);
  EMIT(e, 0x85, (uint8_t)(0xc0 | ((r2 & 7) << 3) | (r1 & 7)));
}

static void emit_movsxd(emitter_t *e, int dst, int src) {
  emit_rex(e, true, dst, 0, src);
  EMIT(e, 0x63, (uint8_t)(0xc0 | ((dst & 7) << 3) | (src & 7)));
}

static void emit_shift_ri(emitter_t *e, uint8_t ext, int dst, uint8_t amt, bool w64) {
  if (amt == 0 && w64) return;
  emit_rex(e, w64, 0, 0, dst);
  EMIT(e, 0xc1, (uint8_t)(0xc0 | (ext << 3) | (dst & 7)), amt);
}

static void emit_shift_rcl(emitter_t *e, uint8_t ext, int dst, bool w64) {
  emit_rex(e, w64, 0, 0, dst);
  EMIT(e, 0xd3, (uint8_t)(0xc0 | (ext << 3) | (dst & 7)));
}

static void load_guest_to_reg(emitter_t *e, int reg, int offset) {
  if (offset == -2) {
    emit_mov_ri(e, reg, 0);
  } else {
    int p = pinned_reg(offset);
    if (p != NO_REG) emit_mov_rr(e, reg, p, true);
    else emit_mov_rm_rbp(e, reg, offset - 128, true);
  }
}

static void store_imm_to_guest(emitter_t *e, int offset, uint64_t imm) {
  int p = pinned_reg(offset);
  if (p != NO_REG) emit_mov_ri(e, p, imm);
  else emit_mov_mi_rbp(e, offset - 128, imm);
}

/* ==================== Assembly Trampolines ==================== */

/* Trampolines bridge C SysV ABI and the JIT register convention:
 *   - jit_run_chain(ctx, entry, budget, gpr16): loads pinned GPRs, enters native code,
 *     spills pinned GPRs and %r13d back on exit, returns JitChainResult in {%rax, %rdx}.
 *   - jit_slow_{load,store}_trampoline: spills pinned GPRs around C slow helpers so
 *     exceptions or register updates see coherent cpu.gpr[], then reloads %r12 & pinned GPRs.
 *   - jit_store_ram_slow_trampoline: preserves live JIT regs around store-hash flush/rollback. */

_Static_assert(offsetof(JitMemoryContext, table) == 0, "JitMemoryContext.table offset");
_Static_assert(offsetof(JitMemoryContext, ibcache) == 8, "JitMemoryContext.ibcache offset");
_Static_assert(offsetof(JitMemoryContext, initial_budget) == 16, "JitMemoryContext.initial_budget offset");
_Static_assert(offsetof(JitMemoryContext, remaining_budget) == 20, "JitMemoryContext.remaining_budget offset");

extern void jit_slow_load_trampoline(void) __attribute__((visibility("hidden")));
extern void jit_slow_store_trampoline(void) __attribute__((visibility("hidden")));
#ifdef CONFIG_PERF_OPT_SHARE
extern void jit_store_ram_slow_trampoline(void) __attribute__((visibility("hidden")));
__attribute__((used, visibility("hidden")))
void jit_store_ram_slow(JitMemoryContext *context, void *host, word_t data, unsigned len) {
  paddr_t paddr = host_to_guest(host);
  bool rollback = MUXDEF(CONFIG_STORE_LOG, dynamic_config.enable_store_log, false);
  if (unlikely(rollback)) {
    IFDEF(CONFIG_STORE_LOG_HASH, store_log_hash_fast_commit(context->store_hash_ptr));
    pmem_record_store_effect(paddr, len, data);
    host_write(host, len, data);
  } else {
    host_write(host, len, data);
#ifdef CONFIG_STORE_LOG_HASH
    if (likely(store_log_hash_enabled())) {
      context->store_hash_ptr = store_log_hash_fast_flush_and_append(
          context->store_hash_ptr, paddr, data, len);
    }
#endif
  }
}
#endif

__asm__(
  ".pushsection .text\n"
  ".p2align 4\n"
  ".globl jit_run_chain\n"
  ".hidden jit_run_chain\n"
  ".type jit_run_chain,@function\n"
  "jit_run_chain:\n"
  ".cfi_startproc\n"
  "endbr64\n"
  "push %rbx\n.cfi_adjust_cfa_offset 8\n.cfi_rel_offset rbx,0\n"
  "push %rbp\n.cfi_adjust_cfa_offset 8\n.cfi_rel_offset rbp,0\n"
  "push %r12\n.cfi_adjust_cfa_offset 8\n.cfi_rel_offset r12,0\n"
  "push %r13\n.cfi_adjust_cfa_offset 8\n.cfi_rel_offset r13,0\n"
  "push %r14\n.cfi_adjust_cfa_offset 8\n.cfi_rel_offset r14,0\n"
  "push %r15\n.cfi_adjust_cfa_offset 8\n.cfi_rel_offset r15,0\n"
  "sub $8,%rsp\n.cfi_adjust_cfa_offset 8\n"
  "mov %rcx,%rbp\n"
  "mov (%rdi),%r12\n"
  "mov %edx,%r13d\n"
  "mov %edx,16(%rdi)\n"
  "mov -112(%rbp),%rbx\n"
  "mov -64(%rbp),%r9\n"
  "mov -48(%rbp),%r8\n"
  "mov -16(%rbp),%r15\n"
  "mov -8(%rbp),%r14\n"
  "call *%rsi\n"
  "mov %rbx,-112(%rbp)\n"
  "mov %r9,-64(%rbp)\n"
  "mov %r8,-48(%rbp)\n"
  "mov %r15,-16(%rbp)\n"
  "mov %r14,-8(%rbp)\n"
  "mov %r13d,20(%rdi)\n"
  "add $8,%rsp\n.cfi_adjust_cfa_offset -8\n"
  "pop %r15\n.cfi_restore r15\n.cfi_adjust_cfa_offset -8\n"
  "pop %r14\n.cfi_restore r14\n.cfi_adjust_cfa_offset -8\n"
  "pop %r13\n.cfi_restore r13\n.cfi_adjust_cfa_offset -8\n"
  "pop %r12\n.cfi_restore r12\n.cfi_adjust_cfa_offset -8\n"
  "pop %rbp\n.cfi_restore rbp\n.cfi_adjust_cfa_offset -8\n"
  "pop %rbx\n.cfi_restore rbx\n.cfi_adjust_cfa_offset -8\n"
  "ret\n"
  ".cfi_endproc\n"
  ".size jit_run_chain,.-jit_run_chain\n"

  ".p2align 4\n"
  ".globl jit_slow_load_trampoline\n"
  ".hidden jit_slow_load_trampoline\n"
  ".type jit_slow_load_trampoline,@function\n"
  "jit_slow_load_trampoline:\n"
  ".cfi_startproc\n"
  "mov %rbx,-112(%rbp)\n"
  "mov %r9,-64(%rbp)\n"
  "mov %r8,-48(%rbp)\n"
  "mov %r15,-16(%rbp)\n"
  "mov %r14,-8(%rbp)\n"
  "mov %rsi,%r8\n"
  "mov %rax,%rsi\n"
  "push %rdi\n.cfi_adjust_cfa_offset 8\n"
  "sub $8,%rsp\n.cfi_adjust_cfa_offset 8\n"
  "call jit_slow_load\n"
  "add $8,%rsp\n.cfi_adjust_cfa_offset -8\n"
  "pop %rdi\n.cfi_adjust_cfa_offset -8\n"
  "mov (%rdi),%r12\n"
  "mov -112(%rbp),%rbx\n"
  "mov -64(%rbp),%r9\n"
  "mov -48(%rbp),%r8\n"
  "mov -16(%rbp),%r15\n"
  "mov -8(%rbp),%r14\n"
  "ret\n"
  ".cfi_endproc\n"
  ".size jit_slow_load_trampoline,.-jit_slow_load_trampoline\n"

  ".p2align 4\n"
  ".globl jit_slow_store_trampoline\n"
  ".hidden jit_slow_store_trampoline\n"
  ".type jit_slow_store_trampoline,@function\n"
  "jit_slow_store_trampoline:\n"
  ".cfi_startproc\n"
  "mov %rbx,-112(%rbp)\n"
  "mov %r9,-64(%rbp)\n"
  "mov %r8,-48(%rbp)\n"
  "mov %r15,-16(%rbp)\n"
  "mov %r14,-8(%rbp)\n"
  "mov %rsi,%r9\n"
  "mov %rax,%r8\n"
  "mov %r10,%rsi\n"
  "push %rdi\n.cfi_adjust_cfa_offset 8\n"
  "sub $8,%rsp\n.cfi_adjust_cfa_offset 8\n"
  "call jit_slow_store\n"
  "add $8,%rsp\n.cfi_adjust_cfa_offset -8\n"
  "pop %rdi\n.cfi_adjust_cfa_offset -8\n"
  "mov (%rdi),%r12\n"
  "mov -112(%rbp),%rbx\n"
  "mov -64(%rbp),%r9\n"
  "mov -48(%rbp),%r8\n"
  "mov -16(%rbp),%r15\n"
  "mov -8(%rbp),%r14\n"
  "ret\n"
  ".cfi_endproc\n"
  ".size jit_slow_store_trampoline,.-jit_slow_store_trampoline\n"
#ifdef CONFIG_PERF_OPT_SHARE
  ".p2align 4\n"
  ".globl jit_store_ram_slow_trampoline\n"
  ".hidden jit_store_ram_slow_trampoline\n"
  ".type jit_store_ram_slow_trampoline,@function\n"
  "jit_store_ram_slow_trampoline:\n"
  ".cfi_startproc\n"
  "push %rdi\n.cfi_adjust_cfa_offset 8\n"
  "push %rsi\n.cfi_adjust_cfa_offset 8\n"
  "push %r8\n.cfi_adjust_cfa_offset 8\n"
  "push %r9\n.cfi_adjust_cfa_offset 8\n"
  "push %r11\n.cfi_adjust_cfa_offset 8\n"
  "sub $8,%rsp\n.cfi_adjust_cfa_offset 8\n"
  "add %rdx,%rsi\n"
  "mov %rax,%rdx\n"
  "call jit_store_ram_slow\n"
  "add $8,%rsp\n.cfi_adjust_cfa_offset -8\n"
  "pop %r11\n.cfi_adjust_cfa_offset -8\n"
  "pop %r9\n.cfi_adjust_cfa_offset -8\n"
  "pop %r8\n.cfi_adjust_cfa_offset -8\n"
  "pop %rsi\n.cfi_adjust_cfa_offset -8\n"
  "pop %rdi\n.cfi_adjust_cfa_offset -8\n"
  "ret\n"
  ".cfi_endproc\n"
  ".size jit_store_ram_slow_trampoline,.-jit_store_ram_slow_trampoline\n"
#endif
  ".popsection\n"
);

/* ==================== Persistent JIT Block Table & Indirect Branch Cache ==================== */

/* Open-addressed 64K-entry block table indexed by (pc, ctx_space, ctx_flags) with O(1)
 * generation invalidation, paired with a 2-bank (U vs S/M) 4K-entry indirect branch cache. */
static inline uint32_t jit_blk_hash(vaddr_t pc, uint64_t ctx_space, uint32_t ctx_flags) {
  uint64_t h = (pc >> 1) ^ (pc >> 13) ^ (ctx_space * UINT64_C(0x9e3779b97f4a7c15)) ^
               ((uint64_t)ctx_flags * UINT64_C(0xbf58476d1ce4e5b9));
  return (uint32_t)((h ^ (h >> 16)) & JIT_BLK_MASK);
}

const JitBlock *jit_blk_find(vaddr_t pc, uint64_t ctx_space, uint32_t ctx_flags) {
  uint32_t slot = jit_blk_hash(pc, ctx_space, ctx_flags);
  uint32_t gen = jit_blk_gen;
  for (uint32_t step = 0; step < JIT_BLK_TABLE_SIZE; ++step) {
    const JitBlock *b = &jit_blk_table[slot];
    if (b->gen != gen) return NULL;
    if (b->pc == pc && b->ctx_space == ctx_space && b->ctx_flags == ctx_flags) {
      return b;
    }
    slot = (slot + 1u) & JIT_BLK_MASK;
  }
  return NULL;
}

uint32_t jit_x64_gen(void) {
  return jit_blk_gen;
}

static const JitBlock *jit_blk_insert(vaddr_t pc, uint64_t ctx_space, uint32_t ctx_flags,
                                      uint32_t span_flags, void *entry, void *chain_entry) {
  uint32_t slot = jit_blk_hash(pc, ctx_space, ctx_flags);
  uint32_t gen = jit_blk_gen;
  for (uint32_t step = 0; step < JIT_BLK_TABLE_SIZE; ++step) {
    JitBlock *b = &jit_blk_table[slot];
    if (b->gen != gen) {
      b->pc = pc;
      b->ctx_space = ctx_space;
      b->ctx_flags = ctx_flags;
      b->span_flags = span_flags;
      b->entry = entry;
      b->chain_entry = chain_entry;
      b->gen = gen;
      jit_blk_count++;
      return b;
    }
    if (b->pc == pc && b->ctx_space == ctx_space && b->ctx_flags == ctx_flags) {
      b->span_flags = span_flags;
      b->entry = entry;
      b->chain_entry = chain_entry;
      return b;
    }
    slot = (slot + 1u) & JIT_BLK_MASK;
  }
  return NULL;
}

void *jit_ibcache_for_ctx(uint64_t sp, uint32_t fl) {
  int bank = (cpu.mode == MODE_U) ? 0 : 1;
  if (unlikely(!jit_ib_valid[bank] || jit_ib_space[bank] != sp || jit_ib_flags[bank] != fl)) {
    memset(jit_ibcache[bank], 0xff, sizeof(jit_ibcache[bank]));
    jit_ib_space[bank] = sp;
    jit_ib_flags[bank] = fl;
    jit_ib_valid[bank] = true;
  }
  return jit_ibcache[bank];
}

void jit_ibcache_fill_entry(void *ibcache, vaddr_t pc, const JitBlock *target, bool masked) {
  if (target == NULL || target->chain_entry == NULL) return;
  if ((target->span_flags & JIT_MEMORY_RUN) &&
      (((target->span_flags & JIT_MEM_MASKED) != 0) != masked)) return;
  JitIbEntry *table = (JitIbEntry *)ibcache;
  uint32_t idx = (uint32_t)(((pc >> 1) ^ (pc >> 13)) & JIT_IBCACHE_MASK);
  table[idx].pc = pc;
  table[idx].chain_entry = target->chain_entry;
}

void jit_patch_edge_entry(JitPatchEdge *edge, const JitBlock *target) {
  if (edge == NULL || target == NULL || target->chain_entry == NULL) return;
  if ((target->span_flags & JIT_MEMORY_RUN) &&
      (((target->span_flags & JIT_MEM_MASKED) != 0) != edge->masked)) return;
  if (wx_strict) {
    *(void **)edge->patch_loc = target->chain_entry;
  } else {
    int64_t dist = (uint8_t *)target->chain_entry - (edge->patch_loc + 4);
    if (dist < INT32_MIN || dist > INT32_MAX) return;
    int32_t rel = (int32_t)dist;
    memcpy(edge->patch_loc, &rel, sizeof(rel));
    __builtin___clear_cache((char *)edge->patch_loc, (char *)edge->patch_loc + 4);
  }
}

/* ==================== Register-Pinned Chain Codegen ==================== */

#ifdef CONFIG_QUERY_REF
#define QUERY_OFFSET(field) ((int32_t)(offsetof(CPU_state, query_mem_event.field) - offsetof(CPU_state, gpr[16]._64)))

static void emit_query_const_pc_vaddr_reg(emitter_t *e, vaddr_t pc, int vaddr_reg, bool is_load_flag) {
  _Static_assert(sizeof(bool) == 1 && QUERY_OFFSET(mem_access_is_load) == QUERY_OFFSET(mem_access) + 1,
                 "query flags must be adjacent bytes");
  emit_mov_mr_rbp(e, QUERY_OFFSET(mem_access_vaddr), vaddr_reg, true);
  emit_mov_mi_rbp(e, QUERY_OFFSET(pc), pc);
  EMIT(e, 0x66, 0xc7, 0x85); imm32(e, (uint32_t)QUERY_OFFSET(mem_access));
  EMIT(e, 1, is_load_flag ? 1 : 0);
}

static void emit_flush_pending_query(emitter_t *e, const pending_query_t *pq) {
  if (!pq->valid) return;
  /* Preserves rsi, rdx, rdi, rbp, r12, r13, and all 5 pinned regs. Clobbers rax, rcx. */
  load_guest_to_reg(e, RAX, pq->base_off);
  if (pq->imm != 0) {
    if ((uint64_t)(int64_t)(int32_t)pq->imm == pq->imm) {
      emit_alu_ri(e, ALU_ADD, RAX, (int32_t)pq->imm, true);
    } else {
      emit_mov_ri(e, RCX, pq->imm);
      emit_alu_rr(e, ALU_ADD, RAX, RCX, true);
    }
  }
  emit_query_const_pc_vaddr_reg(e, pq->pc, RAX, pq->is_load);
}
#endif

static void emit_load_value_sib_reg(emitter_t *e, enum jit_op op, int dst) {
  uint8_t modrm = (uint8_t)(0x04 | ((dst & 7) << 3));
  switch (op) {
    case JIT_LB:  emit_rex(e, true,  dst, 0, 0); EMIT(e, 0x0f, 0xbe, modrm, 0x32); break;
    case JIT_LH:  emit_rex(e, true,  dst, 0, 0); EMIT(e, 0x0f, 0xbf, modrm, 0x32); break;
    case JIT_LW:  emit_rex(e, true,  dst, 0, 0); EMIT(e, 0x63, modrm, 0x32); break;
    case JIT_LD:  emit_rex(e, true,  dst, 0, 0); EMIT(e, 0x8b, modrm, 0x32); break;
    case JIT_LBU: emit_rex(e, false, dst, 0, 0); EMIT(e, 0x0f, 0xb6, modrm, 0x32); break;
    case JIT_LHU: emit_rex(e, false, dst, 0, 0); EMIT(e, 0x0f, 0xb7, modrm, 0x32); break;
    case JIT_LWU: emit_rex(e, false, dst, 0, 0); EMIT(e, 0x8b, modrm, 0x32); break;
    default: assert(0);
  }
}

static void emit_store_value_sib_reg(emitter_t *e, unsigned len, int src) {
  uint8_t modrm = (uint8_t)(0x04 | ((src & 7) << 3));
  switch (len) {
    case 1: emit_rex(e, false, src, 0, 0); EMIT(e, 0x88, modrm, 0x32); break;
    case 2: EMIT(e, 0x66); emit_rex(e, false, src, 0, 0); EMIT(e, 0x89, modrm, 0x32); break;
    case 4: emit_rex(e, false, src, 0, 0); EMIT(e, 0x89, modrm, 0x32); break;
    case 8: emit_rex(e, true,  src, 0, 0); EMIT(e, 0x89, modrm, 0x32); break;
    default: assert(0);
  }
}

static enum x86_alu jit_to_x86_alu(enum jit_op op) {
  switch (op) {
    case JIT_ADD: return ALU_ADD;
    case JIT_SUB: return ALU_SUB;
    case JIT_AND: return ALU_AND;
    case JIT_OR:  return ALU_OR;
    case JIT_XOR: return ALU_XOR;
    default:      return ALU_CMP;
  }
}

static void emit_pinned_alu(emitter_t *e, const jit_instr_t *insn,
                            bool const_known[32], uint64_t const_val[32]) {
  int d_off = insn->dest;
  int d_reg = pinned_reg(d_off);
  int s1_off = insn->src1;
  int s2_off = insn->src2;
  int s1_reg = s1_off >= 0 ? pinned_reg(s1_off) : NO_REG;
  int s2_reg = s2_off >= 0 ? pinned_reg(s2_off) : NO_REG;
  int d_gpr = d_off >= 0 ? d_off / 8 : -1;
  bool s1_const = (s1_off == -2) || (s1_off > 0 && const_known[s1_off / 8]);
  uint64_t s1_cval = (s1_off == -2) ? 0 : (s1_off > 0 ? const_val[s1_off / 8] : 0);

  if (insn->op == JIT_LI) {
    uint64_t v = insn->word ? (uint64_t)(int64_t)(int32_t)insn->imm : insn->imm;
    store_imm_to_guest(e, d_off, v);
    if (d_gpr > 0) { const_known[d_gpr] = true; const_val[d_gpr] = v; }
    return;
  }

  /* Fold constant + immediate ADD/MOV (e.g. lui/auipc + addi). */
  if (s1_const && insn->op == JIT_MOV) {
    uint64_t v = insn->word ? (uint64_t)(int64_t)(int32_t)s1_cval : s1_cval;
    store_imm_to_guest(e, d_off, v);
    if (d_gpr > 0) { const_known[d_gpr] = true; const_val[d_gpr] = v; }
    return;
  }
  if (s1_const && insn->immediate && insn->op == JIT_ADD) {
    uint64_t v = s1_cval + insn->imm;
    if (insn->word) v = (uint64_t)(int64_t)(int32_t)v;
    store_imm_to_guest(e, d_off, v);
    if (d_gpr > 0) { const_known[d_gpr] = true; const_val[d_gpr] = v; }
    return;
  }

  /* Clear destination constant status (will stay cleared unless set above). */
  if (d_gpr > 0) const_known[d_gpr] = false;

  /* Fast paths for common 64-bit instructions! */
  if (insn->op == JIT_MOV && !insn->word) {
    if (d_off == s1_off) return;
    if (d_reg != NO_REG) {
      load_guest_to_reg(e, d_reg, s1_off);
    } else if (s1_off == -2) {
      emit_mov_mi_rbp(e, d_off - 128, 0);
    } else if (s1_reg != NO_REG) {
      emit_mov_mr_rbp(e, d_off - 128, s1_reg, true);
    } else {
      emit_mov_rm_rbp(e, RAX, s1_off - 128, true);
      emit_mov_mr_rbp(e, d_off - 128, RAX, true);
    }
    return;
  }

  /* In-place 64-bit ADD/AND/OR/XOR/SUB with imm32 (c.addi, p.inc, p.dec, addi rd, rd, imm). */
  if (insn->immediate && !insn->word && d_off == s1_off &&
      (insn->op == JIT_ADD || insn->op == JIT_SUB || insn->op == JIT_AND ||
       insn->op == JIT_OR || insn->op == JIT_XOR) &&
      (uint64_t)(int64_t)(int32_t)insn->imm == insn->imm) {
    enum x86_alu alu = jit_to_x86_alu(insn->op);
    if (d_reg != NO_REG) emit_alu_ri(e, alu, d_reg, (int32_t)insn->imm, true);
    else emit_alu_mi_rbp(e, alu, d_off - 128, (int32_t)insn->imm, true);
    return;
  }

  /* 64-bit addi rd, rs1, imm32 with pinned rs1 -> LEA! */
  if (insn->immediate && !insn->word && insn->op == JIT_ADD &&
      s1_reg != NO_REG && (uint64_t)(int64_t)(int32_t)insn->imm == insn->imm) {
    int target = d_reg != NO_REG ? d_reg : RAX;
    emit_lea_disp(e, target, s1_reg, (int32_t)insn->imm, true);
    if (d_reg == NO_REG) emit_mov_mr_rbp(e, d_off - 128, RAX, true);
    return;
  }

  /* 64-bit shifts by immediate on pinned rd == rs1. */
  if (insn->immediate && !insn->word && d_off == s1_off && d_reg != NO_REG &&
      (insn->op == JIT_SLL || insn->op == JIT_SRL || insn->op == JIT_SRA)) {
    uint8_t ext = insn->op == JIT_SLL ? 4 : insn->op == JIT_SRL ? 5 : 7;
    emit_shift_ri(e, ext, d_reg, (uint8_t)(insn->imm & 63), true);
    return;
  }

  /* 64-bit register-register ADD/SUB/AND/OR/XOR with pinned dest. */
  if (!insn->immediate && !insn->word &&
      (insn->op == JIT_ADD || insn->op == JIT_SUB || insn->op == JIT_AND ||
       insn->op == JIT_OR || insn->op == JIT_XOR)) {
    enum x86_alu alu = jit_to_x86_alu(insn->op);
    bool comm = insn->op != JIT_SUB;
    if (d_reg != NO_REG && d_off == s1_off) {
      if (s2_off == -2) {
        if (insn->op == JIT_AND) emit_mov_ri(e, d_reg, 0);
      } else if (s2_reg != NO_REG) {
        emit_alu_rr(e, alu, d_reg, s2_reg, true);
      } else {
        emit_alu_rm_rbp(e, alu, d_reg, s2_off - 128, true);
      }
      return;
    }
    if (comm && d_reg != NO_REG && d_off == s2_off) {
      if (s1_off == -2) {
        if (insn->op == JIT_AND) emit_mov_ri(e, d_reg, 0);
      } else if (s1_reg != NO_REG) {
        emit_alu_rr(e, alu, d_reg, s1_reg, true);
      } else {
        emit_alu_rm_rbp(e, alu, d_reg, s1_off - 128, true);
      }
      return;
    }
    if (d_reg == NO_REG && d_off == s1_off && s2_reg != NO_REG) {
      emit_alu_mr_rbp(e, alu, d_off - 128, s2_reg, true);
      return;
    }
    if (comm && d_reg == NO_REG && d_off == s2_off && s1_reg != NO_REG) {
      emit_alu_mr_rbp(e, alu, d_off - 128, s1_reg, true);
      return;
    }
    if (insn->op == JIT_ADD && s1_reg != NO_REG && s2_reg != NO_REG) {
      int target = d_reg != NO_REG ? d_reg : RAX;
      emit_lea_sib(e, target, s1_reg, s2_reg, 0, true);
      if (d_reg == NO_REG) emit_mov_mr_rbp(e, d_off - 128, RAX, true);
      return;
    }
  }

  /* 64-bit sh1add/sh2add/sh3add with pinned regs -> 1-insn LEA! */
  if ((insn->op == JIT_SH1ADD || insn->op == JIT_SH2ADD || insn->op == JIT_SH3ADD) &&
      s1_reg != NO_REG && s2_reg != NO_REG) {
    unsigned scale = (unsigned)(insn->op - JIT_SH1ADD + 1);
    int target = d_reg != NO_REG ? d_reg : RAX;
    emit_lea_sib(e, target, s2_reg, s1_reg, scale, true);
    if (d_reg == NO_REG) emit_mov_mr_rbp(e, d_off - 128, RAX, true);
    return;
  }

  /* General path using RAX (and RCX for second operand / shift count). */
  int dst = (d_reg != NO_REG && d_reg != s2_reg) ? d_reg : RAX;
  /* For shifts/czero/packw/slt/adduw, compute cleanly in RAX to avoid clobbering src2. */
  if (insn->op == JIT_CZERO_EQZ || insn->op == JIT_CZERO_NEZ ||
      insn->op == JIT_PACKW || insn->op == JIT_SLT || insn->op == JIT_SLTU ||
      (insn->op >= JIT_ADDUW && insn->op <= JIT_SH3ADDUW) ||
      insn->op == JIT_SH1ADD || insn->op == JIT_SH2ADD || insn->op == JIT_SH3ADD ||
      (insn->op >= JIT_MULH && insn->op <= JIT_CPOP) ||
      insn->word) {
    dst = RAX;
  }

  load_guest_to_reg(e, dst, s1_off);

  /* Unary ops */
  switch (insn->op) {
    case JIT_MOV: goto store_out;
    case JIT_ZEXTB: emit_rex(e, false, dst, 0, dst); EMIT(e, 0x0f, 0xb6, (uint8_t)(0xc0 | ((dst & 7) << 3) | (dst & 7))); goto store_out;
    case JIT_ZEXTH: emit_rex(e, false, dst, 0, dst); EMIT(e, 0x0f, 0xb7, (uint8_t)(0xc0 | ((dst & 7) << 3) | (dst & 7))); goto store_out;
    case JIT_ZEXTW: emit_mov_rr(e, dst, dst, false); goto store_out;
    case JIT_SEXTB: emit_rex(e, true,  dst, 0, dst); EMIT(e, 0x0f, 0xbe, (uint8_t)(0xc0 | ((dst & 7) << 3) | (dst & 7))); goto store_out;
    case JIT_SEXTH: emit_rex(e, true,  dst, 0, dst); EMIT(e, 0x0f, 0xbf, (uint8_t)(0xc0 | ((dst & 7) << 3) | (dst & 7))); goto store_out;
    case JIT_NOT:   emit_rex(e, true,  0, 0, dst);   EMIT(e, 0xf7, (uint8_t)(0xd0 | (dst & 7))); goto store_out;
    case JIT_REV8:  EMIT(e, 0x48, 0x0f, 0xc8); goto store_out; /* bswap rax */
    case JIT_CLZ:
      if (insn->word) EMIT(e, 0xf3, 0x0f, 0xbd, 0xc0);       /* lzcnt eax, eax */
      else            EMIT(e, 0xf3, 0x48, 0x0f, 0xbd, 0xc0); /* lzcnt rax, rax */
      goto store_out;
    case JIT_CTZ:
      if (insn->word) EMIT(e, 0xf3, 0x0f, 0xbc, 0xc0);       /* tzcnt eax, eax */
      else            EMIT(e, 0xf3, 0x48, 0x0f, 0xbc, 0xc0); /* tzcnt rax, rax */
      goto store_out;
    case JIT_CPOP:
      if (insn->word) EMIT(e, 0xf3, 0x0f, 0xb8, 0xc0);       /* popcnt eax, eax */
      else            EMIT(e, 0xf3, 0x48, 0x0f, 0xb8, 0xc0); /* popcnt rax, rax */
      goto store_out;
    case JIT_SLLIUW:
      emit_mov_rr(e, dst, dst, false);
      emit_shift_ri(e, 4, dst, (uint8_t)(insn->imm & 63), true);
      goto store_out;
    default: break;
  }

  /* Immediate ops */
  if (insn->immediate) {
    if (insn->op == JIT_SLL || insn->op == JIT_SRL || insn->op == JIT_SRA) {
      uint8_t ext = insn->op == JIT_SLL ? 4 : insn->op == JIT_SRL ? 5 : 7;
      emit_shift_ri(e, ext, dst, (uint8_t)(insn->imm & (insn->word ? 31 : 63)), !insn->word);
      goto store_out;
    }
    if (insn->op == JIT_ROR) {
      uint8_t sh = (uint8_t)(insn->imm & (insn->word ? 31 : 63));
      if (insn->word) EMIT(e, 0xc1, 0xc8, sh);       /* ror eax, sh */
      else            EMIT(e, 0x48, 0xc1, 0xc8, sh); /* ror rax, sh */
      goto store_out;
    }
    if (insn->op == JIT_BCLR || insn->op == JIT_BSET || insn->op == JIT_BINV || insn->op == JIT_BEXT) {
      uint8_t bit = (uint8_t)(insn->imm & 63);
      uint8_t modrm = insn->op == JIT_BCLR ? 0xf0 : insn->op == JIT_BSET ? 0xe8 :
                      insn->op == JIT_BINV ? 0xf8 : 0xe0;
      EMIT(e, 0x48, 0x0f, 0xba, modrm, bit);
      if (insn->op == JIT_BEXT) EMIT(e, 0x0f, 0x92, 0xc0, 0x0f, 0xb6, 0xc0); /* setc al; movzx eax, al */
      goto store_out;
    }
    if (insn->word || (uint64_t)(int64_t)(int32_t)insn->imm == insn->imm) {
      enum x86_alu alu = jit_to_x86_alu(insn->op);
      emit_alu_ri(e, alu, dst, (int32_t)insn->imm, !insn->word);
      if (insn->op == JIT_SLT || insn->op == JIT_SLTU) {
        EMIT(e, 0x0f, insn->op == JIT_SLT ? 0x9c : 0x92, 0xc0, 0x0f, 0xb6, 0xc0);
      }
      goto store_out;
    }
    emit_mov_ri(e, RCX, insn->imm);
    s2_reg = RCX;
    s2_off = -1;
  }

  /* Register-register ops */
  bool w64 = !insn->word;
  switch (insn->op) {
    case JIT_ADD: case JIT_SUB: case JIT_AND: case JIT_OR: case JIT_XOR: {
      enum x86_alu alu = jit_to_x86_alu(insn->op);
      if (s2_reg != NO_REG) emit_alu_rr(e, alu, dst, s2_reg, w64);
      else if (s2_off == -2) {
        if (insn->op == JIT_AND) emit_mov_ri(e, dst, 0);
      } else {
        emit_alu_rm_rbp(e, alu, dst, s2_off - 128, w64);
      }
      break;
    }
    case JIT_MUL:
      if (s2_reg != NO_REG) {
        emit_rex(e, w64, dst, 0, s2_reg);
        EMIT(e, 0x0f, 0xaf, (uint8_t)(0xc0 | ((dst & 7) << 3) | (s2_reg & 7)));
      } else if (s2_off == -2) {
        emit_mov_ri(e, dst, 0);
      } else {
        emit_rex(e, w64, dst, 0, RBP);
        EMIT(e, 0x0f, 0xaf, (uint8_t)(0x45 | ((dst & 7) << 3)), (uint8_t)(int8_t)(s2_off - 128));
      }
      break;
    case JIT_SLL: case JIT_SRL: case JIT_SRA: {
      uint8_t ext = insn->op == JIT_SLL ? 4 : insn->op == JIT_SRL ? 5 : 7;
      load_guest_to_reg(e, RCX, s2_off);
      emit_shift_rcl(e, ext, dst, w64);
      break;
    }
    case JIT_SLT: case JIT_SLTU:
      if (s2_reg != NO_REG) emit_alu_rr(e, ALU_CMP, dst, s2_reg, w64);
      else if (s2_off == -2) emit_alu_ri(e, ALU_CMP, dst, 0, w64);
      else emit_alu_rm_rbp(e, ALU_CMP, dst, s2_off - 128, w64);
      EMIT(e, 0x0f, insn->op == JIT_SLT ? 0x9c : 0x92, 0xc0, 0x0f, 0xb6, 0xc0);
      break;
    case JIT_CZERO_EQZ: case JIT_CZERO_NEZ:
      emit_mov_ri(e, RDX, 0);
      if (s2_reg != NO_REG) emit_test_rr(e, s2_reg, s2_reg, true);
      else if (s2_off == -2) emit_test_rr(e, RDX, RDX, true);
      else emit_alu_mi_rbp(e, ALU_CMP, s2_off - 128, 0, true);
      EMIT(e, 0x48, 0x0f, insn->op == JIT_CZERO_EQZ ? 0x44 : 0x45, 0xc2); /* cmovz/nz rax, rdx */
      break;
    case JIT_PACKW:
      load_guest_to_reg(e, RCX, s2_off);
      EMIT(e, 0x0f, 0xb7, 0xc0, 0xc1, 0xe1, 0x10, 0x09, 0xc8);
      break;
    case JIT_ADDUW:
    case JIT_SH1ADD: case JIT_SH2ADD: case JIT_SH3ADD:
    case JIT_SH1ADDUW: case JIT_SH2ADDUW: case JIT_SH3ADDUW: {
      if (insn->op >= JIT_ADDUW && insn->op <= JIT_SH3ADDUW) EMIT(e, 0x89, 0xc0); /* mov eax, eax */
      int base = s2_reg;
      if (base == NO_REG) {
        load_guest_to_reg(e, RCX, s2_off);
        base = RCX;
      }
      unsigned scale = (insn->op == JIT_ADDUW) ? 0 :
                       (insn->op == JIT_SH1ADD || insn->op == JIT_SH1ADDUW) ? 1 :
                       (insn->op == JIT_SH2ADD || insn->op == JIT_SH2ADDUW) ? 2 : 3;
      emit_lea_sib(e, RAX, base, RAX, scale, true);
      break;
    }
    case JIT_MULH:
      load_guest_to_reg(e, RCX, s2_off);
      EMIT(e, 0x48, 0xf7, 0xe9); /* imul rcx */
      emit_mov_rr(e, RAX, RDX, true);
      break;
    case JIT_MULHU:
      load_guest_to_reg(e, RCX, s2_off);
      EMIT(e, 0x48, 0xf7, 0xe1); /* mul rcx */
      emit_mov_rr(e, RAX, RDX, true);
      break;
    case JIT_MULHSU:
      load_guest_to_reg(e, RCX, s2_off);
      emit_mov_rr(e, R10, RAX, true);
      EMIT(e, 0x48, 0xf7, 0xe1); /* mul rcx */
      emit_shift_ri(e, 7, R10, 63, true); /* sar r10, 63 */
      emit_alu_rr(e, ALU_AND, R10, RCX, true);
      emit_alu_rr(e, ALU_SUB, RDX, R10, true);
      emit_mov_rr(e, RAX, RDX, true);
      break;
    case JIT_DIV: case JIT_REM: {
      load_guest_to_reg(e, RCX, s2_off);
      emit_test_rr(e, RCX, RCX, w64);
      size_t j_zero = jump(e, 0x84);
      emit_alu_ri(e, ALU_CMP, RCX, -1, w64);
      size_t j_do = jump(e, 0x85);
      if (w64) {
        emit_mov_ri(e, RDX, UINT64_C(0x8000000000000000));
        emit_alu_rr(e, ALU_CMP, RAX, RDX, true);
      } else {
        emit_alu_ri(e, ALU_CMP, RAX, (int32_t)0x80000000u, false);
      }
      size_t j_ovf = jump(e, 0x84);
      patch_jump(e, j_do, e->used);
      if (w64) EMIT(e, 0x48, 0x99, 0x48, 0xf7, 0xf9); /* cqo; idiv rcx */
      else     EMIT(e, 0x99, 0xf7, 0xf9);             /* cdq; idiv ecx */
      if (insn->op == JIT_REM) emit_mov_rr(e, RAX, RDX, w64);
      size_t j_done = jump(e, 0);
      patch_jump(e, j_ovf, e->used);
      if (insn->op == JIT_REM) emit_mov_ri(e, RAX, 0);
      size_t j_done2 = jump(e, 0);
      patch_jump(e, j_zero, e->used);
      if (insn->op == JIT_DIV) emit_mov_ri(e, RAX, UINT64_MAX);
      patch_jump(e, j_done, e->used);
      patch_jump(e, j_done2, e->used);
      break;
    }
    case JIT_DIVU: case JIT_REMU: {
      load_guest_to_reg(e, RCX, s2_off);
      emit_test_rr(e, RCX, RCX, w64);
      size_t j_zero = jump(e, 0x84);
      EMIT(e, 0x31, 0xd2); /* xor edx, edx */
      if (w64) EMIT(e, 0x48, 0xf7, 0xf1); /* div rcx */
      else     EMIT(e, 0xf7, 0xf1);       /* div ecx */
      if (insn->op == JIT_REMU) emit_mov_rr(e, RAX, RDX, w64);
      size_t j_done = jump(e, 0);
      patch_jump(e, j_zero, e->used);
      if (insn->op == JIT_DIVU) emit_mov_ri(e, RAX, UINT64_MAX);
      patch_jump(e, j_done, e->used);
      break;
    }
    case JIT_ANDN:
      load_guest_to_reg(e, RCX, s2_off);
      EMIT(e, 0x48, 0xf7, 0xd1); /* not rcx */
      emit_alu_rr(e, ALU_AND, RAX, RCX, true);
      break;
    case JIT_ORN:
      load_guest_to_reg(e, RCX, s2_off);
      EMIT(e, 0x48, 0xf7, 0xd1); /* not rcx */
      emit_alu_rr(e, ALU_OR, RAX, RCX, true);
      break;
    case JIT_XNOR:
      load_guest_to_reg(e, RCX, s2_off);
      emit_alu_rr(e, ALU_XOR, RAX, RCX, true);
      EMIT(e, 0x48, 0xf7, 0xd0); /* not rax */
      break;
    case JIT_MIN: case JIT_MAX: case JIT_MINU: case JIT_MAXU: {
      load_guest_to_reg(e, RCX, s2_off);
      emit_alu_rr(e, ALU_CMP, RAX, RCX, true);
      uint8_t cc = insn->op == JIT_MIN ? 0x4f : insn->op == JIT_MAX ? 0x4c :
                   insn->op == JIT_MINU ? 0x47 : 0x42;
      EMIT(e, 0x48, 0x0f, cc, 0xc1); /* cmovcc rax, rcx */
      break;
    }
    case JIT_ROL: case JIT_ROR:
      load_guest_to_reg(e, RCX, s2_off);
      if (w64) EMIT(e, 0x48, 0xd3, insn->op == JIT_ROL ? 0xc0 : 0xc8);
      else     EMIT(e, 0xd3, insn->op == JIT_ROL ? 0xc0 : 0xc8);
      break;
    case JIT_BCLR:
      load_guest_to_reg(e, RCX, s2_off);
      EMIT(e, 0x48, 0x0f, 0xb3, 0xc8); /* btr rax, rcx */
      break;
    case JIT_BSET:
      load_guest_to_reg(e, RCX, s2_off);
      EMIT(e, 0x48, 0x0f, 0xab, 0xc8); /* bts rax, rcx */
      break;
    case JIT_BINV:
      load_guest_to_reg(e, RCX, s2_off);
      EMIT(e, 0x48, 0x0f, 0xbb, 0xc8); /* btc rax, rcx */
      break;
    case JIT_BEXT:
      load_guest_to_reg(e, RCX, s2_off);
      EMIT(e, 0x48, 0x0f, 0xa3, 0xc8);       /* bt rax, rcx */
      EMIT(e, 0x0f, 0x92, 0xc0, 0x0f, 0xb6, 0xc0); /* setc al; movzx eax, al */
      break;
    default:
      e->failed = true;
      return;
  }

store_out:
  if (insn->word) emit_movsxd(e, d_reg != NO_REG ? d_reg : RAX, dst);
  else if (d_reg != NO_REG) emit_mov_rr(e, d_reg, dst, true);
  if (d_reg == NO_REG) emit_mov_mr_rbp(e, d_off - 128, RAX, true);
}

#ifndef CONFIG_FPU_NONE
/* Scalar FP AVX/FMA fast path invariants:
 *   - Fast path runs only when host MXCSR is default RNE with all traps masked
 *     (host_fp_usable), guest fcsr has frm == RNE (0) and sticky fflags.NX == 1
 *     (emit_fp_fcsr_check), single-precision inputs are validly NaN-boxed
 *     (emit_fp_nanbox_check), and results avoid NaN/Inf/subnormal/underflow edge cases.
 *   - Any violation branches to a cold fp_slow stub (emit_fp_fallback) that retires
 *     earlier instructions and exits with JIT_EXIT_INTERP to re-execute via SoftFloat. */
static void emit_fp_set_dirty(emitter_t *e, bool *fp_dirty_done) {
  if (*fp_dirty_done) return;
  extern word_t csr_array[4096];
  emit_mov_ri(e, RCX, (uintptr_t)&csr_array[0x300]);
  EMIT(e, 0x48, 0x81, 0x09); imm32(e, 3u << 13); /* or qword [rcx], 0x6000 */
  *fp_dirty_done = true;
}

static inline void add_fp_slow(jit_instr_t *insn, size_t off) {
  assert(insn->fp_slow_cnt < 6);
  insn->fp_slow[insn->fp_slow_cnt++] = off;
}

static void emit_fp_fcsr_check(emitter_t *e, jit_instr_t *insn, uint8_t need_mask, uint8_t *checked_mask) {
  if ((*checked_mask & need_mask) == need_mask) return;
  extern word_t csr_array[4096];
  emit_mov_ri(e, RCX, (uintptr_t)&csr_array[0x003]);
  EMIT(e, 0x0f, 0xb6, 0x01); /* movzx eax, byte ptr [rcx] */
  EMIT(e, 0x24, need_mask);  /* and al, need_mask */
  EMIT(e, 0x3c, 0x01);       /* cmp al, 1 */
  add_fp_slow(insn, jump(e, 0x85));
  *checked_mask |= need_mask;
}

static void emit_fp_nanbox_check(emitter_t *e, jit_instr_t *insn, int s1_off, int s2_off, int s3_off) {
  if (s2_off == -2 && s3_off == -2) {
    /* cmp dword ptr [rbp + s1_off - 124], -1 */
    EMIT(e, 0x83, 0xbd); imm32(e, (uint32_t)(s1_off - 124)); EMIT(e, 0xff);
    add_fp_slow(insn, jump(e, 0x85));
    return;
  }
  /* mov eax, [rbp + s1_off - 124] */
  EMIT(e, 0x8b, 0x85); imm32(e, (uint32_t)(s1_off - 124));
  if (s2_off != -2) {
    /* and eax, [rbp + s2_off - 124] */
    EMIT(e, 0x23, 0x85); imm32(e, (uint32_t)(s2_off - 124));
  }
  if (s3_off != -2) {
    /* and eax, [rbp + s3_off - 124] */
    EMIT(e, 0x23, 0x85); imm32(e, (uint32_t)(s3_off - 124));
  }
  EMIT(e, 0x83, 0xf8, 0xff); /* cmp eax, -1 */
  add_fp_slow(insn, jump(e, 0x85));
}

static void emit_fp_op(emitter_t *e, jit_instr_t *insn,
                       bool const_known[32], bool *fp_dirty_done, uint8_t *fp_checked_mask
#ifdef CONFIG_QUERY_REF
                       , const pending_query_t *pq
#endif
                       ) {
#ifdef CONFIG_QUERY_REF
  insn->miss_pq = *pq;
#endif
  int d_off = insn->dest;
  int s1_off = insn->src1;
  int s2_off = insn->src2;
  int s3_off = insn->src3;

  switch (insn->op) {
    case JIT_FMV_X_D: {
      if (d_off > 0) const_known[d_off / 8] = false;
      int d_reg = pinned_reg(d_off);
      if (d_reg != NO_REG) {
        emit_mov_rm_rbp(e, d_reg, s1_off - 128, true);
      } else {
        emit_mov_rm_rbp(e, RAX, s1_off - 128, true);
        emit_mov_mr_rbp(e, d_off - 128, RAX, true);
      }
      return;
    }
    case JIT_FMV_X_W: {
      if (d_off > 0) const_known[d_off / 8] = false;
      int d_reg = pinned_reg(d_off);
      int t = d_reg != NO_REG ? d_reg : RAX;
      /* movsxd t, dword ptr [rbp + s1_off - 128] */
      emit_rex(e, true, t, 0, RBP);
      EMIT(e, 0x63, (uint8_t)(0x85 | ((t & 7) << 3))); imm32(e, (uint32_t)(s1_off - 128));
      if (d_reg == NO_REG) emit_mov_mr_rbp(e, d_off - 128, RAX, true);
      return;
    }
    case JIT_FMV_D_X: {
      int s1_reg = s1_off >= 0 ? pinned_reg(s1_off) : NO_REG;
      if (s1_reg != NO_REG) {
        emit_mov_mr_rbp(e, d_off - 128, s1_reg, true);
      } else {
        load_guest_to_reg(e, RAX, s1_off);
        emit_mov_mr_rbp(e, d_off - 128, RAX, true);
      }
      emit_fp_set_dirty(e, fp_dirty_done);
      return;
    }
    case JIT_FMV_W_X: {
      int s1_reg = s1_off >= 0 ? pinned_reg(s1_off) : NO_REG;
      int src = s1_reg != NO_REG ? s1_reg : RAX;
      if (s1_reg == NO_REG) load_guest_to_reg(e, RAX, s1_off);
      emit_mov_mr_rbp(e, d_off - 128, src, false);
      EMIT(e, 0xc7, 0x85); imm32(e, (uint32_t)(d_off - 124)); imm32(e, UINT32_MAX);
      emit_fp_set_dirty(e, fp_dirty_done);
      return;
    }
    case JIT_FSGNJ_D: case JIT_FSGNJN_D: case JIT_FSGNJX_D: {
      emit_mov_rm_rbp(e, RAX, s1_off - 128, true);
      if (s1_off == s2_off) {
        if (insn->op == JIT_FSGNJN_D) EMIT(e, 0x48, 0x0f, 0xba, 0xf8, 63);      /* btc rax, 63 */
        else if (insn->op == JIT_FSGNJX_D) EMIT(e, 0x48, 0x0f, 0xba, 0xf0, 63); /* btr rax, 63 */
      } else {
        emit_mov_rm_rbp(e, RCX, s2_off - 128, true);
        if (insn->op == JIT_FSGNJX_D) {
          EMIT(e, 0x48, 0xc1, 0xe9, 63, 0x48, 0xc1, 0xe1, 63); /* shr rcx, 63; shl rcx, 63 */
          emit_alu_rr(e, ALU_XOR, RAX, RCX, true);
        } else {
          if (insn->op == JIT_FSGNJN_D) EMIT(e, 0x48, 0xf7, 0xd1); /* not rcx */
          EMIT(e, 0x48, 0xd1, 0xe0, 0x48, 0xd1, 0xe8);             /* shl rax, 1; shr rax, 1 */
          EMIT(e, 0x48, 0xc1, 0xe9, 63, 0x48, 0xc1, 0xe1, 63);     /* shr rcx, 63; shl rcx, 63 */
          emit_alu_rr(e, ALU_OR, RAX, RCX, true);
        }
      }
      emit_mov_mr_rbp(e, d_off - 128, RAX, true);
      emit_fp_set_dirty(e, fp_dirty_done);
      return;
    }
    case JIT_FSGNJ_S: case JIT_FSGNJN_S: case JIT_FSGNJX_S: {
      emit_fp_nanbox_check(e, insn, s1_off, s2_off, -2);
      emit_mov_rm_rbp(e, RAX, s1_off - 128, false);
      if (s1_off == s2_off) {
        if (insn->op == JIT_FSGNJN_S) EMIT(e, 0x0f, 0xba, 0xf8, 31);      /* btc eax, 31 */
        else if (insn->op == JIT_FSGNJX_S) EMIT(e, 0x0f, 0xba, 0xf0, 31); /* btr eax, 31 */
      } else {
        emit_mov_rm_rbp(e, RCX, s2_off - 128, false);
        if (insn->op == JIT_FSGNJX_S) {
          EMIT(e, 0xc1, 0xe9, 31, 0xc1, 0xe1, 31);
          emit_alu_rr(e, ALU_XOR, RAX, RCX, false);
        } else {
          if (insn->op == JIT_FSGNJN_S) EMIT(e, 0xf7, 0xd1); /* not ecx */
          EMIT(e, 0xd1, 0xe0, 0xd1, 0xe8);
          EMIT(e, 0xc1, 0xe9, 31, 0xc1, 0xe1, 31);
          emit_alu_rr(e, ALU_OR, RAX, RCX, false);
        }
      }
      emit_mov_mr_rbp(e, d_off - 128, RAX, false);
      EMIT(e, 0xc7, 0x85); imm32(e, (uint32_t)(d_off - 124)); imm32(e, UINT32_MAX);
      emit_fp_set_dirty(e, fp_dirty_done);
      return;
    }
    case JIT_FEQ_D: case JIT_FLT_D: case JIT_FLE_D:
    case JIT_FEQ_S: case JIT_FLT_S: case JIT_FLE_S: {
      bool is_s = insn->op >= JIT_FEQ_S;
      if (is_s) emit_fp_nanbox_check(e, insn, s1_off, s2_off, -2);
      if (is_s) {
        EMIT(e, 0xc5, 0xf9, 0x6e, 0x85); imm32(e, (uint32_t)(s1_off - 128)); /* vmovd xmm0, [rbp+s1-128] */
        EMIT(e, 0xc5, 0xf8, 0x2e, 0x85); imm32(e, (uint32_t)(s2_off - 128)); /* vucomiss xmm0, [rbp+s2-128] */
      } else {
        EMIT(e, 0xc5, 0xfa, 0x7e, 0x85); imm32(e, (uint32_t)(s1_off - 128)); /* vmovq xmm0, [rbp+s1-128] */
        EMIT(e, 0xc5, 0xf9, 0x2e, 0x85); imm32(e, (uint32_t)(s2_off - 128)); /* vucomisd xmm0, [rbp+s2-128] */
      }
      add_fp_slow(insn, jump(e, 0x8a)); /* jp fp_slow (any NaN -> SoftFloat!) */
      if (d_off > 0) const_known[d_off / 8] = false;
      uint8_t setcc = (insn->op == JIT_FEQ_D || insn->op == JIT_FEQ_S) ? 0x94 :
                      (insn->op == JIT_FLT_D || insn->op == JIT_FLT_S) ? 0x92 : 0x96;
      EMIT(e, 0x0f, setcc, 0xc0, 0x0f, 0xb6, 0xc0); /* setcc al; movzx eax, al */
      int d_reg = pinned_reg(d_off);
      if (d_reg != NO_REG) emit_mov_rr(e, d_reg, RAX, true);
      else emit_mov_mr_rbp(e, d_off - 128, RAX, true);
      emit_fp_set_dirty(e, fp_dirty_done);
      return;
    }
    case JIT_FCVT_D_W: case JIT_FCVT_D_WU: case JIT_FCVT_D_L: {
      if (insn->op == JIT_FCVT_D_L) {
        emit_fp_fcsr_check(e, insn, insn->fp_rm == 7 ? 0xe1u : 0x01u, fp_checked_mask);
      }
      load_guest_to_reg(e, RAX, s1_off);
      EMIT(e, 0xc5, 0xf9, 0x57, 0xc0); /* vxorpd xmm0, xmm0, xmm0 */
      if (insn->op == JIT_FCVT_D_W) {
        EMIT(e, 0xc5, 0xfb, 0x2a, 0xc0);       /* vcvtsi2sd xmm0, xmm0, eax */
      } else {
        if (insn->op == JIT_FCVT_D_WU) EMIT(e, 0x89, 0xc0); /* mov eax, eax (zero-extend 32->64) */
        EMIT(e, 0xc4, 0xe1, 0xfb, 0x2a, 0xc0); /* vcvtsi2sd xmm0, xmm0, rax */
      }
      EMIT(e, 0xc5, 0xf9, 0xd6, 0x85); imm32(e, (uint32_t)(d_off - 128));
      emit_fp_set_dirty(e, fp_dirty_done);
      return;
    }
    case JIT_FCVT_D_S: {
      emit_fp_nanbox_check(e, insn, s1_off, -2, -2);
      /* Fallback on Inf/NaN so canonical NaN and sNaN NV stay exact; finite/subnormal/zero are exact. */
      emit_mov_rm_rbp(e, RAX, s1_off - 128, false);
      EMIT(e, 0x25); imm32(e, 0x7f800000u);
      EMIT(e, 0x3d); imm32(e, 0x7f800000u);
      add_fp_slow(insn, jump(e, 0x84));
      EMIT(e, 0xc5, 0xf9, 0x57, 0xc0);
      EMIT(e, 0xc5, 0xf9, 0x6e, 0x85); imm32(e, (uint32_t)(s1_off - 128));
      EMIT(e, 0xc5, 0xfa, 0x5a, 0xc0); /* vcvtss2sd xmm0, xmm0, xmm0 */
      EMIT(e, 0xc5, 0xf9, 0xd6, 0x85); imm32(e, (uint32_t)(d_off - 128));
      emit_fp_set_dirty(e, fp_dirty_done);
      return;
    }
    case JIT_FCVT_S_D: {
      emit_fp_fcsr_check(e, insn, insn->fp_rm == 7 ? 0xe1u : 0x01u, fp_checked_mask);
      EMIT(e, 0xc5, 0xfa, 0x7e, 0x85); imm32(e, (uint32_t)(s1_off - 128));
      EMIT(e, 0xc5, 0xfb, 0x5a, 0xc0); /* vcvtsd2ss xmm0, xmm0, xmm0 */
      EMIT(e, 0xc5, 0xf9, 0x7e, 0xc0); /* vmovd eax, xmm0 */
      EMIT(e, 0xc1, 0xe8, 23, 0x25); imm32(e, 0xffu);
      EMIT(e, 0x83, 0xe8, 1, 0x3d); imm32(e, 0xfeu);
      add_fp_slow(insn, jump(e, 0x83));
      EMIT(e, 0xc5, 0xf9, 0x7e, 0x85); imm32(e, (uint32_t)(d_off - 128));
      EMIT(e, 0xc7, 0x85); imm32(e, (uint32_t)(d_off - 124)); imm32(e, UINT32_MAX);
      emit_fp_set_dirty(e, fp_dirty_done);
      return;
    }
    default: break;
  }

  /* Double- and single-precision arithmetic + FMA (all guarded by RNE + NX==1 + normal result window). */
  bool is_s = insn->op >= JIT_FADD_S;
  emit_fp_fcsr_check(e, insn, insn->fp_rm == 7 ? 0xe1u : 0x01u, fp_checked_mask);
  if (is_s) emit_fp_nanbox_check(e, insn, s1_off, s2_off, s3_off);

  if (!is_s) {
    EMIT(e, 0xc5, 0xfa, 0x7e, 0x85); imm32(e, (uint32_t)(s1_off - 128)); /* vmovq xmm0, [rbp+s1-128] */
    switch (insn->op) {
      case JIT_FADD_D: EMIT(e, 0xc5, 0xfb, 0x58, 0x85); imm32(e, (uint32_t)(s2_off - 128)); break;
      case JIT_FSUB_D: EMIT(e, 0xc5, 0xfb, 0x5c, 0x85); imm32(e, (uint32_t)(s2_off - 128)); break;
      case JIT_FMUL_D: EMIT(e, 0xc5, 0xfb, 0x59, 0x85); imm32(e, (uint32_t)(s2_off - 128)); break;
      case JIT_FDIV_D: EMIT(e, 0xc5, 0xfb, 0x5e, 0x85); imm32(e, (uint32_t)(s2_off - 128)); break;
      case JIT_FSQRT_D: EMIT(e, 0xc5, 0xfb, 0x51, 0xc0); break;
      case JIT_FMADD_D: case JIT_FMSUB_D: case JIT_FNMSUB_D: case JIT_FNMADD_D: {
        EMIT(e, 0xc5, 0xfa, 0x7e, 0x8d); imm32(e, (uint32_t)(s2_off - 128)); /* vmovq xmm1, [rbp+s2-128] */
        uint8_t fop = insn->op == JIT_FMADD_D ? 0xa9 : insn->op == JIT_FMSUB_D ? 0xab :
                      insn->op == JIT_FNMSUB_D ? 0xad : 0xaf;
        EMIT(e, 0xc4, 0xe2, 0xf1, fop, 0x85); imm32(e, (uint32_t)(s3_off - 128));
        break;
      }
      default: e->failed = true; return;
    }
    EMIT(e, 0xc4, 0xe1, 0xf9, 0x7e, 0xc0); /* vmovq rax, xmm0 */
    if (insn->op == JIT_FADD_D || insn->op == JIT_FSUB_D) {
      EMIT(e, 0x48, 0xd1, 0xe0); /* shl rax, 1 */
      size_t j_zero_ok = jump(e, 0x84);
      EMIT(e, 0x48, 0xc1, 0xe8, 53, 0x83, 0xe8, 1, 0x3d); imm32(e, 0x7feu);
      add_fp_slow(insn, jump(e, 0x83));
      patch_jump(e, j_zero_ok, e->used);
    } else if (insn->op == JIT_FMUL_D) {
      EMIT(e, 0x48, 0xd1, 0xe0); /* shl rax, 1 */
      size_t j_zero = jump(e, 0x84);
      EMIT(e, 0x48, 0xc1, 0xe8, 53, 0x83, 0xe8, 1, 0x3d); imm32(e, 0x7feu);
      add_fp_slow(insn, jump(e, 0x83));
      size_t j_ok = jump(e, 0);
      patch_jump(e, j_zero, e->used);
      emit_mov_rm_rbp(e, RCX, s1_off - 128, true);
      EMIT(e, 0x48, 0xd1, 0xe1);
      size_t j_ok2 = jump(e, 0x84);
      emit_mov_rm_rbp(e, RCX, s2_off - 128, true);
      EMIT(e, 0x48, 0xd1, 0xe1);
      add_fp_slow(insn, jump(e, 0x85));
      patch_jump(e, j_ok, e->used);
      patch_jump(e, j_ok2, e->used);
    } else if (insn->op >= JIT_FMADD_D && insn->op <= JIT_FNMADD_D) {
      /* Exact zero fast path: if result is +-0.0 and c == +-0.0 and (a == +-0.0 || b == +-0.0),
       * a*b is exact +-0.0 (no underflow) and hardware FMA3 produces the exact RNE sign bit. */
      EMIT(e, 0x48, 0xd1, 0xe0); /* shl rax, 1 */
      size_t j_zero = jump(e, 0x84);
      EMIT(e, 0x48, 0xc1, 0xe8, 53, 0x83, 0xe8, 1, 0x3d); imm32(e, 0x7feu);
      add_fp_slow(insn, jump(e, 0x83));
      size_t j_ok = jump(e, 0);
      patch_jump(e, j_zero, e->used);
      emit_mov_rm_rbp(e, RCX, s3_off - 128, true);
      EMIT(e, 0x48, 0xd1, 0xe1);
      add_fp_slow(insn, jump(e, 0x85)); /* c != +-0.0 -> SoftFloat */
      emit_mov_rm_rbp(e, RCX, s1_off - 128, true);
      EMIT(e, 0x48, 0xd1, 0xe1);
      size_t j_ok2 = jump(e, 0x84);
      emit_mov_rm_rbp(e, RCX, s2_off - 128, true);
      EMIT(e, 0x48, 0xd1, 0xe1);
      add_fp_slow(insn, jump(e, 0x85)); /* a != 0 && b != 0 -> potential underflow -> SoftFloat */
      patch_jump(e, j_ok, e->used);
      patch_jump(e, j_ok2, e->used);
    } else {
      EMIT(e, 0x48, 0xc1, 0xe8, 52, 0x25); imm32(e, 0x7ffu);
      EMIT(e, 0x83, 0xe8, 1, 0x3d); imm32(e, 0x7feu);
      add_fp_slow(insn, jump(e, 0x83));
    }
    EMIT(e, 0xc5, 0xf9, 0xd6, 0x85); imm32(e, (uint32_t)(d_off - 128)); /* vmovq [rbp+d-128], xmm0 */
  } else {
    EMIT(e, 0xc5, 0xf9, 0x6e, 0x85); imm32(e, (uint32_t)(s1_off - 128)); /* vmovd xmm0, [rbp+s1-128] */
    switch (insn->op) {
      case JIT_FADD_S: EMIT(e, 0xc5, 0xfa, 0x58, 0x85); imm32(e, (uint32_t)(s2_off - 128)); break;
      case JIT_FSUB_S: EMIT(e, 0xc5, 0xfa, 0x5c, 0x85); imm32(e, (uint32_t)(s2_off - 128)); break;
      case JIT_FMUL_S: EMIT(e, 0xc5, 0xfa, 0x59, 0x85); imm32(e, (uint32_t)(s2_off - 128)); break;
      case JIT_FDIV_S: EMIT(e, 0xc5, 0xfa, 0x5e, 0x85); imm32(e, (uint32_t)(s2_off - 128)); break;
      case JIT_FSQRT_S: EMIT(e, 0xc5, 0xfa, 0x51, 0xc0); break;
      case JIT_FMADD_S: case JIT_FMSUB_S: case JIT_FNMSUB_S: case JIT_FNMADD_S: {
        EMIT(e, 0xc5, 0xf9, 0x6e, 0x8d); imm32(e, (uint32_t)(s2_off - 128)); /* vmovd xmm1, [rbp+s2-128] */
        uint8_t fop = insn->op == JIT_FMADD_S ? 0xa9 : insn->op == JIT_FMSUB_S ? 0xab :
                      insn->op == JIT_FNMSUB_S ? 0xad : 0xaf;
        EMIT(e, 0xc4, 0xe2, 0x71, fop, 0x85); imm32(e, (uint32_t)(s3_off - 128));
        break;
      }
      default: e->failed = true; return;
    }
    EMIT(e, 0xc5, 0xf9, 0x7e, 0xc0); /* vmovd eax, xmm0 */
    if (insn->op == JIT_FADD_S || insn->op == JIT_FSUB_S) {
      EMIT(e, 0xd1, 0xe0); /* shl eax, 1 */
      size_t j_zero_ok = jump(e, 0x84);
      EMIT(e, 0xc1, 0xe8, 24, 0x83, 0xe8, 1, 0x3d); imm32(e, 0xfeu);
      add_fp_slow(insn, jump(e, 0x83));
      patch_jump(e, j_zero_ok, e->used);
    } else if (insn->op == JIT_FMUL_S) {
      EMIT(e, 0xd1, 0xe0); /* shl eax, 1 */
      size_t j_zero = jump(e, 0x84);
      EMIT(e, 0xc1, 0xe8, 24, 0x83, 0xe8, 1, 0x3d); imm32(e, 0xfeu);
      add_fp_slow(insn, jump(e, 0x83));
      size_t j_ok = jump(e, 0);
      patch_jump(e, j_zero, e->used);
      emit_mov_rm_rbp(e, RCX, s1_off - 128, false);
      EMIT(e, 0xd1, 0xe1);
      size_t j_ok2 = jump(e, 0x84);
      emit_mov_rm_rbp(e, RCX, s2_off - 128, false);
      EMIT(e, 0xd1, 0xe1);
      add_fp_slow(insn, jump(e, 0x85));
      patch_jump(e, j_ok, e->used);
      patch_jump(e, j_ok2, e->used);
    } else if (insn->op >= JIT_FMADD_S && insn->op <= JIT_FNMADD_S) {
      EMIT(e, 0xd1, 0xe0); /* shl eax, 1 */
      size_t j_zero = jump(e, 0x84);
      EMIT(e, 0xc1, 0xe8, 24, 0x83, 0xe8, 1, 0x3d); imm32(e, 0xfeu);
      add_fp_slow(insn, jump(e, 0x83));
      size_t j_ok = jump(e, 0);
      patch_jump(e, j_zero, e->used);
      emit_mov_rm_rbp(e, RCX, s3_off - 128, false);
      EMIT(e, 0xd1, 0xe1);
      add_fp_slow(insn, jump(e, 0x85));
      emit_mov_rm_rbp(e, RCX, s1_off - 128, false);
      EMIT(e, 0xd1, 0xe1);
      size_t j_ok2 = jump(e, 0x84);
      emit_mov_rm_rbp(e, RCX, s2_off - 128, false);
      EMIT(e, 0xd1, 0xe1);
      add_fp_slow(insn, jump(e, 0x85));
      patch_jump(e, j_ok, e->used);
      patch_jump(e, j_ok2, e->used);
    } else {
      EMIT(e, 0xc1, 0xe8, 23, 0x25); imm32(e, 0xffu);
      EMIT(e, 0x83, 0xe8, 1, 0x3d); imm32(e, 0xfeu);
      add_fp_slow(insn, jump(e, 0x83));
    }
    EMIT(e, 0xc5, 0xf9, 0x7e, 0x85); imm32(e, (uint32_t)(d_off - 128)); /* vmovd [rbp+d-128], xmm0 */
    EMIT(e, 0xc7, 0x85); imm32(e, (uint32_t)(d_off - 124)); imm32(e, UINT32_MAX);
  }
  emit_fp_set_dirty(e, fp_dirty_done);
}

static void emit_fp_fallback(emitter_t *e, const jit_instr_t *insn, Decode *s, unsigned index) {
  if (insn->fp_slow_cnt == 0) return;
  for (uint8_t k = 0; k < insn->fp_slow_cnt; ++k) {
    patch_jump(e, insn->fp_slow[k], e->used);
  }
#ifdef CONFIG_QUERY_REF
  emit_flush_pending_query(e, &insn->miss_pq);
#endif
  if (index > 0) emit_alu_ri(e, ALU_SUB, R13, (int32_t)index, false);
  emit_mov_ri(e, RDX, s->pc);
  emit_mov_ri(e, RAX, JIT_EXIT_INTERP);
  EMIT(e, 0xc3);
}
#endif

static void emit_memory(emitter_t *e, jit_instr_t *insn, const Decode *s,
                        bool const_known[32], uint64_t const_val[32],
                        bool *fp_dirty_done
#ifdef CONFIG_QUERY_REF
                        , pending_query_t *pq
#endif
                        ) {
  _Static_assert(sizeof(JitHostTLBEntry) == 16, "native HostTLB stride");
  _Static_assert(offsetof(JitHostTLBEntry, offset) == 0, "native HostTLB offset");
  _Static_assert(offsetof(JitHostTLBEntry, tag) == 8, "native HostTLB tag");
  unsigned len = memory_width(insn->op);
  bool store = is_store(insn->op);
  int s1_off = insn->src1;
  int s1_reg = s1_off >= 0 ? pinned_reg(s1_off) : NO_REG;
  bool s1_const = !insn->masked && ((s1_off == -2) || (s1_off > 0 && const_known[s1_off / 8]));

#ifdef CONFIG_QUERY_REF
  /* Snapshot pending query before this memory op for its cold miss stub. */
  insn->miss_pq = *pq;
#endif

  /* Compute effective address in RSI and perform HostTLB check using R12 (hostrtlb).
   * Setting low (len - 1) bits in tag_mask checks both page-tag match and natural
   * alignment in one compare; misaligned, cross-page, or TLB-miss accesses jump to tlb_miss. */
  uint32_t tag_mask = (~(uint32_t)PAGE_MASK) | (len - 1u);
  if (s1_const) {
    uint64_t base_v = s1_off == -2 ? 0 : const_val[s1_off / 8];
    uint64_t addr = base_v + insn->imm;
    uint64_t tag = addr & (uint64_t)(int64_t)(int32_t)tag_mask;
    uint32_t slot_off = (uint32_t)(((addr >> (PAGE_SHIFT - 4)) & JIT_HOSTTLB_SLOT_MASK) +
                                   (store ? JIT_HOSTTLB_WRITE_DELTA : 0));
    emit_mov_ri(e, RSI, addr);
    emit_mov_ri(e, RDX, tag);
    /* cmp [r12 + slot_off + 8], rdx */
    EMIT(e, 0x49, 0x39, 0x94, 0x24); imm32(e, slot_off + 8u);
    insn->tlb_miss = jump(e, 0x85);
    /* mov rdx, [r12 + slot_off] */
    EMIT(e, 0x49, 0x8b, 0x94, 0x24); imm32(e, slot_off);
  } else {
    if (s1_off == -2) {
      emit_mov_ri(e, RSI, insn->imm);
    } else if (s1_reg != NO_REG && (uint64_t)(int64_t)(int32_t)insn->imm == insn->imm) {
      emit_lea_disp(e, RSI, s1_reg, (int32_t)insn->imm, true);
    } else {
      load_guest_to_reg(e, RSI, s1_off);
      if (insn->imm != 0) {
        if ((uint64_t)(int64_t)(int32_t)insn->imm == insn->imm) {
          emit_alu_ri(e, ALU_ADD, RSI, (int32_t)insn->imm, true);
        } else {
          emit_mov_ri(e, RAX, insn->imm);
          emit_alu_rr(e, ALU_ADD, RSI, RAX, true);
        }
      }
    }
    if (insn->masked) {
#ifdef CONFIG_PERF_OPT_SHARE
      if (store || is_fp_load(insn->op)) emit_mov_rr(e, R11, RSI, true);
#ifdef CONFIG_QUERY_REF
      if (is_unsigned_load(insn->op) && insn->src1 != insn->dest) emit_mov_rr(e, R11, RSI, true);
#endif
#endif
      EMIT(e, 0x0f, 0xb6, 0x4f, (uint8_t)offsetof(JitMemoryContext, mask_shift));
      EMIT(e, 0x48, 0xd3, 0xe6, 0x48, 0xd3, 0xfe); /* shl rsi, cl; sar rsi, cl */
    }
    /* rdx = rsi & tag_mask; r10 = (rsi >> 8) & SLOT_MASK */
    emit_mov_rr(e, RDX, RSI, true);
    emit_alu_ri(e, ALU_AND, RDX, (int32_t)tag_mask, true);
    emit_mov_rr(e, R10, RSI, true);
    emit_shift_ri(e, 5, R10, 8, true); /* shr r10, 8 */
    emit_alu_ri(e, ALU_AND, R10, (int32_t)JIT_HOSTTLB_SLOT_MASK, false); /* and r10d, mask */
    if (store) {
      /* cmp [r12 + r10 + WRITE_DELTA + 8], rdx */
      EMIT(e, 0x4b, 0x39, 0x94, 0x14); imm32(e, (uint32_t)(JIT_HOSTTLB_WRITE_DELTA + 8));
      insn->tlb_miss = jump(e, 0x85);
      /* mov rdx, [r12 + r10 + WRITE_DELTA] */
      EMIT(e, 0x4b, 0x8b, 0x94, 0x14); imm32(e, (uint32_t)JIT_HOSTTLB_WRITE_DELTA);
    } else {
      /* cmp [r12 + r10 + 8], rdx */
      EMIT(e, 0x4b, 0x39, 0x54, 0x14, 0x08);
      insn->tlb_miss = jump(e, 0x85);
      /* mov rdx, [r12 + r10] */
      EMIT(e, 0x4b, 0x8b, 0x14, 0x14);
    }
  }

  /* Execute store / FP load / GPR load */
  if (store) {
    int val_reg = NO_REG;
#ifndef CONFIG_FPU_NONE
    if (is_fp_store(insn->op)) {
      emit_mov_rm_rbp(e, RAX, insn->dest - 128, true);
      val_reg = RAX;
    } else
#endif
    {
      int p = insn->dest >= 0 ? pinned_reg(insn->dest) : NO_REG;
      if (p != NO_REG) {
        val_reg = p;
      } else {
        load_guest_to_reg(e, RAX, insn->dest);
        val_reg = RAX;
      }
    }
#if defined(CONFIG_PERF_OPT_SHARE) && (defined(CONFIG_STORE_LOG) || defined(CONFIG_STORE_LOG_HASH))
    _Static_assert(offsetof(JitMemoryContext, store_hash_end) < 128, "store_hash disp8");
    if (insn->masked) {
      emit_mov_rr(e, RAX, val_reg, true);
      emit_mov_ri(e, RCX, len);
      emit_mov_ri(e, R10, (uintptr_t)&jit_store_ram_slow_trampoline);
      EMIT(e, 0x41, 0xff, 0xd2); /* call r10 */
    } else {
      /* Inline FastREF store_log_hash append: write 17B record (paddr:8, data:8, mask:1)
       * directly into the ring when space permits, else call jit_store_ram_slow_trampoline. */
      EMIT(e, 0x48, 0x8b, 0x4f, (uint8_t)offsetof(JitMemoryContext, store_hash_ptr));
      EMIT(e, 0x48, 0x3b, 0x4f, (uint8_t)offsetof(JitMemoryContext, store_hash_end));
      insn->hash_slow = jump(e, 0x83); /* jae hash_slow */
      emit_store_value_sib_reg(e, len, val_reg);
      EMIT(e, 0x48, 0x01, 0xf2); /* add rdx, rsi */
      EMIT(e, 0x48, 0x03, 0x57, (uint8_t)offsetof(JitMemoryContext, pmem_guest_bias));
      if (len == 8) {
        EMIT(e, 0x48, 0x89, 0x11); /* mov [rcx], rdx */
        emit_rex(e, true, val_reg, 0, RCX);
        EMIT(e, 0x89, (uint8_t)(0x41 | ((val_reg & 7) << 3)), 0x08); /* mov [rcx+8], val_reg */
        EMIT(e, 0xc6, 0x41, 0x10, 0xff); /* mov byte [rcx+16], 0xff */
        EMIT(e, 0x48, 0x83, 0xc1, 0x11); /* add rcx, 17 */
        EMIT(e, 0x48, 0x89, 0x4f, (uint8_t)offsetof(JitMemoryContext, store_hash_ptr));
      } else {
        emit_mov_rr(e, RAX, val_reg, true);
        emit_mov_rr(e, R10, RCX, true); /* r10 = store_hash_ptr */
        EMIT(e, 0x89, 0xd1, 0x83, 0xe1, 0x07); /* ecx = edx & 7 */
        emit_mov_ri(e, R11, (1u << len) - 1u);
        EMIT(e, 0x41, 0xd3, 0xe3); /* shl r11d, cl */
        EMIT(e, 0xc1, 0xe1, 0x03); /* shl ecx, 3 */
        if (len == 1) EMIT(e, 0x0f, 0xb6, 0xc0);
        else if (len == 2) EMIT(e, 0x0f, 0xb7, 0xc0);
        else EMIT(e, 0x89, 0xc0);
        EMIT(e, 0x48, 0xd3, 0xe0); /* shl rax, cl */
        EMIT(e, 0x48, 0x83, 0xe2, 0xf8); /* and rdx, -8 */
        EMIT(e, 0x49, 0x89, 0x12);       /* mov [r10], rdx */
        EMIT(e, 0x49, 0x89, 0x42, 0x08); /* mov [r10+8], rax */
        EMIT(e, 0x45, 0x88, 0x5a, 0x10); /* mov [r10+16], r11b */
        EMIT(e, 0x49, 0x83, 0xc2, 0x11); /* add r10, 17 */
        EMIT(e, 0x4c, 0x89, 0x57, (uint8_t)offsetof(JitMemoryContext, store_hash_ptr));
      }
      insn->hash_done = e->used;
    }
#else
    emit_store_value_sib_reg(e, len, val_reg);
#endif
#ifdef CONFIG_QUERY_REF
    if (insn->masked) {
      pq->valid = false;
      emit_query_const_pc_vaddr_reg(e, s->pc, R11, false);
    } else {
      *pq = (pending_query_t) { .valid = true, .is_load = false,
          .base_off = insn->src1, .imm = insn->imm, .pc = s->pc };
    }
#else
    (void)s;
#endif
    insn->resume = e->used;
    return;
  }

#ifndef CONFIG_FPU_NONE
  if (is_fp_load(insn->op)) {
    if (insn->op == JIT_FLD) {
      EMIT(e, 0x48, 0x8b, 0x04, 0x32); /* mov rax, [rdx + rsi] */
      emit_mov_mr_rbp(e, insn->dest - 128, RAX, true);
    } else {
      EMIT(e, 0x8b, 0x04, 0x32); /* mov eax, [rdx + rsi] */
      emit_mov_mr_rbp(e, insn->dest - 128, RAX, false);
      EMIT(e, 0xc7, 0x85); imm32(e, (uint32_t)(insn->dest - 128 + 4)); imm32(e, UINT32_MAX);
    }
    emit_fp_set_dirty(e, fp_dirty_done);
#ifdef CONFIG_QUERY_REF
    if (insn->masked) {
      pq->valid = false;
      emit_query_const_pc_vaddr_reg(e, s->pc, R11, true);
    } else {
      *pq = (pending_query_t) { .valid = true, .is_load = true,
          .base_off = insn->src1, .imm = insn->imm, .pc = s->pc };
    }
#endif
    insn->resume = e->used;
    return;
  }
#else
  (void)fp_dirty_done;
#endif

  /* GPR load */
  if (insn->dest > 0) const_known[insn->dest / 8] = false;
  int d_reg = pinned_reg(insn->dest);
  if (d_reg != NO_REG) {
    emit_load_value_sib_reg(e, insn->op, d_reg);
  } else {
    emit_load_value_sib_reg(e, insn->op, RAX);
    emit_mov_mr_rbp(e, insn->dest - 128, RAX, true);
  }
#ifdef CONFIG_QUERY_REF
  if (is_unsigned_load(insn->op)) {
    if (insn->src1 == insn->dest) {
      pq->valid = false;
      int loaded = d_reg != NO_REG ? d_reg : RAX;
      if ((uint64_t)(int64_t)(int32_t)insn->imm == insn->imm) {
        emit_lea_disp(e, R11, loaded, (int32_t)insn->imm, true);
      } else {
        emit_mov_rr(e, R11, loaded, true);
        emit_mov_ri(e, RCX, insn->imm);
        emit_alu_rr(e, ALU_ADD, R11, RCX, true);
      }
      emit_query_const_pc_vaddr_reg(e, s->pc, R11, true);
    } else if (insn->masked) {
      pq->valid = false;
      emit_query_const_pc_vaddr_reg(e, s->pc, R11, true);
    } else {
      *pq = (pending_query_t) { .valid = true, .is_load = true,
          .base_off = insn->src1, .imm = insn->imm, .pc = s->pc };
    }
  }
#endif
  insn->resume = e->used;
}

static void emit_sub_r13d(emitter_t *e, unsigned count) {
  emit_alu_ri(e, ALU_SUB, R13, (int32_t)count, false);
}

static void emit_branch_cmp(emitter_t *e, const jit_instr_t *insn) {
  int off1 = insn->src1, off2 = insn->src2;
  int r1 = off1 >= 0 ? pinned_reg(off1) : NO_REG;
  int r2 = off2 >= 0 ? pinned_reg(off2) : NO_REG;
  if (off2 == -2) {
    if (r1 != NO_REG) emit_test_rr(e, r1, r1, true);
    else if (off1 == -2) { emit_mov_ri(e, RAX, 0); emit_test_rr(e, RAX, RAX, true); }
    else emit_alu_mi_rbp(e, ALU_CMP, off1 - 128, 0, true);
  } else if (r1 != NO_REG && r2 != NO_REG) {
    emit_alu_rr(e, ALU_CMP, r1, r2, true);
  } else if (r1 != NO_REG) {
    emit_alu_rm_rbp(e, ALU_CMP, r1, off2 - 128, true);
  } else {
    load_guest_to_reg(e, RAX, off1);
    if (r2 != NO_REG) emit_alu_rr(e, ALU_CMP, RAX, r2, true);
    else emit_alu_rm_rbp(e, ALU_CMP, RAX, off2 - 128, true);
  }
}

static uint8_t branch_jcc(enum jit_op op) {
  static const uint8_t jccs[] = { 0x84, 0x85, 0x8c, 0x8d, 0x82, 0x83 };
  return jccs[op - JIT_BEQ];
}

typedef struct {
  size_t patch_off;
  JitPatchEdge *edge;
  vaddr_t target_pc;
  bool needed;
} pending_edge_t;

static JitPatchEdge *alloc_edge(size_t *meta_cursor, bool masked) {
  size_t need = sizeof(JitPatchEdge) + (wx_strict ? sizeof(void *) : 0);
  if (need > *meta_cursor) return NULL;
  *meta_cursor = (*meta_cursor - need) & ~(size_t)7;
  JitPatchEdge *edge = (JitPatchEdge *)(code_arena + *meta_cursor);
  edge->patch_loc = NULL;
  edge->masked = masked;
  return edge;
}

static JitMemDesc *alloc_mem_desc(size_t *meta_cursor, const Decode *s) {
  size_t need = sizeof(JitMemDesc);
  if (need > *meta_cursor) return NULL;
  *meta_cursor = (*meta_cursor - need) & ~(size_t)7;
  JitMemDesc *desc = (JitMemDesc *)(code_arena + *meta_cursor);
  desc->pc = s->pc;
  desc->snpc = s->snpc;
  desc->src1_preg = s->src1.preg;
  desc->dest_preg = s->dest.preg;
  desc->imm = s->src2.imm;
  desc->raw_instr = (uint32_t)s->isa.instr.val;
  return desc;
}

static void emit_store_last_pc(emitter_t *e, vaddr_t pc) {
  emit_mov_ri(e, RAX, pc);
  EMIT(e, 0x48, 0x89, 0x87); /* mov [rdi + disp32], rax */
  imm32(e, (uint32_t)offsetof(JitMemoryContext, last_pc));
}

static void emit_edge_jump(emitter_t *e, uint8_t cond, Decode *self_head, size_t self_chain_off,
                           Decode *tail, bool taken, bool run_masked,
                           uint64_t ctx_space, uint32_t ctx_flags,
                           size_t *meta_cursor, pending_edge_t *pe) {
  vaddr_t target_pc = taken ? tail->jnpc : tail->snpc;
  pe->needed = false;
  if (self_head != NULL && target_pc == self_head->pc) {
    patch_jump(e, jump(e, cond), self_chain_off);
    return;
  }
  const JitBlock *target = jit_blk_find(target_pc, ctx_space, ctx_flags);
  if (target != NULL && target->chain_entry != NULL &&
      (!(target->span_flags & JIT_MEMORY_RUN) ||
       ((target->span_flags & JIT_MEM_MASKED) != 0) == run_masked)) {
    emit_jump_abs_arena(e, cond, target->chain_entry);
    return;
  }
  JitPatchEdge *edge = alloc_edge(meta_cursor, run_masked);
  if (edge == NULL) { e->failed = true; return; }
  pe->edge = edge;
  pe->target_pc = target_pc;
  pe->needed = true;
  if (!wx_strict) {
    pe->patch_off = jump(e, cond);
    edge->patch_loc = e->base + pe->patch_off;
  } else {
    void **slot = (void **)(edge + 1);
    edge->patch_loc = (uint8_t *)slot;
    size_t skip = 0;
    if (cond) skip = jump(e, cond ^ 1u);
    /* jmp qword ptr [rip + disp32(slot)] */
    EMIT(e, 0xff, 0x25);
    int64_t dist = (uint8_t *)slot - (e->base + e->used + 4);
    if (dist < INT32_MIN || dist > INT32_MAX) { e->failed = true; return; }
    imm32(e, (uint32_t)(int32_t)dist);
    if (cond) patch_jump(e, skip, e->used);
    pe->patch_off = 0;
  }
}

static void emit_edge_stub(emitter_t *e, const pending_edge_t *pe) {
  if (!pe->needed) return;
  if (!wx_strict) {
    patch_jump(e, pe->patch_off, e->used);
  } else {
    *(void **)pe->edge->patch_loc = e->base + e->used;
  }
  emit_mov_ri(e, RDX, pe->target_pc);
  emit_mov_ri(e, RAX, (uintptr_t)pe->edge | JIT_EXIT_PATCH);
  EMIT(e, 0xc3);
}

static void emit_load_resume(emitter_t *e, jit_instr_t *insn, const Decode *s, unsigned index,
                             size_t *meta_cursor) {
  JitMemDesc *desc = alloc_mem_desc(meta_cursor, s);
  if (desc == NULL) { e->failed = true; return; }
  patch_jump(e, insn->tlb_miss, e->used);
#ifdef CONFIG_QUERY_REF
  emit_flush_pending_query(e, &insn->miss_pq);
#endif
  unsigned len_flags = memory_width(insn->op) |
      ((insn->op >= JIT_LB && insn->op <= JIT_LD) ? JIT_SLOW_SIGNED : 0) |
      (is_fp_load(insn->op) ? JIT_SLOW_FP : 0);
  /* rsi already holds effective_addr! Set rax=desc, edx=r13d-index, ecx=len_flags. */
  emit_mov_ri(e, RAX, (uintptr_t)desc);
  emit_lea_disp(e, RDX, R13, -(int32_t)index, false);
  emit_mov_ri(e, RCX, len_flags);
  emit_mov_ri(e, R10, (uintptr_t)&jit_slow_load_trampoline);
  EMIT(e, 0x41, 0xff, 0xd2); /* call r10 */
  EMIT(e, 0x83, 0xf8, JIT_LOAD_RESUME);
  patch_jump(e, jump(e, 0x84), insn->resume);
  EMIT(e, 0x83, 0xf8, JIT_LOAD_STOP);
  size_t untouched = jump(e, 0x85);
  /* JIT_LOAD_STOP: retire index+1 instructions and return next_pc = desc->snpc. */
  emit_sub_r13d(e, index + 1);
  emit_store_last_pc(e, desc->pc);
  emit_mov_ri(e, RDX, desc->snpc);
  emit_mov_ri(e, RAX, JIT_EXIT_NORMAL);
  EMIT(e, 0xc3);
  patch_jump(e, untouched, e->used);
  /* JIT_LOAD_UNTOUCHED: retire index instructions and exit to interpreter at desc->pc. */
  if (index > 0) emit_alu_ri(e, ALU_SUB, R13, (int32_t)index, false);
  emit_mov_ri(e, RDX, desc->pc);
  emit_mov_ri(e, RAX, JIT_EXIT_INTERP);
  EMIT(e, 0xc3);
}

static void emit_store_resume(emitter_t *e, jit_instr_t *insn, const Decode *s, unsigned index,
                              size_t *meta_cursor) {
  JitMemDesc *desc = alloc_mem_desc(meta_cursor, s);
  if (desc == NULL) { e->failed = true; return; }
  patch_jump(e, insn->tlb_miss, e->used);
#ifdef CONFIG_QUERY_REF
  emit_flush_pending_query(e, &insn->miss_pq);
#endif
  /* Load store value into RAX. */
#ifndef CONFIG_FPU_NONE
  if (is_fp_store(insn->op)) {
    emit_mov_rm_rbp(e, RAX, insn->dest - 128, true);
  } else
#endif
  {
    load_guest_to_reg(e, RAX, insn->dest);
  }
  emit_mov_ri(e, R10, (uintptr_t)desc);
  emit_lea_disp(e, RDX, R13, -(int32_t)index, false);
  emit_mov_ri(e, RCX, memory_width(insn->op));
  emit_mov_ri(e, R11, (uintptr_t)&jit_slow_store_trampoline);
  EMIT(e, 0x41, 0xff, 0xd3); /* call r11 */
  EMIT(e, 0x83, 0xf8, JIT_LOAD_RESUME);
  patch_jump(e, jump(e, 0x84), insn->resume);
  EMIT(e, 0x83, 0xf8, JIT_LOAD_STOP);
  size_t untouched = jump(e, 0x85);
  emit_sub_r13d(e, index + 1);
  emit_store_last_pc(e, desc->pc);
  emit_mov_ri(e, RDX, desc->snpc);
  emit_mov_ri(e, RAX, JIT_EXIT_NORMAL);
  EMIT(e, 0xc3);
  patch_jump(e, untouched, e->used);
  if (index > 0) emit_alu_ri(e, ALU_SUB, R13, (int32_t)index, false);
  emit_mov_ri(e, RDX, desc->pc);
  emit_mov_ri(e, RAX, JIT_EXIT_INTERP);
  EMIT(e, 0xc3);
}

#ifdef CONFIG_PERF_OPT_SHARE
static void emit_store_hash_slow_stub(emitter_t *e, jit_instr_t *insn) {
  if (!insn->hash_slow) return;
  patch_jump(e, insn->hash_slow, e->used);
  /* On entry: rdi=context, rdx=entry.offset, rsi=effective_addr. Load data into rax. */
#ifndef CONFIG_FPU_NONE
  if (is_fp_store(insn->op)) {
    emit_mov_rm_rbp(e, RAX, insn->dest - 128, true);
  } else
#endif
  {
    load_guest_to_reg(e, RAX, insn->dest);
  }
  emit_mov_ri(e, RCX, memory_width(insn->op));
  emit_mov_ri(e, R10, (uintptr_t)&jit_store_ram_slow_trampoline);
  EMIT(e, 0x41, 0xff, 0xd2); /* call r10 */
  patch_jump(e, jump(e, 0), insn->hash_done);
}
#endif

/* ==================== Lifecycle & Compiler ==================== */

void jit_x64_init(void) {
  if (initialized) return;
  initialized = true;
  long size = sysconf(_SC_PAGESIZE);
  if (size <= 0) return;
  page_size = (size_t)size;
  code_arena = mmap(NULL, JIT_ARENA_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (code_arena != MAP_FAILED) {
    wx_strict = false;
  } else {
    code_arena = mmap(NULL, JIT_ARENA_SIZE, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code_arena == MAP_FAILED) {
      code_arena = NULL;
      return;
    }
    wx_strict = true;
  }
  __builtin_cpu_init();
  if (__builtin_cpu_supports("avx") && __builtin_cpu_supports("fma")) {
    uint32_t mxcsr = 0;
    __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
    host_fp_usable = ((mxcsr & 0xffc0u) == 0x1f80u);
  } else {
    host_fp_usable = false;
  }
  usable = true;
  const char *setting = getenv("NEMU_JIT");
  jit_is_enabled = setting == NULL || strcmp(setting, "0") != 0;
}

void jit_set_enabled(bool enabled) {
  jit_init();
  jit_is_enabled = usable && enabled;
}

void jit_x64_flush(void) {
  if (!initialized) return;
  jit_ib_valid[0] = jit_ib_valid[1] = false;
  jit_blk_count = 0;
  if (++jit_blk_gen == 0) {
    memset(jit_blk_table, 0, sizeof(jit_blk_table));
    jit_blk_gen = 1;
  }
  if (!usable) return;
  if (wx_strict && code_used > 0) {
    size_t rx_end = (code_used + page_size - 1) / page_size * page_size;
    if (mprotect(code_arena, rx_end, PROT_READ | PROT_WRITE) != 0) {
      protection_failure("flush-reset", code_arena, rx_end);
      return;
    }
  }
  code_used = 0;
  metadata_start = JIT_ARENA_SIZE;
  cache_full = false;
}

/* Compile the leading supported prefix of [first .. first+count) into a native block:
 *   1) External entry (endbr64) -> jumps into body (budget already checked by caller)
 *   2) Fast chained entry (no endbr64) -> checks r13d >= run_len, else JIT_EXIT_SHORT
 *   3) Linear body with intra-block constant folding, pinned GPRs, and lazy query DSE
 *   4) Cold stubs for short-budget exit, edge patching, ibcache miss, TLB miss, and FP fallback.
 * Returns false only when the arena or block table is full (caller flushes and retries). */
bool jit_x64_compile_block(Decode *first, const int *exec_ids, size_t count,
                           uint64_t cur_ctx_space, uint32_t cur_ctx_flags,
                           const JitBlock **out_blk) {
  *out_blk = NULL;
  if (!jit_is_enabled || !usable || count == 0 || count > JIT_MAX_BLOCK_INSTRS || cache_full) return true;
  if (unlikely(jit_blk_count >= JIT_BLK_LIMIT)) return false;

  jit_instr_t *instructions = scratch;
  memset(instructions, 0, count * sizeof(*instructions));
  bool masked = jit_tlb_current_mask_shift() != 0;

  /* Describe the leading contiguous supported run [0 .. run_end]. */
  size_t run_end = 0;
  bool any_supported = false;
  for (size_t i = 0; i < count; i++) {
    if (describe(first + i, exec_ids[i], cur_ctx_flags, instructions + i)) {
      if (is_memory(instructions[i].op)) instructions[i].masked = masked;
      any_supported = true;
      run_end = i;
    } else if (i == count - 1 && first[i].type != INSTR_TYPE_N &&
               describe_control(first + i, exec_ids[i], instructions + i)) {
      any_supported = true;
      run_end = i;
      break;
    } else {
      break;
    }
  }

  if (!any_supported) {
    *out_blk = jit_blk_insert(first->pc, cur_ctx_space, cur_ctx_flags, JIT_NEGATIVE, NULL, NULL);
    return true;
  }

  size_t run_len = run_end + 1;
  bool ends_ctrl = is_control(instructions[run_end].op);
  bool run_mem = false;
  bool run_masked = false;
  for (size_t i = 0; i <= run_end; i++) {
    if (is_memory(instructions[i].op)) {
      run_mem = true;
      run_masked |= instructions[i].masked;
    }
  }

  if (run_len == 1 && !ends_ctrl && !run_mem) {
    *out_blk = jit_blk_insert(first->pc, cur_ctx_space, cur_ctx_flags, JIT_NEGATIVE, NULL, NULL);
    return true;
  }

  size_t capacity = run_len * JIT_BYTES_PER_INSTR + 256;
  size_t code_start = code_used;
  size_t write_start = code_start / page_size * page_size;
  size_t write_end = (code_start + capacity + page_size - 1) / page_size * page_size;
  size_t meta_cursor = metadata_start;
  size_t meta_reserve = run_len * sizeof(JitMemDesc) + 256;
  if (write_end + meta_reserve > meta_cursor) {
    if (code_used > 0 || jit_blk_count > 0) return false;
    cache_full = true;
    return true;
  }
  if (wx_strict && mprotect(code_arena + write_start, write_end - write_start,
                            PROT_READ | PROT_WRITE) != 0) {
    protection_failure("compile-write", code_arena + write_start, write_end - write_start);
    return true;
  }

  emitter_t e = { .base = code_arena + code_start, .size = capacity };

  /* 1. External entry point (with endbr64 for jit_run_chain). */
  instructions[0].entry = e.used;
  EMIT(&e, 0xf3, 0x0f, 0x1e, 0xfa); /* endbr64 */
  instructions[0].entry_jump = jump(&e, 0);

  /* 2. Fast chained head entry (no endbr64). */
  size_t run_chain_off = e.used;
  void *head_chain_entry = e.base + run_chain_off;
  emit_alu_ri(&e, ALU_CMP, R13, (int32_t)run_len, false); /* cmp r13d, run_len */
  size_t short_exit_jump = jump(&e, 0x82); /* jb short_exit (unsigned) */

  /* 3. Run body: emit instructions with constant tracking & lazy query DSE. */
  patch_jump(&e, instructions[0].entry_jump, e.used);
  bool const_known[32] = {};
  uint64_t const_val[32] = {};
  bool fp_dirty_done = false;
  uint8_t fp_checked_mask = 0;
#ifdef CONFIG_QUERY_REF
  pending_query_t pq = { .valid = false };
#endif
  pending_edge_t edge_taken = {}, edge_ntaken = {};
  size_t ib_miss_jump = 0;

  for (size_t i = 0; i <= run_end; i++) {
    jit_instr_t *insn = instructions + i;
    if (is_control(insn->op)) {
#ifdef CONFIG_QUERY_REF
      if (pq.valid) { emit_flush_pending_query(&e, &pq); pq.valid = false; }
#endif
      Decode *tail = first + i;
      if (insn->op == JIT_JAL) {
        if (insn->dest >= 0) store_imm_to_guest(&e, insn->dest, insn->imm);
        emit_sub_r13d(&e, (unsigned)run_len);
        emit_edge_jump(&e, 0, first, run_chain_off, tail, true,
                       run_mem && run_masked, cur_ctx_space, cur_ctx_flags,
                       &meta_cursor, &edge_taken);
      } else if (is_branch(insn->op)) {
        emit_sub_r13d(&e, (unsigned)run_len);
        emit_branch_cmp(&e, insn);
        emit_edge_jump(&e, branch_jcc(insn->op), first, run_chain_off, tail, true,
                       run_mem && run_masked, cur_ctx_space, cur_ctx_flags,
                       &meta_cursor, &edge_taken);
        emit_edge_jump(&e, 0, first, run_chain_off, tail, false,
                       run_mem && run_masked, cur_ctx_space, cur_ctx_flags,
                       &meta_cursor, &edge_ntaken);
      } else if (is_indirect(insn->op)) {
        int s1_reg = insn->src1 >= 0 ? pinned_reg(insn->src1) : NO_REG;
        if (s1_reg != NO_REG && (uint64_t)(int64_t)(int32_t)insn->imm == insn->imm) {
          emit_lea_disp(&e, RAX, s1_reg, (int32_t)insn->imm, true);
        } else {
          load_guest_to_reg(&e, RAX, insn->src1);
          if (insn->imm != 0) emit_alu_ri(&e, ALU_ADD, RAX, (int32_t)insn->imm, true);
        }
        EMIT(&e, 0x48, 0x83, 0xe0, 0xfe); /* and rax, -2 */
        if (insn->op == JIT_JALR) {
          store_imm_to_guest(&e, insn->dest, tail->snpc);
        }
        emit_mov_rr(&e, RCX, RAX, true);
        emit_shift_ri(&e, 5, RCX, 12, true);
        emit_alu_rr(&e, ALU_XOR, RCX, RAX, true);
        emit_shift_ri(&e, 4, RCX, 3, false);
        emit_alu_ri(&e, ALU_AND, RCX, (int32_t)(JIT_IBCACHE_MASK << 4), false);
        EMIT(&e, 0x4c, 0x8b, 0x57, (uint8_t)offsetof(JitMemoryContext, ibcache));
        EMIT(&e, 0x49, 0x39, 0x04, 0x0a);
        ib_miss_jump = jump(&e, 0x85);
        emit_sub_r13d(&e, (unsigned)run_len);
        EMIT(&e, 0x41, 0xff, 0x64, 0x0a, 0x08);
      }
    } else if (is_memory(insn->op)) {
#ifdef CONFIG_QUERY_REF
      if (pq.valid && is_load(insn->op) && !is_fp_load(insn->op) &&
          !is_unsigned_load(insn->op) && insn->dest == pq.base_off) {
        emit_flush_pending_query(&e, &pq);
        pq.valid = false;
      }
#endif
      emit_memory(&e, insn, first + i, const_known, const_val, &fp_dirty_done
#ifdef CONFIG_QUERY_REF
                  , &pq
#endif
      );
#ifndef CONFIG_FPU_NONE
    } else if (is_fp_op(insn->op)) {
#ifdef CONFIG_QUERY_REF
      if (pq.valid && insn->dest == pq.base_off) {
        emit_flush_pending_query(&e, &pq);
        pq.valid = false;
      }
#endif
      emit_fp_op(&e, insn, const_known, &fp_dirty_done, &fp_checked_mask
#ifdef CONFIG_QUERY_REF
                 , &pq
#endif
      );
#endif
    } else {
#ifdef CONFIG_QUERY_REF
      if (pq.valid && insn->dest == pq.base_off) {
        emit_flush_pending_query(&e, &pq);
        pq.valid = false;
      }
#endif
      emit_pinned_alu(&e, insn, const_known, const_val);
    }
  }
  (void)fp_dirty_done;
  (void)fp_checked_mask;

  /* Non-control run exit: chain directly across page/limit splits, or return NORMAL before unsupported insn. */
  bool chain_fallthrough = !ends_ctrl && (run_end + 1 == count);
  if (!ends_ctrl) {
#ifdef CONFIG_QUERY_REF
    if (pq.valid) { emit_flush_pending_query(&e, &pq); pq.valid = false; }
#endif
    emit_sub_r13d(&e, (unsigned)run_len);
    if (chain_fallthrough) {
      emit_edge_jump(&e, 0, first, run_chain_off, first + run_end, false,
                     run_mem && run_masked, cur_ctx_space, cur_ctx_flags,
                     &meta_cursor, &edge_ntaken);
    } else {
      emit_store_last_pc(&e, (first + run_end)->pc);
      emit_mov_ri(&e, RDX, (first + run_end)->snpc);
      emit_mov_ri(&e, RAX, JIT_EXIT_NORMAL);
      EMIT(&e, 0xc3);
    }
  }

  /* 4. Cold stubs. */
  patch_jump(&e, short_exit_jump, e.used);
  emit_mov_ri(&e, RDX, first->pc);
  emit_mov_ri(&e, RAX, JIT_EXIT_SHORT);
  EMIT(&e, 0xc3);

  if (edge_taken.needed) emit_edge_stub(&e, &edge_taken);
  if (edge_ntaken.needed) emit_edge_stub(&e, &edge_ntaken);
  if (ib_miss_jump) {
    patch_jump(&e, ib_miss_jump, e.used);
    emit_sub_r13d(&e, (unsigned)run_len);
    emit_mov_ri(&e, RDX, (first + run_end)->pc);
    EMIT(&e, 0x48, 0x83, 0xc8, 0x01); /* or rax, JIT_EXIT_INDIRECT (1) */
    EMIT(&e, 0xc3);
  }
  for (size_t i = 0; i <= run_end; i++) {
    jit_instr_t *insn = instructions + i;
#ifndef CONFIG_FPU_NONE
    if (is_fp_op(insn->op)) {
      emit_fp_fallback(&e, insn, first + i, (unsigned)i);
      continue;
    }
#endif
    if (!is_memory(insn->op)) continue;
#ifdef CONFIG_PERF_OPT_SHARE
    emit_store_hash_slow_stub(&e, insn);
#endif
    if (is_load(insn->op)) emit_load_resume(&e, insn, first + i, (unsigned)i, &meta_cursor);
    else emit_store_resume(&e, insn, first + i, (unsigned)i, &meta_cursor);
  }

  if (wx_strict) {
    size_t rx_end = (code_start + e.used + page_size - 1) / page_size * page_size;
    if (rx_end > write_start &&
        mprotect(code_arena + write_start, rx_end - write_start, PROT_READ | PROT_EXEC) != 0) {
      protection_failure("compile-execute", code_arena + write_start, rx_end - write_start);
      return true;
    }
  }

  if (!e.failed && (code_start + e.used + 15) <= meta_cursor) {
    __builtin___clear_cache((char *)e.base, (char *)e.base + e.used);
    metadata_start = meta_cursor;
    uint32_t span_flags = (uint32_t)run_len |
        ((ends_ctrl || chain_fallthrough) ? JIT_CHAIN_EXIT : 0u) |
        (run_mem ? JIT_MEMORY_RUN : 0u) |
        ((run_mem && run_masked) ? JIT_MEM_MASKED : 0u);
    void *entry_ptr = e.base + instructions[0].entry;
    void *chain_ptr = (run_mem && run_masked) ? NULL : head_chain_entry;
    *out_blk = jit_blk_insert(first->pc, cur_ctx_space, cur_ctx_flags,
                              span_flags, entry_ptr, chain_ptr);
    jit_compiled_blocks++;
    code_used = code_start + ((e.used + 15) & ~(size_t)15);
    return true;
  }

  code_used = code_start + (e.failed ? capacity : (e.used + 15) & ~(size_t)15);
  return true;
}

#else

void jit_x64_init(void) {}
void jit_set_enabled(bool enabled) { (void)enabled; jit_is_enabled = false; }
void jit_x64_flush(void) {}
uint32_t jit_x64_gen(void) { return 1; }
const JitBlock *jit_blk_find(vaddr_t pc, uint64_t ctx_space, uint32_t ctx_flags) {
  (void)pc; (void)ctx_space; (void)ctx_flags; return NULL;
}
/* Compile the leading supported prefix of [first .. first+count) into a native block:
 *   1) External entry (endbr64) -> jumps into body (budget already checked by caller)
 *   2) Fast chained entry (no endbr64) -> checks r13d >= run_len, else JIT_EXIT_SHORT
 *   3) Linear body with intra-block constant folding, pinned GPRs, and lazy query DSE
 *   4) Cold stubs for short-budget exit, edge patching, ibcache miss, TLB miss, and FP fallback.
 * Returns false only when the arena or block table is full (caller flushes and retries). */
bool jit_x64_compile_block(Decode *first, const int *exec_ids, size_t count,
                           uint64_t ctx_space, uint32_t ctx_flags, const JitBlock **out_blk) {
  (void)first; (void)exec_ids; (void)count; (void)ctx_space; (void)ctx_flags;
  *out_blk = NULL;
  return true;
}

#endif
#endif
