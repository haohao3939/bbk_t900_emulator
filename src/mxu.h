#ifndef MXU_H
#define MXU_H

#include "mips32.h"
#include <stdbool.h>
#include <stdint.h>

bool mxu_exec(MipsCpu *cpu, uint32_t inst);

#endif /* MXU_H */
