#ifndef __AME_MSTORE_QUEUE_WRAPPER_H__
#define __AME_MSTORE_QUEUE_WRAPPER_H__

#include <common.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_AME_MEM_ACCESS_CHECK
#include <isa-def.h>

typedef struct {
  uint64_t base_vaddr;
  uint64_t stride;
  uint64_t pc;
  uint32_t row;
  uint32_t column;
  uint32_t msew;
  bool     transpose;

  bool     valid[MSYNC];
  uint64_t mrelease[MSYNC];
} mstore_info_t;

void mstore_queue_reset();
void mstore_queue_push(mstore_info_t mstore_info);
void mstore_queue_pop();
mstore_info_t mstore_queue_front();
mstore_info_t mstore_queue_back();
size_t mstore_queue_size();
bool mstore_queue_empty();

void mstore_queue_emplace(uint64_t base_addr, uint64_t stride,
                          uint32_t row, uint32_t column, uint32_t msew,
                          bool transpose);

void mstore_queue_update_mrelease(uint8_t msync_idx, uint64_t msync_value);

void mstore_queue_update_acquire(uint8_t sync_idx, uint64_t threshold);

bool mstore_queue_check_addr_conflict(uint64_t addr, int len);

void mstore_queue_check_vec_addr_conflict(
    uint64_t start_addr, const uint8_t *masks,
    uint64_t element_count, int element_width);
#endif // CONFIG_AME_MEM_ACCESS_CHECK

#ifdef __cplusplus
}
#endif

#endif // __AME_MSTORE_QUEUE_WRAPPER_H__
