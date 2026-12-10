#ifndef NEMU_CMO_WRITE_WATCH_H
#define NEMU_CMO_WRITE_WATCH_H

#include <common.h>

#if defined(CONFIG_SHARE_REF) && defined(CONFIG_ISA_riscv64) && defined(CONFIG_RV_CBO) && \
    !defined(CONFIG_LIGHTQS) && !defined(CONFIG_CUSTOM_TENSOR)
#define CMO_WRITE_WATCH
#endif

#ifdef CMO_WRITE_WATCH
#ifdef __cplusplus
extern "C" {
#endif

extern uint64_t cmo_write_watch_filter __attribute__((visibility("hidden")));
void cmo_write_watch_record(paddr_t addr, size_t len) __attribute__((visibility("hidden")));
void cmo_write_watch_reset(void) __attribute__((visibility("hidden")));

static inline void cmo_write_watch_maybe_record(paddr_t addr, int len) {
  uint64_t filter = cmo_write_watch_filter;
  if (unlikely(filter != 0 && len > 0)) {
    uint64_t first = (uint64_t)addr >> 6;
    uint64_t last = (uint64_t)(addr + (uint64_t)(len - 1)) >> 6;
    uint64_t mask = (1ULL << (first & 63)) | (1ULL << (last & 63));
    if (unlikely((filter & mask) != 0)) {
      cmo_write_watch_record(addr, (size_t)len);
    }
  }
}

/* Track guest RAM writes to an aligned 64-byte cache line until release. */
void difftest_cmo_inval_begin(paddr_t line);
bool difftest_cmo_inval_written(paddr_t line, uint64_t *written);
void difftest_cmo_inval_release(paddr_t line);

#ifdef __cplusplus
}
#endif
#endif

#endif
