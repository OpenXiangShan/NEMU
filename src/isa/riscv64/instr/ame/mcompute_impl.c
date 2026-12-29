/***************************************************************************************
* Copyright (c) 2020-2025 Institute of Computing Technology, Chinese Academy of Sciences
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

#include <common.h>
#include <stdint.h>

#ifdef CONFIG_RV_AME

#include "mcompute_impl.h"
#include <cpu/cpu.h>

void require_matrix(void) {
  if (!mp_enable()) {
    longjmp_exception(EX_II);
  }
}

int_mmacc_type_t get_int_mmacc_type(
  uint64_t d_type, uint64_t s1_type, uint64_t s2_type
) {
  if (d_type != MTYPECODE_INT32) {
    return INT_MMACC_UNSUPPORTED;
  }
  bool s1_int4 = s1_type == MTYPECODE_INT4 || s1_type == MTYPECODE_UINT4;
  bool s2_int4 = s2_type == MTYPECODE_INT4 || s2_type == MTYPECODE_UINT4;
  if (s1_int4 && s2_int4) {
    return INT_MMACC_INT4_INT4_INT32;
  }
  bool s1_int8 = s1_type == MTYPECODE_INT8 || s1_type == MTYPECODE_UINT8;
  bool s2_int8 = s2_type == MTYPECODE_INT8 || s2_type == MTYPECODE_UINT8;
  if (s1_int8 && s2_int8) {
    return INT_MMACC_INT8_INT8_INT32;
  }
  return INT_MMACC_UNSUPPORTED;
}

float_mmacc_type_t get_float_mmacc_type(
  uint64_t d_type, uint64_t s1_type, uint64_t s2_type
) {
  if (d_type == MTYPECODE_FP16 &&
      s1_type == MTYPECODE_FP16 && s2_type == MTYPECODE_FP16) {
    return FLOAT_MMACC_FP16_FP16_FP16;
  } else if (d_type == MTYPECODE_FP32 &&
      s1_type == MTYPECODE_FP16 && s2_type == MTYPECODE_FP16) {
    return FLOAT_MMACC_FP16_FP16_FP32;
  } else if (d_type == MTYPECODE_FP32 &&
      s1_type == MTYPECODE_BF16 && s2_type == MTYPECODE_BF16) {
    return FLOAT_MMACC_BF16_BF16_FP32;
  } else if (d_type == MTYPECODE_FP32 &&
      s1_type == MTYPECODE_FP32 && s2_type == MTYPECODE_FP32) {
    return FLOAT_MMACC_FP32_FP32_FP32;
  } else if (d_type == MTYPECODE_FP32 &&
      s1_type == MTYPECODE_TF32 && s2_type == MTYPECODE_TF32) {
    return FLOAT_MMACC_TF32_TF32_FP32;
  } else if (d_type == MTYPECODE_FP32 &&
      s1_type == MTYPECODE_FP8E4M3 && s2_type == MTYPECODE_FP8E4M3) {
    return FLOAT_MMACC_FP8E4M3_FP8E4M3_FP32;
  } else if (d_type == MTYPECODE_FP32 &&
      s1_type == MTYPECODE_FP8E5M2 && s2_type == MTYPECODE_FP8E5M2) {
    return FLOAT_MMACC_FP8E5M2_FP8E5M2_FP32;
  } else {
    return FLOAT_MMACC_UNSUPPORTED;
  }
}

mmacc_type_t get_mmacc_type(mcfg_t s1cfg, mcfg_t s2cfg, mcfg_t dcfg) {
  if (s1cfg.table_set != 0 || s2cfg.table_set != 0 || dcfg.table_set != 0) {
    return MMACC_TYPE_INVALID;
  }
  if (scale_group_size(s1cfg) || scale_group_size(s2cfg)) {
    return s1cfg.type_code == s2cfg.type_code && dcfg.type_code == MTYPECODE_FP32
             ? MMACC_TYPE_FLOAT : MMACC_TYPE_INVALID;
  }
  if (get_int_mmacc_type(
        dcfg.type_code, s1cfg.type_code, s2cfg.type_code
      ) != INT_MMACC_UNSUPPORTED) {
    return MMACC_TYPE_INTEGER;
  }

  if (get_float_mmacc_type(
        dcfg.type_code, s1cfg.type_code, s2cfg.type_code
      ) != FLOAT_MMACC_UNSUPPORTED) {
    return MMACC_TYPE_FLOAT;
  }
  return MMACC_TYPE_INVALID;
}

// Encode an MMA operand's mcfg type_code for AMU control types1/types2/typed.
// For unscaled types, bits[1:0] encode element width (8/16/32/4).
// Bit 2 selects signed 4/8-bit integers or the alternate floating-point format.
// Block-scaled sources use the format IDs defined in ame/event.h.
uint8_t get_mma_op_amuctrl(uint64_t type_code) {
  switch (type_code) {
    case MTYPECODE_UINT8:
    case MTYPECODE_NVFP4:
    case MTYPECODE_FP8E5M2:
      return 0;
    case MTYPECODE_FP16:
    case MTYPECODE_MXFP4:
      return 1;
    case MTYPECODE_MXINT4:
    case MTYPECODE_INT32:
    case MTYPECODE_FP32:
      return 2;
    case MTYPECODE_UINT4:
    case MTYPECODE_MXFP8E5M2:
      return 3;
    case MTYPECODE_INT8:
    case MTYPECODE_FP8E4M3:
    case MTYPECODE_MXFP8E4M3:
      return 4;
    case MTYPECODE_BF16:
      return 5;
    case MTYPECODE_TF32:
      return 6;
    case MTYPECODE_INT4:
      return 7;
    default:
      longjmp_exception(EX_II);
  }
}

#endif // CONFIG_RV_AME
