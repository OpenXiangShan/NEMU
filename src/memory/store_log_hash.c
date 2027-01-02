/***************************************************************************************
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
*
* NEMU is licensed under Mulan PSL v2.
* You may obtain a copy of Mulan PSL v2 at:
*          http://license.coscl.org.cn/MulanPSL2
***************************************************************************************/

#include <memory/store_log_hash.h>

#ifdef CONFIG_STORE_LOG_HASH
#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

// Fixed-width records avoid struct padding; batch updates amortize XXH3 calls.
#define STORE_HASH_RECORD_BYTES 17
#define STORE_HASH_BATCH_RECORDS 256

typedef struct {
  XXH3_state_t state;
  uint64_t count;
  uint8_t pending[STORE_HASH_BATCH_RECORDS * STORE_HASH_RECORD_BYTES];
} StoreLogHash;

static StoreLogHash boundary_hash;
static bool hash_enabled = true;
#ifdef CONFIG_STORE_LOG
static StoreLogHash rollback_hash;
#endif

void store_log_hash_reset(void) {
  XXH3_128bits_reset(&boundary_hash.state);
  boundary_hash.count = 0;
  IFDEF(CONFIG_STORE_LOG, rollback_hash = boundary_hash);
}

void store_log_hash_set_enabled(bool enabled) {
  hash_enabled = enabled;
}

bool store_log_hash_enabled(void) {
  return hash_enabled;
}

static inline void write_record(uint8_t *record, uint64_t addr, uint64_t data, uint8_t mask) {
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  addr = __builtin_bswap64(addr);
  data = __builtin_bswap64(data);
#endif
  __builtin_memcpy(record, &addr, sizeof(addr));
  __builtin_memcpy(record + sizeof(addr), &data, sizeof(data));
  record[16] = mask;
}

static inline void flush_records(void) {
  XXH3_128bits_update(&boundary_hash.state, boundary_hash.pending, sizeof(boundary_hash.pending));
}

void store_log_hash_update(uint64_t addr, uint64_t data, uint8_t mask) {
  if (!hash_enabled) return;
  uint8_t *record = boundary_hash.pending +
                    (boundary_hash.count % STORE_HASH_BATCH_RECORDS) * STORE_HASH_RECORD_BYTES;
  write_record(record, addr, data, mask);
  if (++boundary_hash.count % STORE_HASH_BATCH_RECORDS == 0) flush_records();
}

static inline __attribute__((always_inline))
void append_unit(uint64_t addr, const uint8_t *src, unsigned count, unsigned width) {
  while (count) {
    unsigned used = boundary_hash.count % STORE_HASH_BATCH_RECORDS;
    unsigned room = STORE_HASH_BATCH_RECORDS - used;
    unsigned n = count < room ? count : room;
    uint8_t *record = boundary_hash.pending + used * STORE_HASH_RECORD_BYTES;
    for (unsigned i = 0; i < n; ++i) {
      uint64_t data = 0;
      __builtin_memcpy(&data, src, width);
      unsigned offset = addr & 7;
      write_record(record, addr - offset, data << (8 * offset),
                   ((1u << width) - 1) << offset);
      record += STORE_HASH_RECORD_BYTES;
      addr += width;
      src += width;
    }
    boundary_hash.count += n;
    if (n == room) flush_records();
    count -= n;
  }
}

/* Caller must pass width in {1,2,4,8} and addr aligned to width (each element stays within an 8B record). */
void store_log_hash_update_unit(uint64_t addr, const uint8_t *src, unsigned count, unsigned width) {
  if (!hash_enabled) return;
  assert(width == 1 || width == 2 || width == 4 || width == 8);
  assert((addr & (width - 1)) == 0);
  switch (width) {
    case 1: append_unit(addr, src, count, 1); break;
    case 2: append_unit(addr, src, count, 2); break;
    case 4: append_unit(addr, src, count, 4); break;
    case 8: append_unit(addr, src, count, 8); break;
  }
}

#ifdef CONFIG_RISCV_JIT
uint8_t *store_log_hash_fast_begin(uint8_t **end_out) {
  if (!hash_enabled) {
    *end_out = NULL;
    return NULL;
  }
  unsigned used = boundary_hash.count % STORE_HASH_BATCH_RECORDS;
  *end_out = boundary_hash.pending + STORE_HASH_BATCH_RECORDS * STORE_HASH_RECORD_BYTES;
  return boundary_hash.pending + used * STORE_HASH_RECORD_BYTES;
}

void store_log_hash_fast_commit(uint8_t *cur) {
  uint8_t *base = boundary_hash.pending;
  uint8_t *end = base + STORE_HASH_BATCH_RECORDS * STORE_HASH_RECORD_BYTES;
  if (cur < base || cur > end) return;
  size_t bytes = (size_t)(cur - base);
  unsigned used = (unsigned)(bytes / STORE_HASH_RECORD_BYTES);
  assert(bytes == (size_t)used * STORE_HASH_RECORD_BYTES);
  uint64_t batch_base = boundary_hash.count & ~(uint64_t)(STORE_HASH_BATCH_RECORDS - 1);
  boundary_hash.count = batch_base + used;
  if (used == STORE_HASH_BATCH_RECORDS) {
    XXH3_128bits_update(&boundary_hash.state, boundary_hash.pending, sizeof(boundary_hash.pending));
  }
}

uint8_t *store_log_hash_fast_flush_and_append(uint8_t *cur, uint64_t addr, uint64_t data, int len) {
  store_log_hash_fast_commit(cur);
  if (!hash_enabled) return NULL;
  store_record_t records[2];
  unsigned count = store_record_split(addr, data, len, records);
  for (unsigned i = 0; i < count; ++i) {
    store_log_hash_update(records[i].addr, records[i].data, records[i].mask);
  }
  unsigned used = boundary_hash.count % STORE_HASH_BATCH_RECORDS;
  return boundary_hash.pending + used * STORE_HASH_RECORD_BYTES;
}
#endif

void store_log_hash(uint64_t *lo, uint64_t *hi, uint64_t *count) {
  // Query a copy so the pending tail remains valid for later writes or forks.
  XXH3_state_t state;
  XXH3_copyState(&state, &boundary_hash.state);
  XXH3_128bits_update(&state, boundary_hash.pending,
                      (boundary_hash.count % STORE_HASH_BATCH_RECORDS) * STORE_HASH_RECORD_BYTES);
  XXH128_hash_t hash = XXH3_128bits_digest(&state);
  *lo = hash.low64;
  *hi = hash.high64;
  *count = boundary_hash.count;
}

#ifdef CONFIG_STORE_LOG
void store_log_hash_checkpoint(void) {
  rollback_hash = boundary_hash;
}

void store_log_hash_restore(void) {
  boundary_hash = rollback_hash;
}
#endif
#endif
