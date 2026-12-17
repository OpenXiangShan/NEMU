#ifndef __AME_MATRIX_MEMORY_H__
#define __AME_MATRIX_MEMORY_H__

#include <common.h>

#ifdef CONFIG_RV_AME
struct Decode;
void ame_transfer_matrix(uint8_t *base, uint64_t stride, int rows, int columns,
                         int msew, bool transpose, bool store, char kind, int reg);
bool scale_matrix_access(struct Decode *s, vaddr_t base, vaddr_t stride, int rows,
                         int groups, bool transpose, bool store, char kind, int reg);
#endif

#endif
