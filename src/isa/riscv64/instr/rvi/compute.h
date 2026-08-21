/***************************************************************************************
* Copyright (c) 2014-2021 Zihao Yu, Nanjing University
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

def_EHelper(add) {
  rtl_add(s, ddest, dsrc1, dsrc2);
}

def_EHelper(sub) {
  rtl_sub(s, ddest, dsrc1, dsrc2);
}

def_EHelper(sll) {
  rtl_shl(s, ddest, dsrc1, dsrc2);
}

def_EHelper(sra) {
  rtl_sar(s, ddest, dsrc1, dsrc2);
}

def_EHelper(srl) {
  rtl_shr(s, ddest, dsrc1, dsrc2);
}

def_EHelper(slt) {
  rtl_setrelop(s, RELOP_LT, ddest, dsrc1, dsrc2);
}

def_EHelper(sltu) {
  rtl_setrelop(s, RELOP_LTU, ddest, dsrc1, dsrc2);
}

def_EHelper(xor) {
  rtl_xor(s, ddest, dsrc1, dsrc2);
}

def_EHelper(or) {
  rtl_or(s, ddest, dsrc1, dsrc2);
}

def_EHelper(and) {
  rtl_and(s, ddest, dsrc1, dsrc2);
}

def_EHelper(addi) {
  rtl_addi(s, ddest, dsrc1, id_src2->imm);
}

def_EHelper(slli) {
  rtl_shli(s, ddest, dsrc1, id_src2->imm);
}

def_EHelper(srai) {
  rtl_sari(s, ddest, dsrc1, id_src2->imm);
}

def_EHelper(srli) {
  rtl_shri(s, ddest, dsrc1, id_src2->imm);
}

def_EHelper(slti) {
  rtl_setrelopi(s, RELOP_LT, ddest, dsrc1, id_src2->imm);
}

def_EHelper(sltui) {
  rtl_setrelopi(s, RELOP_LTU, ddest, dsrc1, id_src2->imm);
}

def_EHelper(xori) {
  rtl_xori(s, ddest, dsrc1, id_src2->imm);
}

def_EHelper(ori) {
  rtl_ori(s, ddest, dsrc1, id_src2->imm);
}

def_EHelper(andi) {
  rtl_andi(s, ddest, dsrc1, id_src2->imm);
}

def_EHelper(auipc) {
#ifdef CONFIG_RV_CFI_DEBUG
  if ((s->isa.instr.val & MASK_LPAD) == MATCH_LPAD &&
      (cpu.elp || riscv64_zicfilp_enabled(cpu.mode, MUXDEF(CONFIG_RVH, cpu.v, false)))) {
    CFI_LOG(s, "exec", "op=lpad label=0x%x x7_label=0x%x elp=%u",
        (uint32_t)s->isa.instr.val >> 12, (uint32_t)reg_l(7) >> 12, (unsigned)cpu.elp);
  }
#endif
#ifdef CONFIG_RV_CFI
  if (unlikely(cpu.elp == 1)) {
    uint32_t rd = (s->isa.instr.val >> 7) & 0x1f;
    if (rd != 0) {
      CFI_LOG(s, "fail", "expected LPAD with rd=x0, got rd=x%u", rd);
      riscv64_raise_software_check(LANDING_PAD_FAULT);
    }
    if ((s->pc & 0x3) != 0) {
      CFI_LOG(s, "fail", "LPAD target is not 4-byte aligned");
      riscv64_raise_software_check(LANDING_PAD_FAULT);
    }
    uint32_t lpl = (s->isa.instr.val >> 12) & 0xFFFFF;
    uint32_t x7_lpl = (reg_l(7) >> 12) & 0xFFFFF;

    if (lpl != x7_lpl && lpl != 0) {
      CFI_LOG(s, "fail", "LPAD label mismatch label=0x%x x7_label=0x%x", lpl, x7_lpl);
      riscv64_raise_software_check(LANDING_PAD_FAULT);
    }
    cpu.elp = 0;
  }
#endif
  rtl_li(s, ddest, id_src1->imm);
}

def_EHelper(lui) {
  rtl_li(s, ddest, id_src1->imm);
}

def_EHelper(addw) {
  rtl_addw(s, ddest, dsrc1, dsrc2);
}

def_EHelper(subw) {
  rtl_subw(s, ddest, dsrc1, dsrc2);
}

def_EHelper(sllw) {
  rtl_shlw(s, ddest, dsrc1, dsrc2);
}

def_EHelper(srlw) {
  rtl_shrw(s, ddest, dsrc1, dsrc2);
}

def_EHelper(sraw) {
  rtl_sarw(s, ddest, dsrc1, dsrc2);
}

def_EHelper(addiw) {
  rtl_addiw(s, ddest, dsrc1, id_src2->imm);
}

def_EHelper(slliw) {
  rtl_shliw(s, ddest, dsrc1, id_src2->imm);
}

def_EHelper(srliw) {
  rtl_shriw(s, ddest, dsrc1, id_src2->imm);
}

def_EHelper(sraiw) {
  rtl_sariw(s, ddest, dsrc1, id_src2->imm);
}
