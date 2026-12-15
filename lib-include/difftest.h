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

#ifndef __DIFFTEST_H__
#define __DIFFTEST_H__

#include <stdint.h>
#include <stdbool.h>

enum { DIFFTEST_TO_DUT, DIFFTEST_TO_REF };

enum {
  DIFFTEST_EXEC_FAST = 0,
  DIFFTEST_EXEC_SLOW = 1,
};

typedef struct {
  uint64_t state_lo, state_hi;
  uint64_t store_lo, store_hi, store_count;
} difftest_state_hash_t;

#ifdef __cplusplus
extern "C" {
#endif

void difftest_set_exec_mode(int mode);
uint64_t difftest_get_instr_count(void);
uint64_t difftest_get_pc(void);
void difftest_skip_one(bool isRVC, bool wen, uint32_t wdest, uint64_t wdata);
void difftest_flush_state(void);
int difftest_state_hash(void *dest);
void difftest_set_store_hash(bool enabled);
void difftest_store_hash_reset(void);
void difftest_set_jit_enabled(bool enabled);
void difftest_jit_get_stats(uint64_t *dest);

#ifdef __cplusplus
}
#endif

#define RV64_FULL_DIFF
#define RV64_UARCH_SYNC

#if defined(__ISA_x86__)
# define DIFFTEST_REG_SIZE (sizeof(uint32_t) * 9) // GPRs + PC
#elif defined(__ISA_mips32__)
# define DIFFTEST_REG_SIZE (sizeof(uint32_t) * 38) // GRPs + status + lo + hi + badvaddr + cause + pc
#elif defined(__ISA_riscv32__)
# define DIFFTEST_REG_SIZE (sizeof(uint32_t) * 33) // GRPs + pc
#elif defined(__ISA_riscv64__)
extern const unsigned DIFFTEST_REG_SIZE;
#else
# error Unsupported ISA
#endif

#ifdef RV64_UARCH_SYNC
struct SyncState {
  uint64_t lrscValid;
  uint64_t lrscAddr;
};
#endif

#endif
