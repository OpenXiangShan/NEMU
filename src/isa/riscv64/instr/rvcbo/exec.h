/***************************************************************************************
* Copyright (c) 2020-2024 Institute of Computing Technology, Chinese Academy of Sciences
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

#include "cbo_impl.h"
#include <common.h>

def_EHelper(cbo_zero) {
  cbo_zero(s);
}

def_EHelper(cbo_inval) {
  cbo_inval(s);
}

def_EHelper(cbo_flush) {
  cbo_flush(s);
}

def_EHelper(cbo_clean) {
  cbo_clean(s);
}

def_EHelper(cbo_zero_mmu) {
  cbo_zero_mmu(s);
}

def_EHelper(cbo_inval_mmu) {
  cbo_inval_mmu(s);
}

def_EHelper(cbo_flush_mmu) {
  cbo_flush_mmu(s);
}

def_EHelper(cbo_clean_mmu) {
  cbo_clean_mmu(s);
}
