#include <memory/cmo_write_watch.h>

#ifdef CMO_WRITE_WATCH
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <unordered_map>

static constexpr unsigned line_size = 64;
static constexpr paddr_t line_mask = ~(paddr_t)(line_size - 1);
static std::unordered_map<paddr_t, uint64_t> pending_lines;
static uint32_t filter_refcnt[64] = {};

uint64_t cmo_write_watch_filter = 0;

static inline unsigned filter_bucket(paddr_t line) {
  return static_cast<unsigned>((line >> 6) & 63);
}

static inline uint64_t filter_bit(paddr_t line) {
  return UINT64_C(1) << filter_bucket(line);
}

void difftest_cmo_inval_begin(paddr_t line) {
  line &= line_mask;
  auto [entry, inserted] = pending_lines.emplace(line, 0);
  if (inserted) {
    const unsigned bucket = filter_bucket(line);
    if (filter_refcnt[bucket]++ == 0) {
      cmo_write_watch_filter |= UINT64_C(1) << bucket;
    }
  } else {
    entry->second = 0;
  }
}

bool difftest_cmo_inval_written(paddr_t line, uint64_t *written) {
  line &= line_mask;
  const auto entry = pending_lines.find(line);
  if (entry == pending_lines.end()) {
    return false;
  }
  if (written != nullptr) {
    *written = entry->second;
  }
  return true;
}

void difftest_cmo_inval_release(paddr_t line) {
  line &= line_mask;
  if (pending_lines.erase(line) != 0) {
    const unsigned bucket = filter_bucket(line);
    if (--filter_refcnt[bucket] == 0) {
      cmo_write_watch_filter &= ~(UINT64_C(1) << bucket);
    }
  }
}

void cmo_write_watch_record(paddr_t addr, size_t len) {
  while (len > 0) {
    const unsigned offset = addr & (line_size - 1);
    const paddr_t line = addr - offset;
    const unsigned count = static_cast<unsigned>(std::min<size_t>(len, line_size - offset));
    if ((cmo_write_watch_filter & filter_bit(line)) != 0) {
      const auto entry = pending_lines.find(line);
      if (entry != pending_lines.end()) {
        entry->second |= (UINT64_MAX >> (line_size - count)) << offset;
      }
    }
    addr += count;
    len -= count;
  }
}

void cmo_write_watch_reset(void) {
  pending_lines.clear();
  std::fill(std::begin(filter_refcnt), std::end(filter_refcnt), 0);
  cmo_write_watch_filter = 0;
}
#endif
