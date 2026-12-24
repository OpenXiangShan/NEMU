// SPDX-License-Identifier: MulanPSL-2.0

#include <common.h>

#if defined(CONFIG_RV_AME) && defined(CONFIG_AME_MATRIX_PAGE_CHECK)

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <cpu/cpu.h>
#include <cpu/decode.h>
#include <isa.h>
#include <memory/paddr.h>
#include <memory/vaddr.h>
#include <utils.h>
#include <ame/matrix_page_check.h>
#include <ame/mstore.h>

#include "../local-include/intr.h"

typedef struct {
  vaddr_t pc;
  uint32_t insn;
  vaddr_t base;
  int rows;
  int columns;
  int msew;
  bool transpose;
  bool is_store;
  char m_name;
  int mreg_id;
} matrix_page_check_context_t;

static inline const char *matrix_page_check_direction(bool is_store) {
  return is_store ? "store" : "load";
}

static inline bool matrix_page_check_is_page_fault(int cause) {
  switch (cause) {
    case EX_IPF:
    case EX_LPF:
    case EX_SPF:
    case EX_IGPF:
    case EX_LGPF:
    case EX_SGPF:
      return true;
    default:
      return false;
  }
}

static __attribute__((noreturn)) void
matrix_page_check_finish_abort(const matrix_page_check_context_t *ctx) {
  fflush(stdout);
  fflush(stderr);
  nemu_state.state = NEMU_ABORT;
  nemu_state.halt_pc = ctx->pc;
  nemu_state.halt_ret = (uint32_t)-1;
  longjmp_context(NEMU_EXEC_END);
}

static __attribute__((noreturn)) void
matrix_page_check_abort_fault(const matrix_page_check_context_t *ctx, int cause,
                              vaddr_t va, int memory_row,
                              uint64_t byte_offset) {
  int memory_column, element_offset;
  if (ctx->msew == MSEW_PACKED4) {
    memory_column = (int)(byte_offset * 2);
    element_offset = 0;
  } else {
    const size_t element_bytes = (size_t)1 << ctx->msew;
    memory_column = (int)(byte_offset / element_bytes);
    element_offset = (int)(byte_offset % element_bytes);
  }
  const int row = ctx->transpose ? memory_column : memory_row;
  const int column = ctx->transpose ? memory_row : memory_column;

  fprintf(stderr,
          "[NEMU][MATRIX_PAGE_CHECK] fault: pc=" FMT_WORD " insn=%08x va=" FMT_WORD
          " cause=%d direction=%s m_name=%c mreg=%c%d rows=%d columns=%d"
          " row=%d column=%d msew=%d transpose=%d mem_row=%d mem_column=%d"
          " element_offset=%d byte_offset=%llu state=before_update\n",
          ctx->pc, (unsigned)ctx->insn, va, cause,
          matrix_page_check_direction(ctx->is_store), ctx->m_name,
          ctx->m_name, ctx->mreg_id, ctx->rows, ctx->columns, row, column,
          ctx->msew, (int)ctx->transpose, memory_row, memory_column,
          element_offset, (unsigned long long)byte_offset);
  matrix_page_check_finish_abort(ctx);
}

static __attribute__((noreturn)) void
matrix_page_check_abort_mapping(const matrix_page_check_context_t *ctx,
                                vaddr_t va, paddr_t base_pa,
                                paddr_t expected_pa, paddr_t actual_pa,
                                int memory_row, uint64_t byte_offset,
                                const char *overflow_reason) {
  char expected_buf[32];
  if (overflow_reason == NULL) {
    snprintf(expected_buf, sizeof(expected_buf), FMT_PADDR, expected_pa);
  } else {
    snprintf(expected_buf, sizeof(expected_buf), "overflow");
  }

  fprintf(stderr,
          "[NEMU][MATRIX_PAGE_CHECK] mapping discontinuity: pc=" FMT_WORD
          " insn=%08x direction=%s va=" FMT_WORD " base_va=" FMT_WORD
          " base_pa=" FMT_PADDR " expected_pa=%s actual_pa=" FMT_PADDR
          " row=%d byte_offset=%llu state=before_update mreg=%c%d",
          ctx->pc, (unsigned)ctx->insn,
          matrix_page_check_direction(ctx->is_store), va, ctx->base, base_pa,
          expected_buf, actual_pa, memory_row,
          (unsigned long long)byte_offset, ctx->m_name, ctx->mreg_id);
  if (overflow_reason != NULL) {
    fprintf(stderr, " reason=%s", overflow_reason);
  }
  fputc('\n', stderr);
  matrix_page_check_finish_abort(ctx);
}

/* Guest access fault for a physical permission or PMEM coverage failure.
 * tval is the VA of the currently checked access range. */
static __attribute__((noreturn)) void
matrix_page_check_raise_access_fault(bool is_store, vaddr_t va) {
  const int cause = is_store ? EX_SAF : EX_LAF;
  cpu.trapInfo.tval = va;
  cpu.amo = false;
  longjmp_exception(cause);
}

static inline bool matrix_page_check_pmem_range(paddr_t pa, size_t len) {
  if (len == 0) return true;
  paddr_t last;
  if (__builtin_add_overflow(pa, (paddr_t)(len - 1), &last)) {
    return false;
  }
  return in_pmem(pa) && in_pmem(last);
}

/* Translate one in-page segment. Standard READ/WRITE types are used for
 * isa_mmu_check/translate so that A/D, permission and guest-page faults follow
 * the normal scalar MMU semantics. `PUSH_CONTEXT` catches only MMU raised
 * exceptions; the caller inspects the cause and either aborts with the PAGE
 * diagnostic (page faults) or rethrows it unchanged.
 *
 * The noinline attribute keeps the setjmp frame in this function, so no
 * caller local can become indeterminate after a caught longjmp. */
static __attribute__((noinline)) bool
matrix_page_check_translate(vaddr_t va, size_t len, int type, paddr_t *pa_out,
                            int *cause_out) {
  int cause;
  paddr_t pa = 0;
  int fail_cause = 0;

  PUSH_CONTEXT(&cause);
  if (cause != 0) {
    pop_context();
    *cause_out = cause;
    return false;
  }

  int mmu_mode = isa_mmu_check(va, (int)len, type);
  if (mmu_mode == MMU_DIRECT) {
    if (__builtin_add_overflow(va, (vaddr_t)0, &pa)) {
      fail_cause = (type == MEM_TYPE_WRITE) ? EX_SAF : EX_LAF;
    }
  } else {
    paddr_t page_base = isa_mmu_translate(va, (int)len, type);
    if ((page_base & PAGE_MASK) != MEM_RET_OK) {
      fail_cause = (type == MEM_TYPE_WRITE) ? EX_SPF : EX_LPF;
    } else {
      pa = (page_base & ~PAGE_MASK) | (va & PAGE_MASK);
    }
  }
  pop_context();

  if (fail_cause != 0) {
    cpu.trapInfo.tval = va;
    *cause_out = fail_cause;
    return false;
  }
  *pa_out = pa;
  return true;
}

/* MPT permission checks only recognize the standard READ/WRITE
 * access types. In that configuration use the matching standard type for
 * the physical check, while passing the matrix type as trap_type so the
 * original matrix access-fault selection is kept. PMPTable and other
 * configurations keep the matrix access type for PMP/PMA. */
static inline int matrix_page_check_paddr_type(bool is_store) {
#if defined(CONFIG_RV_MPT_CHECK)
  return is_store ? MEM_TYPE_WRITE : MEM_TYPE_READ;
#else
  return is_store ? MEM_TYPE_MATRIX_WRITE : MEM_TYPE_MATRIX_READ;
#endif
}

/* One physical permission + PMEM coverage check for a whole segment. If
 * check_paddr returns false without raising, or the PMEM coverage check fails,
 * raise the original guest access fault with the current segment VA. */
static inline void
matrix_page_check_checked_phys_range(paddr_t pa, size_t len, bool is_store,
                                     vaddr_t va) {
  const int matrix_type = is_store ? MEM_TYPE_MATRIX_WRITE : MEM_TYPE_MATRIX_READ;
  if (!check_paddr(pa, (int)len, matrix_page_check_paddr_type(is_store),
                   matrix_type, cpu.mode, va) ||
      !matrix_page_check_pmem_range(pa, len)) {
    matrix_page_check_raise_access_fault(is_store, va);
  }
}

/* PA = first_pa + (va - base). All terms are checked against wrap and paddr_t
 * narrowing so a wrapped value can never be mistaken for a valid mapping. */
static inline bool matrix_page_check_expected_pa(paddr_t first_pa, vaddr_t base,
                                                   vaddr_t va, paddr_t *expected) {
  if (va < base) return false;
  uint64_t delta = (uint64_t)va - (uint64_t)base;
  if (delta > UINT64_MAX - (uint64_t)first_pa) return false;
  uint64_t expected64 = (uint64_t)first_pa + delta;
  if ((uint64_t)(paddr_t)expected64 != expected64) return false;
  *expected = (paddr_t)expected64;
  return true;
}

static void matrix_page_check_core(const Decode *s, vaddr_t base,
                                   vaddr_t stride, int row, int column,
                                   int msew, bool transpose, bool is_store,
                                   char m_name, int mreg_id) {
  /* Ordinary and packed matrix entries share this preflight. MSEW_PACKED4
   * uses one-byte access units and packed row bytes; invalid widths keep
   * the pre-existing EX_II. */
  if (unlikely((msew != MSEW_PACKED4 && (msew < 0 || msew > 2)) ||
               row < 0 || column < 0)) {
    longjmp_exception(EX_II);
  }

  matrix_page_check_context_t ctx = {
    .pc = (s != NULL) ? s->pc : 0,
    .insn = (s != NULL) ? s->isa.instr.val : 0,
    .base = base,
    .rows = row,
    .columns = column,
    .msew = msew,
    .transpose = transpose,
    .is_store = is_store,
    .m_name = m_name,
    .mreg_id = mreg_id,
  };

  const int memory_rows = transpose ? column : row;
  const int memory_columns = transpose ? row : column;
  const size_t row_bytes = matrix_row_bytes((size_t)memory_columns, msew);
  const size_t unit_bytes = matrix_row_bytes(1, msew);
  const int mmu_type = is_store ? MEM_TYPE_WRITE : MEM_TYPE_READ;

  /* Empty matrix: preserve upstream base translation and one-element
   * permission semantics; no data is transferred by the matrix backends. */
  if (memory_rows == 0 || row_bytes == 0) {
    paddr_t base_pa;
    int cause;
    if (!matrix_page_check_translate(base, unit_bytes, mmu_type,
                                     &base_pa, &cause)) {
      if (matrix_page_check_is_page_fault(cause)) {
        matrix_page_check_abort_fault(&ctx, cause, base, 0, 0);
      }
      longjmp_exception(cause);
    }
    matrix_page_check_checked_phys_range(base_pa, unit_bytes, is_store, base);
    return;
  }

  bool have_first = false;
  paddr_t first_pa = 0;
  vaddr_t highest_page = 0;

  for (int memory_row = 0; memory_row < memory_rows; memory_row++) {
    uint64_t row_offset_bytes;
    vaddr_t row_start;
    if (__builtin_mul_overflow((uint64_t)memory_row, (uint64_t)stride,
                               &row_offset_bytes) ||
        __builtin_add_overflow((uint64_t)base, row_offset_bytes, &row_start)) {
      matrix_page_check_abort_mapping(&ctx, base, first_pa, 0, 0,
                                      memory_row, 0, "row_start_overflow");
    }

    vaddr_t va = row_start;
    size_t remaining = row_bytes;
    uint64_t byte_offset = 0;

    while (remaining > 0) {
      size_t page_remaining = (size_t)(PAGE_SIZE - (va & PAGE_MASK));
      size_t len = remaining < page_remaining ? remaining : page_remaining;

      const vaddr_t page_va = (vaddr_t)(va & ~PAGE_MASK);
      const bool new_page = !have_first || page_va > highest_page;
      paddr_t actual_pa;

      if (new_page) {
        int cause;
        if (!matrix_page_check_translate(va, len, mmu_type, &actual_pa,
                                         &cause)) {
          if (matrix_page_check_is_page_fault(cause)) {
            matrix_page_check_abort_fault(&ctx, cause, va, memory_row,
                                          byte_offset);
          }
          longjmp_exception(cause);
        }
      } else {
        /* Row starts (base + row*stride) are nondecreasing (unsigned stride,
         * checked arithmetic); rows are contiguous. Thus a page revisited
         * here (page_va <= highest_page) lies in the preceding checked row's
         * coverage; stride gaps are never assumed translated. Its linear
         * mapping is already proven, so reuse first_pa + (va - base), while
         * still checking this segment's physical permission and PMEM bounds.
         * Pages above highest_page are translated and checked below. No
         * per-page table or persistent state is kept. */
        if (!matrix_page_check_expected_pa(first_pa, base, va, &actual_pa)) {
          matrix_page_check_abort_mapping(&ctx, va, first_pa, 0, 0,
                                          memory_row, byte_offset,
                                          "expected_pa_overflow");
        }
      }

      /* Current segment order: translation, physical permission, PMEM range,
       * then continuity. Errors abort immediately and never let a later page
       * mask an earlier one. */
      matrix_page_check_checked_phys_range(actual_pa, len, is_store, va);

      if (new_page) {
        if (!have_first) {
          first_pa = actual_pa;
          have_first = true;
          highest_page = page_va;
        } else {
          paddr_t expected_pa;
          if (!matrix_page_check_expected_pa(first_pa, base, va,
                                             &expected_pa)) {
            matrix_page_check_abort_mapping(&ctx, va, first_pa, 0, actual_pa,
                                            memory_row, byte_offset,
                                            "expected_pa_overflow");
          }
          if (actual_pa != expected_pa) {
            matrix_page_check_abort_mapping(&ctx, va, first_pa, expected_pa,
                                            actual_pa, memory_row, byte_offset,
                                            NULL);
          }
          highest_page = page_va;
        }
      }

      if (remaining > len) {
        vaddr_t next_va;
        if (__builtin_add_overflow((uint64_t)va, (uint64_t)len, &next_va)) {
          matrix_page_check_abort_mapping(&ctx, va, first_pa, 0, 0,
                                          memory_row, byte_offset,
                                          "segment_va_overflow");
        }
        va = next_va;
      }
      remaining -= len;
      byte_offset += len;
    }
  }

  assert(have_first);
}

void ame_matrix_page_check_preflight_read(const Decode *s, vaddr_t base,
                                          vaddr_t stride, int row,
                                          int column, int msew, bool transpose,
                                          char m_name, int mreg_id) {
  matrix_page_check_core(s, base, stride, row, column, msew, transpose,
                         false, m_name, mreg_id);
}

void ame_matrix_page_check_preflight_write(const Decode *s, vaddr_t base,
                                           vaddr_t stride, int row,
                                           int column, int msew,
                                           bool transpose, char m_name,
                                           int mreg_id) {
  matrix_page_check_core(s, base, stride, row, column, msew, transpose,
                         true, m_name, mreg_id);
}

#endif /* defined(CONFIG_RV_AME) && defined(CONFIG_AME_MATRIX_PAGE_CHECK) */
