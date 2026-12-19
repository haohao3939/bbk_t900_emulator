#ifndef JIT_X64_H
#define JIT_X64_H

#include "mips32.h"

void jit_init(void);
void jit_destroy(void);
void jit_invalidate_all(void);
int  jit_run_batch(MipsCpu *cpu, int max_steps);

#endif /* JIT_X64_H */
