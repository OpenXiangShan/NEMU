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

#ifndef TRACE_EXT_H
#define TRACE_EXT_H

#include <common.h>

#ifdef CONFIG_ENABLE_TRACE_EXT
// Reference event kinds and pending-slot status for difftest_trace_ext.
enum {
  TRACE_EXT_NONE,      // No pending event.
  TRACE_EXT_RETIRE,    // REF retired an instruction.
  TRACE_EXT_EXCEPTION, // REF took a synchronous exception.
  TRACE_EXT_INTERRUPT, // REF took an interrupt.
  TRACE_EXT_SKIP,      // Preserve PC and size when Difftest skips REF execution.
  TRACE_EXT_OVERFLOW   // A new event was dropped because the slot was still occupied.
};

// Keep this layout and the event kind values synchronized with Difftest's
// src/test/csrc/difftest/checkers/trace_ext.h (difftest_trace_ext ABI).
typedef struct {
  uint64_t pc;      // Instruction PC or trap EPC.
  uint64_t next_pc; // Next REF PC, including the handler address for a trap.
  uint64_t cause;   // Trap cause from the selected cause CSR.
  uint64_t tval;    // Trap value from the selected trap-value CSR.
  uint32_t instr;   // Decoded instruction bits for a retirement event.
  uint8_t size;     // Instruction length in bytes for retirement and skip events.
  uint8_t priv;     // Privilege before execution, trap entry, or skip.
  uint8_t taken;    // Actual conditional branch outcome on retirement.
  uint8_t kind;     // One of the TRACE_EXT_* values.
} TraceExtEvent;

// Runtime gate activated by the difftest_trace_ext(NULL, 0) handshake.
extern bool trace_ext_enabled;

// Evaluated conditional branch predicate. The interpreter clears it before
// each instruction and rtl_jrelop() records the outcome for conditional branches.
extern bool trace_ext_branch_taken;

// Return the current E-Trace privilege code, with VU = 5 and VS = 6.
uint8_t trace_ext_priv(void);

// Publish the retired instruction and its next PC with the saved
// pre-execution privilege and evaluated branch outcome.
void trace_ext_retire(uint64_t pc, uint64_t next_pc, uint32_t instr, unsigned size, uint8_t priv);

// Publish an exception or interrupt with its EPC, handler PC, cause and trap
// value from the selected CSRs, and pre-trap privilege.
void trace_ext_trap(uint64_t pc, uint64_t next_pc, uint64_t cause, uint64_t tval,
                   uint8_t priv, bool interrupt);

// Enable event capture and clear the pending slot.
void trace_ext_enable(void);

// Read the pending event and mark the slot empty. A nonzero skip_size gives
// the skipped instruction's byte length and requests a skip event first.
// Return false for an empty read and true for any event, including overflow.
bool trace_ext_read(TraceExtEvent *event, unsigned skip_size);

// With a NULL event pointer, enable capture and return 1. Otherwise return
// 1 for a consumed event or 0 for an empty read.
int difftest_trace_ext(TraceExtEvent *event, unsigned skip_size);
#endif // CONFIG_ENABLE_TRACE_EXT

#endif // TRACE_EXT_H
