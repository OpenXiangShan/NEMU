#include <cpu/difftest/ame/amuctrl.h>
#include <ame/mstore.h>
#include <cpu/difftest/ame/amu_ctrl_queue_wrapper.h>
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include <ame/mstore_queue_wrapper.h>
#endif // CONFIG_AME_MEM_ACCESS_CHECK
#include <isa.h>
#include <memory/paddr.h>

#if defined(CONFIG_RV_AME) && defined(CONFIG_SHARE_REF)

#ifndef MATRIX_DIFF_PRINT_CNT
#define MATRIX_DIFF_PRINT_CNT 32
#endif

amu_ctrl_event_t amu_ctrl_event_data;

amu_ctrl_event_t get_amu_ctrl_info() {
  return amu_ctrl_event_data;
}

__attribute__((unused))
static void print_amu_ctrl_event(amu_ctrl_event_t *event) {
  fprintf(stderr, "[NEMU] debug: amu_ctrl_event@pc: %016lx, op = %d\n", event->pc, event->op);
  switch (event->op) {
    case 0:
      fprintf(stderr, "  md: %d, sat: %d, isfp: %d, block_scaled: %d, rm: %d, ms1: %d, ms2: %d\n"
                      "  mtilem: %d, mtilen: %d, mtilek: %d, types1: %d, types2: %d, typed: %d\n",
                      event->md, event->sat, event->isfp, event->block_scaled, event->rm, event->ms1, event->ms2,
                      event->mtilem, event->mtilen, event->mtilek, event->types1, event->types2, event->typed);
      break;
    case 1:
      fprintf(stderr, "  ms: %d, ls: %d, transpose: %d, isacc: %d, isA: %d\n"
                      "  base: %016lx, stride: %016lx, row: %d, column: %d, msew: %d\n",
                      event->md, event->sat, event->isfp, event->types1,
                      event->types2,
                      event->base, event->stride, event->mtilem, event->mtilen, event->typed);
      break;
    case 2:
      fprintf(stderr, "  msyncRd: %d\n", event->mtilem);
      break;
    case 3:
      fprintf(stderr, "  md: %d, opType: %016lx\n", event->md, event->base);
      break;
    default:
      fprintf(stderr, "  unknown op!\n");
      break;
  }
}

static bool cmp_amu_ctrl(amu_ctrl_event_t *l, amu_ctrl_event_t *r) {
  bool cmp_mma = l->op == 0 && r->op == 0 && l->rm == r->rm && l->md == r->md
                 && l->sat == r->sat && l->isfp == r->isfp
                 && l->block_scaled == r->block_scaled && l->ms1 == r->ms1 && l->ms2 == r->ms2
                 && l->mtilem == r->mtilem && l->mtilen == r->mtilen && l->mtilek == r->mtilek
                 && l->types1 == r->types1 && l->types2 == r->types2 && l->typed == r->typed;
  // XSAI drives types1=isacc and types2=isA for every MLS event. For a C
  // access types1 selects C while types2 is a defined false (not a
  // don't-care), so compare both type flags for all MLS widths.
  bool cmp_mls = l->op == 1 && r->op == 1 && l->md == r->md && l->sat == r->sat
                 && l->isfp == r->isfp
                 && l->base == r->base && l->stride == r->stride
                 && l->mtilem == r->mtilem && l->mtilen == r->mtilen
                 && l->typed == r->typed
                 && l->types1 == r->types1 && l->types2 == r->types2;
  bool cmp_mrelease = l->op == 2 && r->op == 2 && l->mtilem == r->mtilem;
  bool cmp_mzero = l->op == 3 && r->op == 3 && l->md == r->md && l->base == r->base;
  bool cmp_pc = l->pc == r->pc;
  return !((cmp_mma || cmp_mls || cmp_mrelease || cmp_mzero) && cmp_pc);
}

int check_amu_ctrl(amu_ctrl_event_t *cmp) {
  int result = 0;
  if (amu_ctrl_queue_empty()) {
    Log("NEMU does not commit any AMU ctrl signals.");
    cmp->op = -1;
    cmp->rm = 0;
    cmp->md = 0;
    cmp->sat = 0;
    cmp->isfp = 0;
    cmp->block_scaled = 0;
    cmp->ms1 = 0;
    cmp->ms2 = 0;
    cmp->mtilem = 0;
    cmp->mtilen = 0;
    cmp->mtilek = 0;
    cmp->types1 = 0;
    cmp->types2 = 0;
    cmp->typed = 0;
    cmp->base = 0;
    cmp->stride = 0;
    cmp->pc = 0;
    result = -1;
  } else {
    amu_ctrl_event_data = amu_ctrl_queue_front();
    amu_ctrl_queue_pop();
    if (cmp_amu_ctrl(&amu_ctrl_event_data, cmp)) {
      // There're differences between NEMU and DUT
      // replace them with NEMU's data
      cmp->op = amu_ctrl_event_data.op;
      cmp->md = amu_ctrl_event_data.md;
      cmp->sat = amu_ctrl_event_data.sat;
      cmp->isfp = amu_ctrl_event_data.isfp;
      cmp->mtilem = amu_ctrl_event_data.mtilem;
      cmp->mtilen = amu_ctrl_event_data.mtilen;
      cmp->pc = amu_ctrl_event_data.pc;
      switch (amu_ctrl_event_data.op) {
        case 0:
          // case MMA
          cmp->block_scaled = amu_ctrl_event_data.block_scaled;
          cmp->rm = amu_ctrl_event_data.rm;
          cmp->ms1 = amu_ctrl_event_data.ms1;
          cmp->ms2 = amu_ctrl_event_data.ms2;
          cmp->mtilek = amu_ctrl_event_data.mtilek;
          cmp->types1 = amu_ctrl_event_data.types1;
          cmp->types2 = amu_ctrl_event_data.types2;
          cmp->typed = amu_ctrl_event_data.typed;
          break;
        case 1:
          // case Matrix load/store
          cmp->base = amu_ctrl_event_data.base;
          cmp->stride = amu_ctrl_event_data.stride;
          cmp->types1 = amu_ctrl_event_data.types1;
          cmp->types2 = amu_ctrl_event_data.types2;
          cmp->typed = amu_ctrl_event_data.typed;
          break;
        case 2:
          // case Mrelease
          break;
        case 3:
          // case Marith
          cmp->base = amu_ctrl_event_data.base;
          break;
        default:
          Log("invalid AMU ctrl op");
          break;
      }
      result = 1;
    }
  }
  return result;
}

static void exec_amu_load_store(void *amu_ctrl) {
  uint8_t ms = ((amu_ctrl_event_t *)amu_ctrl)->md;
  uint8_t ls = ((amu_ctrl_event_t *)amu_ctrl)->sat;
  uint64_t base = ((amu_ctrl_event_t *)amu_ctrl)->base;
  uint64_t stride = ((amu_ctrl_event_t *)amu_ctrl)->stride;
  uint32_t row = ((amu_ctrl_event_t *)amu_ctrl)->mtilem;
  uint32_t column = ((amu_ctrl_event_t *)amu_ctrl)->mtilen;
  uint32_t msew = ((amu_ctrl_event_t *)amu_ctrl)->typed;
  bool transpose = ((amu_ctrl_event_t *)amu_ctrl)->isfp;
  char m_name = ((amu_ctrl_event_t *)amu_ctrl)->types1 ? 'c' : (((amu_ctrl_event_t *)amu_ctrl)->types2 ? 'a' : 'b');
  if (m_name == 'b' && msew != MSEW_SCALE) {
    uint32_t tmp = row;
    row = column;
    column = tmp;
  }
  if (ls == 0) { // matrix load
    pmem_read_matrix(base, stride, row, column, msew, transpose, m_name, ms);
  } else { // matrix store
    Assert(ls == 1, "AmuCtrl.ls should be 0 or 1!");
    pmem_write_matrix(base, stride, row, column, msew, transpose, m_name, ms);
  }
}

static void exec_amu_release(void *amu_ctrl) {
  uint8_t msyncRd = check_msync_idx(((amu_ctrl_event_t *)amu_ctrl)->mtilem);
  cpu.msyncr[msyncRd]++;
#ifdef CONFIG_AME_MEM_ACCESS_CHECK
  mstore_queue_update_mrelease(msyncRd, cpu.msyncr[msyncRd]);
#endif // CONFIG_AME_MEM_ACCESS_CHECK
}

static void exec_amu_arith(void *amu_ctrl) {
  uint8_t md = ((amu_ctrl_event_t *)amu_ctrl)->md;
  if (md < 4) {
    memset(cpu.mscale[md], 0, sizeof(cpu.mscale[md]));
    memset(cpu.mtr[md], 0, TLEN / 8);
  } else {
    memset(cpu.macc[md - 4], 0, ALEN / 8);
  }
}

static bool get_amu_write_region(const amu_ctrl_event_t *event, amu_write_region_t *region) {
  if (event == NULL || region == NULL || event->md >= 8) return false;

  const bool is_acc = event->md >= 4;
  region->reg_data = is_acc ? (const uint8_t *)cpu.macc[event->md - 4]
                            : (const uint8_t *)cpu.mtr[event->md];
  region->reg_size_bytes = is_acc ? ALEN / 8 : TLEN / 8;
  region->reg_row_bytes = is_acc ? ARLEN / 8 : TRLEN / 8;

  if (event->op == 1 && event->typed == MSEW_SCALE && !is_acc && !event->sat) {
    region->reg_data = (const uint8_t *)cpu.mscale[event->md];
    region->reg_size_bytes = sizeof(cpu.mscale[0]);
    region->reg_row_bytes = SCALE_ROW_BYTES;
    region->active_rows = event->mtilem;
    region->active_columns = event->mtilen;
    region->element_bytes = 1;
  } else if (event->op == 3) {
    // mzero writes the whole register; use 64-bit units for diagnostics.
    region->active_rows = region->reg_size_bytes / region->reg_row_bytes;
    region->active_columns = region->reg_row_bytes / sizeof(uint64_t);
    region->element_bytes = sizeof(uint64_t);
  } else if (event->op == 1 && event->sat == 0 && (event->typed <= 3 ||
             (!is_acc && event->typed == MSEW_FP4))) {
    const bool is_b = !event->types1 && !event->types2;
    region->active_rows = is_b ? event->mtilen : event->mtilem;
    region->active_columns = is_b ? event->mtilem : event->mtilen;
    region->element_bytes = event->typed <= 3 ? (size_t)1 << event->typed : 0;
  } else {
    return false;
  }

  return region->active_rows <= region->reg_size_bytes / region->reg_row_bytes &&
         amu_active_row_bytes(region) <= region->reg_row_bytes;
}

static bool compare_amu_hash(const amu_ctrl_event_t *event, const amu_hash_t *dut) {
  amu_write_region_t region;
  Assert(get_amu_write_region(event, &region), "Invalid AMU write region");
  const amu_hash_t ref = hash_amu_region(&region);
  if (ref.lo == dut->lo && ref.hi == dut->hi && ref.bytes == dut->bytes) return false;

  fprintf(stderr, "Matrix hash mismatch: md=%d @pc: %016lx REF=%016lx:%016lx DUT=%016lx:%016lx "
                  "REF_bytes=%u DUT_bytes=%u\n",
          event->md, event->pc, ref.hi, ref.lo, dut->hi, dut->lo, ref.bytes, dut->bytes);
  return true;
}

static bool compare_amu_register(const amu_ctrl_event_t *event, const void *dut_result) {
  amu_write_region_t region;
  Assert(get_amu_write_region(event, &region), "Invalid AMU write region");
  if (region.active_rows == 0 || region.active_columns == 0) return false;
  Assert(dut_result != NULL, "Missing DUT result for AMU comparison");

  const uint8_t *dut = dut_result;
  const size_t active_row_bytes = amu_active_row_bytes(&region);
  const bool odd_tail = !region.element_bytes && (region.active_columns & 1);
  const size_t whole_bytes = active_row_bytes - odd_tail;
  bool different = false;
  // Keep the common equal case in memcmp; full-width rows are contiguous.
  if (!odd_tail && active_row_bytes == region.reg_row_bytes) {
    different = memcmp(region.reg_data, dut, region.active_rows * region.reg_row_bytes) != 0;
  } else {
    for (size_t row = 0; row < region.active_rows; ++row) {
      const size_t offset = row * region.reg_row_bytes;
      if (memcmp(region.reg_data + offset, dut + offset, whole_bytes) != 0 ||
          (odd_tail && ((region.reg_data[offset + whole_bytes] ^ dut[offset + whole_bytes]) & 15))) {
        different = true;
        break;
      }
    }
  }
  if (!different) return false;

  // Scan individual elements only on mismatch, and only inside the write region.
  fprintf(stderr, "matrix diff md=%d @pc: %016lx\n", event->md, event->pc);
  int total_diff = 0;
  int printed = 0;
  for (size_t row = 0; row < region.active_rows; ++row) {
    for (size_t column = 0; column < region.active_columns; ++column) {
      const size_t offset = row * region.reg_row_bytes + column * region.element_bytes;
      uint64_t ref_val = 0;
      uint64_t dut_val = 0;
      if (region.element_bytes) {
        memcpy(&ref_val, region.reg_data + offset, region.element_bytes);
        memcpy(&dut_val, dut + offset, region.element_bytes);
      } else {
        unsigned shift = 4 * (column & 1);
        ref_val = (region.reg_data[offset + column / 2] >> shift) & 15;
        dut_val = (dut[offset + column / 2] >> shift) & 15;
      }
      if (ref_val != dut_val) {
        total_diff++;
        if (printed < MATRIX_DIFF_PRINT_CNT) {
          fprintf(stderr, "  [row=%zu, column=%zu] REF=%0*lx DUT=%0*lx\n",
                  row, column, (int)(region.element_bytes * 2), (unsigned long)ref_val,
                  (int)(region.element_bytes * 2), (unsigned long)dut_val);
          printed++;
        }
      }
    }
  }

  fprintf(stderr, "diff summary: %d element(s) differ\n", total_diff);
  if (total_diff > MATRIX_DIFF_PRINT_CNT) {
    fprintf(stderr, "  ... and %d more (change MATRIX_DIFF_PRINT_CNT to show more)\n",
            total_diff - MATRIX_DIFF_PRINT_CNT);
  }
  return true;
}

int exec_amu(void *amu_ctrl, void *res) {
  bool ret = 0;
  amu_ctrl_event_t *event = (amu_ctrl_event_t *)amu_ctrl;
  uint8_t op = event->op;
  switch (op) {
    case 0: // case MMA
      panic("MMA should be executed by exec_amu_lazy");
      ret = 1;
      break;
    case 1: // case Matrix load/store
      exec_amu_load_store(amu_ctrl);
      // Compare the result with the expected result
      // When the result is not equal, set the return value to 1
      if (event->sat == 0) {
        // only check matrix load
        ret = compare_amu_register(event, res);
      }
      break;
    case 2: // case Mrelease
      exec_amu_release(amu_ctrl);
      // nothing to compare here.
      break;
    case 3: // case Marith, execute the operation
      exec_amu_arith(amu_ctrl);
      // Compare the result with the expected result
      // When the result is not equal, set the return value to 1
      ret = compare_amu_register(event, res);
      break;
    default:
      panic("invalid AMU ctrl op");
      ret = 1;
      break;
  }
  return ret;
}

int exec_amu_hash(void *amu_ctrl, amu_hash_t *res) {
  bool ret = 0;
  amu_ctrl_event_t *event = (amu_ctrl_event_t *)amu_ctrl;
  uint8_t op = event->op;
  switch (op) {
    case 0: // case MMA
      panic("MMA should be executed by exec_amu_lazy");
      ret = 1;
      break;
    case 1: // case Matrix load/store
      exec_amu_load_store(amu_ctrl);
      if (event->sat == 0) {
        ret = compare_amu_hash(event, res);
      }
      break;
    case 2: // case Mrelease
      exec_amu_release(amu_ctrl);
      break;
    case 3: // case Marith, execute the operation
      exec_amu_arith(amu_ctrl);
      ret = compare_amu_hash(event, res);
      break;
    default:
      panic("invalid AMU ctrl op");
      ret = 1;
      break;
  }
  return ret;
}

void exec_amu_lazy(void *amu_ctrl, void *res, void *src1, void *src2, void *src3) {
  Assert(((amu_ctrl_event_t *)amu_ctrl)->op == 0, "MMA should be executed by exec_amu_lazy");
  // 0. get md, ms1, and ms2 from amu_ctrl
  uint8_t md = ((amu_ctrl_event_t *)amu_ctrl)->md;
  uint8_t ms1 = ((amu_ctrl_event_t *)amu_ctrl)->ms1;
  uint8_t ms2 = ((amu_ctrl_event_t *)amu_ctrl)->ms2;

  // 1. cp acc[md] to src3
  memcpy(src3, cpu.macc[md - 4], ALEN / 8);
  // 2. cp tr[ms1] to src1
  memcpy(src1, cpu.mtr[ms1], TLEN / 8);
  // 3. cp tr[ms2] to src2
  memcpy(src2, cpu.mtr[ms2], TLEN / 8);
  // 4. cp res to acc[md]
  memcpy(cpu.macc[md - 4], res, ALEN / 8);
}

// As in difftest_amu_lazy, plus two row-major output images, each
// ROWNUM * SCALE_ROW_BYTES bytes, in ms1 and ms2 order.
void difftest_amu_lazy_scaled(void *ctrl, void *res, void *src1, void *src2,
                              void *src3, void *scale1, void *scale2) {
  const amu_ctrl_event_t *event = ctrl;
  Assert(event->op == 0 && event->block_scaled && event->ms1 < 4 && event->ms2 < 4,
         "invalid scaled MMA event");
  memcpy(scale1, cpu.mscale[event->ms1], sizeof(cpu.mscale[0]));
  memcpy(scale2, cpu.mscale[event->ms2], sizeof(cpu.mscale[0]));
  exec_amu_lazy(ctrl, res, src1, src2, src3);
}

#endif // defined(CONFIG_RV_AME) && defined(CONFIG_SHARE_REF)
