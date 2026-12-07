#ifndef NEMU_DIFFTEST_EVU_H
#define NEMU_DIFFTEST_EVU_H

#include <common.h>
#include <cpu/decode.h>

#ifdef CONFIG_CUSTOM_EVU
/*
 * The EVU has an architectural register bank independent from the regular
 * RVV bank. evu_execute models supported commands and queues their architectural
 * effects; difftest_evu_complete applies those effects in program order.
 */
bool evu_csr_address(uint32_t addr);
bool evu_permitted(void);
void evu_csr_check(uint32_t addr, bool is_write);
uint64_t evu_csr_read(uint32_t addr);
void evu_csr_write(uint32_t addr, uint64_t value);
void evu_csr_export(uint64_t *values);
void evu_csr_import(const uint64_t *values);
void evu_context_dirty(void);
/* Independent host memory-fault oracle; never populated from DUT completion data. */
int difftest_evu_inject_fault(uint64_t pc, uint8_t cause, uint64_t address, bool valid);
int difftest_evu_drain(uint8_t flags, bool exception, uint8_t cause, uint64_t pc, uint64_t tval, bool valid);
int difftest_evu_complete_v2(uint64_t pc, uint32_t instr, uint8_t flags, bool exception,
                             uint8_t cause, bool vxsat);
void evu_reset(void);
bool evu_checkpoint_is_reset(void);
#ifdef CONFIG_SHARE
size_t difftest_evu_replay_state_size(void);
int difftest_evu_replay_state_save(void *buffer, size_t bytes);
int difftest_evu_replay_state_restore(const void *buffer, size_t bytes);
#endif
void evu_execute(Decode *s, uint32_t instr, uint64_t base);
void difftest_evu_set_async(bool enable);
int difftest_evu_store(uint64_t addr, const void *data, uint64_t mask);
int difftest_evu_complete(uint64_t pc, uint32_t instr, uint8_t flags, bool exception, uint8_t cause);
int difftest_evu_pending(void);
/* Return only committed architectural state, never speculative job results. */
int difftest_evu_get_reg(uint32_t reg, void *data, size_t bytes);
uint32_t difftest_evu_reg_valid(void);
int difftest_evu_get_csr(void *data, size_t bytes);
#endif

#endif
