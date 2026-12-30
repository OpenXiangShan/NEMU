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

#include <cpu/trace-ext.h>

#ifdef CONFIG_ENABLE_TRACE_EXT
#include <isa.h>

/*
 * RISC-V Efficient Trace (E-Trace) lets a decoder reconstruct the executed PC
 * stream from compressed trace packets and the program binary. The encoder
 * uses retirement addresses and spans, branch outcomes, indirect jump
 * targets, privilege, and trap metadata from the hart. The decoder can infer
 * sequential PCs directly from the binary. See Efficient Trace for RISC-V
 * v2.0, Sections 1 and 4.2.
 *
 * NEMU supplies reference events for single-step Trace Difftest.
 *
 * - Retirement. After decode and before the execution helper, cpu-exec.c
 *   saves privilege and clears the branch predicate. During execution,
 *   rtl_jrelop() records the actual conditional branch outcome. After the
 *   helper returns, the retirement hook records the decoded PC, instruction
 *   bits and byte length (snpc - pc), resulting next PC, saved privilege,
 *   and branch outcome.
 * - Exception or interrupt. raise_intr() saves privilege before trap entry.
 *   After trap routing, it records the supplied EPC and computed handler PC,
 *   the cause and trap value from the selected CSRs, and the trap kind.
 * - Skip. Before Difftest advances the REF, the read callback uses the
 *   current PC and privilege and the DUT commit's instruction size to
 *   record the skipped instruction and its sequential next PC.
 *
 * Difftest drains the pending slot after each REF step or trap. It checks the
 * event kind and that each REF PC matches the previous event's next_pc. It
 * uses REF instruction sizes to reconstruct PCs in DUT encoder ingress
 * blocks and compares those PCs with the REF stream.
 */

// Runtime gate activated by the difftest_trace_ext(NULL, 0) handshake.
bool trace_ext_enabled;

// Evaluated conditional branch predicate. The interpreter clears it before
// each instruction and rtl_jrelop() records the outcome for conditional branches.
bool trace_ext_branch_taken;

// Single pending event. Its kind also marks an empty slot or an overflow.
static TraceExtEvent trace_ext_event;

// Return the current E-Trace privilege code, with VU = 5 and VS = 6.
uint8_t trace_ext_priv(void) {
  return MUXDEF(CONFIG_RVH, cpu.v ? cpu.mode + 5 : cpu.mode, cpu.mode);
}

// Store an event in an empty slot. If a previous event is unread, drop the
// new event and set the pending kind to TRACE_EXT_OVERFLOW.
static void trace_ext_publish(TraceExtEvent event) {
  if (trace_ext_event.kind == TRACE_EXT_NONE) {
    trace_ext_event = event;
  } else {
    trace_ext_event.kind = TRACE_EXT_OVERFLOW;
  }
}

// Publish the retired instruction and its next PC with the saved
// pre-execution privilege and evaluated branch outcome.
void trace_ext_retire(uint64_t pc, uint64_t next_pc, uint32_t instr, unsigned size, uint8_t priv) {
  // ECALL and EBREAK can return from the helper after taking a trap.
  // The exception event already accounts for this PC.
  if (trace_ext_event.kind == TRACE_EXT_EXCEPTION && trace_ext_event.pc == pc) {
    return;
  }
  trace_ext_publish((TraceExtEvent){
    .pc = pc, .next_pc = next_pc, .instr = instr, .size = size,
    .priv = priv, .taken = trace_ext_branch_taken, .kind = TRACE_EXT_RETIRE
  });
}

// Publish an exception or interrupt with its EPC, handler PC, cause and trap
// value from the selected CSRs, and pre-trap privilege.
void trace_ext_trap(uint64_t pc, uint64_t next_pc, uint64_t cause, uint64_t tval,
                    uint8_t priv, bool interrupt) {
  trace_ext_publish((TraceExtEvent){
    .pc = pc, .next_pc = next_pc, .cause = cause, .tval = tval, .priv = priv,
    .kind = interrupt ? TRACE_EXT_INTERRUPT : TRACE_EXT_EXCEPTION
  });
}

// Enable event capture and clear the pending slot.
void trace_ext_enable(void) {
  trace_ext_enabled = true;
  trace_ext_event = (TraceExtEvent){0};
}

// Read the pending event and mark the slot empty. A nonzero skip_size gives
// the skipped instruction's byte length and requests a skip event first.
// Return false for an empty read and true for any event, including overflow.
bool trace_ext_read(TraceExtEvent *event, unsigned skip_size) {
  if (skip_size != 0) {
    trace_ext_publish((TraceExtEvent){
      .pc = cpu.pc, .next_pc = cpu.pc + skip_size, .size = skip_size,
      .priv = trace_ext_priv(), .kind = TRACE_EXT_SKIP
    });
  }
  *event = trace_ext_event;
  trace_ext_event.kind = TRACE_EXT_NONE;
  return event->kind != TRACE_EXT_NONE;
}
#endif // CONFIG_ENABLE_TRACE_EXT
