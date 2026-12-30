#include <common.h>
#ifdef CONFIG_RV_AME
#ifndef __RISCV64_MCOMMON_H__
#define __RISCV64_MCOMMON_H__

bool mp_enable(void);
void require_matrix(void);
void mp_set_dirty(void);

#endif
#endif // CONFIG_RV_AME
