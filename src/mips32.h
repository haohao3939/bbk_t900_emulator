#ifndef MIPS32_H
#define MIPS32_H

#include <stdbool.h>
#include <stdint.h>

typedef uint8_t  (*MipsRead8Fn)(void *bus, uint32_t vaddr);
typedef uint16_t (*MipsRead16Fn)(void *bus, uint32_t vaddr);
typedef uint32_t (*MipsRead32Fn)(void *bus, uint32_t vaddr);
typedef void     (*MipsWrite8Fn)(void *bus, uint32_t vaddr, uint8_t val);
typedef void     (*MipsWrite16Fn)(void *bus, uint32_t vaddr, uint16_t val);
typedef void     (*MipsWrite32Fn)(void *bus, uint32_t vaddr, uint32_t val);

typedef struct MipsCpu MipsCpu;
typedef bool (*MipsHleFn)(MipsCpu *cpu, uint32_t id);

struct MipsCpu {
    uint32_t gpr[32];
    uint32_t hi;
    uint32_t lo;
    uint32_t mxu[17]; /* mxu[0]=0, mxu[1..15]=XR1..XR15, mxu[16]=MXU_CR */
    uint32_t pc;
    uint32_t next_pc;
    uint32_t cp0[32][8];

    bool in_delay_slot;
    bool halted;
    bool wait_idle;
    uint32_t ll_bit;
    uint64_t cycles;

    uint8_t *ram;
    uint32_t ram_size;
    void *bus;
    MipsHleFn     hle_fn;
    MipsRead8Fn   read8;
    MipsRead16Fn  read16;
    MipsRead32Fn  read32;
    MipsWrite8Fn  write8;
    MipsWrite16Fn write16;
    MipsWrite32Fn write32;
};

void mips_init(MipsCpu *cpu, uint32_t entry_pc);
void mips_step(MipsCpu *cpu);
int  mips_run_batch(MipsCpu *cpu, int max_steps);
void mips_check_interrupt(MipsCpu *cpu, uint8_t ip_lines);

#endif /* MIPS32_H */
