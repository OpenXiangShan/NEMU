/***************************************************************************************
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
*
* NEMU is licensed under Mulan PSL v2.
* You can use this software according to the terms and conditions of the Mulan PSL v2.
* You may obtain a copy of the Mulan PSL v2 at:
*          http://license.coscl.org.cn/MulanPSL2
*
* THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
* EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
* MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
*
* See the Mulan PSL v2 for more details.
***************************************************************************************/

#include <stdint.h>

void set_trace_writer_file(char *name) { (void)name; }
void init_trace_writer(void) {}
void trace_write_base(uint64_t pc) { (void)pc; }
void trace_write_pc_pa(uint64_t pa) { (void)pa; }
void trace_write_inst(uint32_t instr) { (void)instr; }
void trace_write_memory(uint64_t va, uint8_t size, uint8_t is_write) {
  (void)va;
  (void)size;
  (void)is_write;
}
void trace_write_mem_pa(uint64_t pa) { (void)pa; }
void trace_write_arthi_src(uint64_t src0, uint64_t src1) {
  (void)src0;
  (void)src1;
}
void trace_write_branch(uint64_t target, uint8_t branch_type, uint8_t is_taken) {
  (void)target;
  (void)branch_type;
  (void)is_taken;
}
void trace_write_exception(uint8_t no, uint64_t target) {
  (void)no;
  (void)target;
}
void trace_write_interrupt(uint8_t no, uint64_t target) {
  (void)no;
  (void)target;
}
void trace_write_setSatp(uint64_t satp) { (void)satp; }
void trace_inst_over(void) {}
void trace_end(void) {}
