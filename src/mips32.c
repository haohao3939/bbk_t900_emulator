#include "mips32.h"
#include "mxu.h"
#include <stdio.h>
#include <string.h>

#define CP0_INDEX    0
#define CP0_RANDOM   1
#define CP0_ENTRYLO0 2
#define CP0_ENTRYLO1 3
#define CP0_CONTEXT  4
#define CP0_PAGEMASK 5
#define CP0_WIRED    6
#define CP0_BADVADDR 8
#define CP0_COUNT    9
#define CP0_ENTRYHI  10
#define CP0_COMPARE  11
#define CP0_STATUS   12
#define CP0_CAUSE    13
#define CP0_EPC      14
#define CP0_PRID     15
#define CP0_CONFIG   16
#define CP0_ERROREPC 30

static inline uint32_t sign_ext16(uint16_t v) {
    return (uint32_t)(int32_t)(int16_t)v;
}

static inline uint32_t sign_ext8(uint8_t v) {
    return (uint32_t)(int32_t)(int8_t)v;
}

static inline uint32_t ror32(uint32_t v, uint32_t s) {
    s &= 31;
    return s ? ((v >> s) | (v << (32 - s))) : v;
}

static inline uint32_t clz32(uint32_t x) {
    if (x == 0) return 32;
    return (uint32_t)__builtin_clz(x);
}

static inline uint8_t fast_read8(MipsCpu *cpu, uint32_t vaddr, uint32_t cur_pc) {
    if (vaddr >= 0x80000000u && vaddr < 0xB0000000u) {
        uint32_t p = vaddr & 0x1FFFFFFFu;
        if (p < cpu->ram_size) return cpu->ram[p];
    }
    cpu->pc = cur_pc;
    return cpu->read8(cpu->bus, vaddr);
}

static inline uint16_t fast_read16(MipsCpu *cpu, uint32_t vaddr, uint32_t cur_pc) {
    if (vaddr >= 0x80000000u && vaddr < 0xB0000000u) {
        uint32_t p = vaddr & 0x1FFFFFFFu;
        if (p + 2 <= cpu->ram_size) {
            uint16_t v;
            memcpy(&v, cpu->ram + p, 2);
            return v;
        }
    }
    cpu->pc = cur_pc;
    return cpu->read16(cpu->bus, vaddr);
}

static inline uint32_t fast_read32(MipsCpu *cpu, uint32_t vaddr, uint32_t cur_pc) {
    if (vaddr >= 0x80000000u && vaddr < 0xB0000000u) {
        uint32_t p = vaddr & 0x1FFFFFFFu;
        if (p + 4 <= cpu->ram_size) {
            uint32_t v;
            memcpy(&v, cpu->ram + p, 4);
            return v;
        }
    }
    cpu->pc = cur_pc;
    return cpu->read32(cpu->bus, vaddr);
}

static inline void fast_write8(MipsCpu *cpu, uint32_t vaddr, uint8_t val, uint32_t cur_pc) {
    if (vaddr >= 0x80000000u && vaddr < 0xB0000000u) {
        uint32_t p = vaddr & 0x1FFFFFFFu;
        if (p < cpu->ram_size) { cpu->ram[p] = val; return; }
    }
    cpu->pc = cur_pc;
    cpu->write8(cpu->bus, vaddr, val);
}

static inline void fast_write16(MipsCpu *cpu, uint32_t vaddr, uint16_t val, uint32_t cur_pc) {
    if (vaddr >= 0x80000000u && vaddr < 0xB0000000u) {
        uint32_t p = vaddr & 0x1FFFFFFFu;
        if (p + 2 <= cpu->ram_size) { memcpy(cpu->ram + p, &val, 2); return; }
    }
    cpu->pc = cur_pc;
    cpu->write16(cpu->bus, vaddr, val);
}

static inline void fast_write32(MipsCpu *cpu, uint32_t vaddr, uint32_t val, uint32_t cur_pc) {
    if (vaddr >= 0x80000000u && vaddr < 0xB0000000u) {
        uint32_t p = vaddr & 0x1FFFFFFFu;
        if (p + 4 <= cpu->ram_size) { memcpy(cpu->ram + p, &val, 4); return; }
    }
    cpu->pc = cur_pc;
    cpu->write32(cpu->bus, vaddr, val);
}

void mips_init(MipsCpu *cpu, uint32_t entry_pc) {
    memset(cpu, 0, sizeof(*cpu));
    cpu->pc = entry_pc;
    cpu->next_pc = entry_pc + 4;
    cpu->cp0[CP0_PRID][0] = 0x0AD0024F;   /* Ingenic JZ4740 XBurst PRId */
    cpu->cp0[CP0_STATUS][0] = 0x00400000; /* BEV=1 initially */
    cpu->cp0[CP0_CONFIG][0] = 0x80000003;
}

static void mips_raise_exception(MipsCpu *cpu, uint32_t exc_code, uint32_t badvaddr) {
    uint32_t status = cpu->cp0[CP0_STATUS][0];
    uint32_t cause  = cpu->cp0[CP0_CAUSE][0];
    bool bev = (status & (1u << 22)) != 0;
    bool exl = (status & (1u << 1)) != 0;

    if (!exl) {
        if (cpu->in_delay_slot) {
            cpu->cp0[CP0_EPC][0] = cpu->pc - 4;
            cause |= (1u << 31); /* BD */
        } else {
            cpu->cp0[CP0_EPC][0] = cpu->pc;
            cause &= ~(1u << 31);
        }
    }

    cause = (cause & ~0x7Cu) | ((exc_code & 0x1Fu) << 2);
    cpu->cp0[CP0_CAUSE][0] = cause;
    cpu->cp0[CP0_STATUS][0] = status | (1u << 1); /* EXL = 1 */
    if (exc_code == 4 || exc_code == 5) {
        cpu->cp0[CP0_BADVADDR][0] = badvaddr;
    }

    uint32_t vec_base = bev ? 0xBFC00200u : 0x80000000u;
    uint32_t offset = 0x180u;
    if (exc_code == 0 && (cause & (1u << 23)) && !bev) {
        offset = 0x200u; /* Cause.IV=1 interrupt vector */
    }
    cpu->pc = vec_base + offset;
    cpu->next_pc = cpu->pc + 4;
    cpu->in_delay_slot = false;
    cpu->wait_idle = false;
}

void mips_check_interrupt(MipsCpu *cpu, uint8_t ip_lines) {
    uint32_t cause = cpu->cp0[CP0_CAUSE][0];
    cause = (cause & ~0xFC00u) | (((uint32_t)ip_lines & 0x3Fu) << 10);
    cpu->cp0[CP0_CAUSE][0] = cause;

    uint32_t status = cpu->cp0[CP0_STATUS][0];
    if ((status & 1u) && ((status & 6u) == 0)) {
        if ((cause & status & 0xFF00u) != 0) {
            mips_raise_exception(cpu, 0, 0);
        }
    }
}

int mips_run_batch(MipsCpu *cpu, int max_steps) {
    if (cpu->halted || max_steps <= 0) return 0;
    if (cpu->wait_idle) {
        cpu->cycles += (uint64_t)max_steps;
        cpu->cp0[CP0_COUNT][0] += (uint32_t)max_steps;
        return max_steps;
    }

    uint32_t pc = cpu->pc;
    uint32_t next_pc = cpu->next_pc;
    bool in_delay = cpu->in_delay_slot;
    uint32_t *g = cpu->gpr;
    const uint8_t *ram = cpu->ram;
    const uint32_t ram_size = cpu->ram_size;
    int executed = 0;

    while (executed < max_steps || in_delay) {
        uint32_t inst;
        if (pc >= 0x80000000u && pc < 0xB0000000u) {
            uint32_t p = pc & 0x1FFFFFFFu;
            if (p + 4 <= ram_size) {
                memcpy(&inst, ram + p, 4);
            } else {
                inst = cpu->read32(cpu->bus, pc);
            }
        } else {
            inst = cpu->read32(cpu->bus, pc);
        }

        uint32_t op = inst >> 26;
        if (op == 0x3Fu) {
            executed++;
            cpu->pc = pc;
            cpu->next_pc = next_pc;
            cpu->in_delay_slot = in_delay;
            cpu->cycles += (uint64_t)executed;
            cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
            if (!cpu->hle_fn || !cpu->hle_fn(cpu, inst & 0xFFFFu)) {
                cpu->halted = true;
            }
            return executed;
        }

        uint32_t rs  = (inst >> 21) & 31;
        uint32_t rt  = (inst >> 16) & 31;
        uint32_t rd  = (inst >> 11) & 31;
        uint32_t sa  = (inst >> 6) & 31;
        uint32_t fn  = inst & 63;
        uint16_t imm = (uint16_t)(inst & 0xFFFF);
        uint32_t tgt = inst & 0x03FFFFFF;
        uint32_t step_next_pc = next_pc;
        bool next_in_delay = false;

        g[0] = 0;

        switch (op) {
        case 0x00: /* SPECIAL */
            switch (fn) {
            case 0x00: g[rd] = g[rt] << sa; break; /* sll */
            case 0x02: /* srl / rotr */
                g[rd] = (rs & 1) ? ror32(g[rt], sa) : (g[rt] >> sa);
                break;
            case 0x03: g[rd] = (uint32_t)((int32_t)g[rt] >> sa); break; /* sra */
            case 0x04: g[rd] = g[rt] << (g[rs] & 31); break; /* sllv */
            case 0x06: /* srlv / rotrv */
                g[rd] = (sa & 1) ? ror32(g[rt], g[rs] & 31) : (g[rt] >> (g[rs] & 31));
                break;
            case 0x07: g[rd] = (uint32_t)((int32_t)g[rt] >> (g[rs] & 31)); break; /* srav */
            case 0x08: /* jr */
                step_next_pc = g[rs];
                next_in_delay = true;
                break;
            case 0x09: { /* jalr */
                uint32_t target = g[rs];
                g[rd] = pc + 8;
                step_next_pc = target;
                next_in_delay = true;
                break;
            }
            case 0x0A: if (g[rt] == 0) g[rd] = g[rs]; break; /* movz */
            case 0x0B: if (g[rt] != 0) g[rd] = g[rs]; break; /* movn */
            case 0x0C: /* syscall */
                executed++;
                cpu->pc = pc; cpu->in_delay_slot = in_delay;
                cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
                mips_raise_exception(cpu, 8, 0);
                return executed;
            case 0x0D: /* break */
                executed++;
                cpu->pc = pc; cpu->in_delay_slot = in_delay;
                cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
                mips_raise_exception(cpu, 9, 0);
                return executed;
            case 0x0F: break; /* sync */
            case 0x10: g[rd] = cpu->hi; break; /* mfhi */
            case 0x11: cpu->hi = g[rs]; break; /* mthi */
            case 0x12: g[rd] = cpu->lo; break; /* mflo */
            case 0x13: cpu->lo = g[rs]; break; /* mtlo */
            case 0x18: { /* mult */
                int64_t p = (int64_t)(int32_t)g[rs] * (int64_t)(int32_t)g[rt];
                cpu->lo = (uint32_t)p;
                cpu->hi = (uint32_t)(p >> 32);
                break;
            }
            case 0x19: { /* multu */
                uint64_t p = (uint64_t)g[rs] * (uint64_t)g[rt];
                cpu->lo = (uint32_t)p;
                cpu->hi = (uint32_t)(p >> 32);
                break;
            }
            case 0x1A: /* div */
                if (g[rt] != 0) {
                    int32_t a = (int32_t)g[rs], b = (int32_t)g[rt];
                    if (a == INT32_MIN && b == -1) { cpu->lo = (uint32_t)INT32_MIN; cpu->hi = 0; }
                    else { cpu->lo = (uint32_t)(a / b); cpu->hi = (uint32_t)(a % b); }
                }
                break;
            case 0x1B: /* divu */
                if (g[rt] != 0) {
                    cpu->lo = g[rs] / g[rt];
                    cpu->hi = g[rs] % g[rt];
                }
                break;
            case 0x20: /* add */
            case 0x21: g[rd] = g[rs] + g[rt]; break; /* addu */
            case 0x22: /* sub */
            case 0x23: g[rd] = g[rs] - g[rt]; break; /* subu */
            case 0x24: g[rd] = g[rs] & g[rt]; break; /* and */
            case 0x25: g[rd] = g[rs] | g[rt]; break; /* or */
            case 0x26: g[rd] = g[rs] ^ g[rt]; break; /* xor */
            case 0x27: g[rd] = ~(g[rs] | g[rt]); break; /* nor */
            case 0x2A: g[rd] = ((int32_t)g[rs] < (int32_t)g[rt]) ? 1u : 0u; break; /* slt */
            case 0x2B: g[rd] = (g[rs] < g[rt]) ? 1u : 0u; break; /* sltu */
            case 0x30: if ((int32_t)g[rs] >= (int32_t)g[rt]) { executed++; cpu->pc = pc; cpu->in_delay_slot = in_delay; cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed; mips_raise_exception(cpu, 13, 0); return executed; } break; /* tge */
            case 0x31: if (g[rs] >= g[rt]) { executed++; cpu->pc = pc; cpu->in_delay_slot = in_delay; cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed; mips_raise_exception(cpu, 13, 0); return executed; } break; /* tgeu */
            case 0x32: if ((int32_t)g[rs] < (int32_t)g[rt]) { executed++; cpu->pc = pc; cpu->in_delay_slot = in_delay; cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed; mips_raise_exception(cpu, 13, 0); return executed; } break; /* tlt */
            case 0x33: if (g[rs] < g[rt]) { executed++; cpu->pc = pc; cpu->in_delay_slot = in_delay; cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed; mips_raise_exception(cpu, 13, 0); return executed; } break; /* tltu */
            case 0x34: if (g[rs] == g[rt]) { executed++; cpu->pc = pc; cpu->in_delay_slot = in_delay; cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed; mips_raise_exception(cpu, 13, 0); return executed; } break; /* teq */
            case 0x36: if (g[rs] != g[rt]) { executed++; cpu->pc = pc; cpu->in_delay_slot = in_delay; cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed; mips_raise_exception(cpu, 13, 0); return executed; } break; /* tne */
            default:
                fprintf(stderr, "[MIPS] Unimplemented SPECIAL fn=0x%02X inst=0x%08X @ 0x%08X\n", fn, inst, pc);
                cpu->pc = pc; cpu->next_pc = next_pc; cpu->in_delay_slot = in_delay;
                cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
                cpu->halted = true;
                return executed;
            }
            break;

        case 0x01: { /* REGIMM */
            int32_t s = (int32_t)g[rs];
            uint32_t btarget = pc + 4 + (sign_ext16(imm) << 2);
            switch (rt) {
            case 0x00: if (s < 0)  { step_next_pc = btarget; next_in_delay = true; } break; /* bltz */
            case 0x01: if (s >= 0) { step_next_pc = btarget; next_in_delay = true; } break; /* bgez */
            case 0x02: if (s < 0)  { step_next_pc = btarget; next_in_delay = true; } else { step_next_pc = pc + 8; } break; /* bltzl */
            case 0x03: if (s >= 0) { step_next_pc = btarget; next_in_delay = true; } else { step_next_pc = pc + 8; } break; /* bgezl */
            case 0x10: g[31] = pc + 8; if (s < 0)  { step_next_pc = btarget; next_in_delay = true; } break; /* bltzal */
            case 0x11: g[31] = pc + 8; if (s >= 0) { step_next_pc = btarget; next_in_delay = true; } break; /* bgezal */
            case 0x12: g[31] = pc + 8; if (s < 0)  { step_next_pc = btarget; next_in_delay = true; } else { step_next_pc = pc + 8; } break;
            case 0x13: g[31] = pc + 8; if (s >= 0) { step_next_pc = btarget; next_in_delay = true; } else { step_next_pc = pc + 8; } break;
            default:
                fprintf(stderr, "[MIPS] Unimplemented REGIMM rt=0x%02X inst=0x%08X @ 0x%08X\n", rt, inst, pc);
                cpu->pc = pc; cpu->next_pc = next_pc; cpu->in_delay_slot = in_delay;
                cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
                cpu->halted = true;
                return executed;
            }
            break;
        }

        case 0x02: /* j */
            step_next_pc = ((pc + 4) & 0xF0000000u) | (tgt << 2);
            next_in_delay = true;
            break;

        case 0x03: /* jal */
            g[31] = pc + 8;
            step_next_pc = ((pc + 4) & 0xF0000000u) | (tgt << 2);
            next_in_delay = true;
            break;

        case 0x04: /* beq */
            if (g[rs] == g[rt]) { step_next_pc = pc + 4 + (sign_ext16(imm) << 2); next_in_delay = true; }
            break;
        case 0x05: /* bne */
            if (g[rs] != g[rt]) { step_next_pc = pc + 4 + (sign_ext16(imm) << 2); next_in_delay = true; }
            break;
        case 0x06: /* blez */
            if ((int32_t)g[rs] <= 0) { step_next_pc = pc + 4 + (sign_ext16(imm) << 2); next_in_delay = true; }
            break;
        case 0x07: /* bgtz */
            if ((int32_t)g[rs] > 0) { step_next_pc = pc + 4 + (sign_ext16(imm) << 2); next_in_delay = true; }
            break;

        case 0x08: /* addi */
        case 0x09: g[rt] = g[rs] + sign_ext16(imm); break; /* addiu */
        case 0x0A: g[rt] = ((int32_t)g[rs] < (int32_t)sign_ext16(imm)) ? 1u : 0u; break; /* slti */
        case 0x0B: g[rt] = (g[rs] < sign_ext16(imm)) ? 1u : 0u; break; /* sltiu */
        case 0x0C: g[rt] = g[rs] & imm; break; /* andi */
        case 0x0D: g[rt] = g[rs] | imm; break; /* ori */
        case 0x0E: g[rt] = g[rs] ^ imm; break; /* xori */
        case 0x0F: g[rt] = (uint32_t)imm << 16; break; /* lui */

        case 0x10: /* COP0 */
            if ((inst & 0x02000000u) == 0) {
                uint32_t sel = inst & 7;
                if (rs == 0x00) { /* mfc0 */
                    g[rt] = cpu->cp0[rd][sel];
                } else if (rs == 0x04) { /* mtc0 */
                    if (rd == CP0_CAUSE) {
                        cpu->cp0[CP0_CAUSE][0] = (cpu->cp0[CP0_CAUSE][0] & ~0x00800300u) | (g[rt] & 0x00800300u);
                    } else {
                        cpu->cp0[rd][sel] = g[rt];
                    }
                } else if (rs == 0x0B) { /* mfmc0 (di/ei) */
                    uint32_t st = cpu->cp0[CP0_STATUS][0];
                    g[rt] = st;
                    if (inst & (1u << 5)) cpu->cp0[CP0_STATUS][0] = st | 1u;
                    else cpu->cp0[CP0_STATUS][0] = st & ~1u;
                } else {
                    fprintf(stderr, "[MIPS] Unimplemented COP0 rs=0x%02X inst=0x%08X @ 0x%08X\n", rs, inst, pc);
                    cpu->pc = pc; cpu->next_pc = next_pc; cpu->in_delay_slot = in_delay;
                    cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
                    cpu->halted = true;
                    return executed;
                }
            } else {
                switch (fn) {
                case 0x01: case 0x02: case 0x06: case 0x08: break; /* tlbr/tlbwi/tlbwr/tlbp */
                case 0x18: { /* eret */
                    uint32_t st = cpu->cp0[CP0_STATUS][0];
                    if (st & (1u << 2)) {
                        cpu->cp0[CP0_STATUS][0] = st & ~(1u << 2);
                        pc = cpu->cp0[CP0_ERROREPC][0];
                    } else {
                        cpu->cp0[CP0_STATUS][0] = st & ~(1u << 1);
                        pc = cpu->cp0[CP0_EPC][0];
                    }
                    next_pc = pc + 4;
                    in_delay = false;
                    cpu->ll_bit = 0;
                    executed++;
                    goto next_iter_direct;
                }
                case 0x20: /* wait */
                    cpu->wait_idle = true;
                    executed++;
                    cpu->pc = pc + 4;
                    cpu->next_pc = pc + 8;
                    cpu->in_delay_slot = false;
                    cpu->cycles += (uint64_t)executed;
                    cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
                    return executed;
                default:
                    fprintf(stderr, "[MIPS] Unimplemented COP0 CO fn=0x%02X inst=0x%08X @ 0x%08X\n", fn, inst, pc);
                    cpu->pc = pc; cpu->next_pc = next_pc; cpu->in_delay_slot = in_delay;
                    cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
                    cpu->halted = true;
                    return executed;
                }
            }
            break;

        case 0x14: /* beql */
            if (g[rs] == g[rt]) { step_next_pc = pc + 4 + (sign_ext16(imm) << 2); next_in_delay = true; }
            else { step_next_pc = pc + 8; }
            break;
        case 0x15: /* bnel */
            if (g[rs] != g[rt]) { step_next_pc = pc + 4 + (sign_ext16(imm) << 2); next_in_delay = true; }
            else { step_next_pc = pc + 8; }
            break;
        case 0x16: /* blezl */
            if ((int32_t)g[rs] <= 0) { step_next_pc = pc + 4 + (sign_ext16(imm) << 2); next_in_delay = true; }
            else { step_next_pc = pc + 8; }
            break;
        case 0x17: /* bgtzl */
            if ((int32_t)g[rs] > 0) { step_next_pc = pc + 4 + (sign_ext16(imm) << 2); next_in_delay = true; }
            else { step_next_pc = pc + 8; }
            break;

        case 0x1C: /* SPECIAL2 */
            switch (fn) {
            case 0x00: { /* madd / S32MADD */
                if ((inst & 0x0000C000u) == 0x00008000u) { mxu_exec(cpu, inst); break; }
                int64_t acc = ((int64_t)(int32_t)cpu->hi << 32) | cpu->lo;
                acc += (int64_t)(int32_t)g[rs] * (int64_t)(int32_t)g[rt];
                cpu->lo = (uint32_t)acc; cpu->hi = (uint32_t)(acc >> 32);
                break;
            }
            case 0x01: { /* maddu / S32MADDU */
                if ((inst & 0x0000C000u) == 0x00008000u) { mxu_exec(cpu, inst); break; }
                uint64_t acc = ((uint64_t)cpu->hi << 32) | cpu->lo;
                acc += (uint64_t)g[rs] * (uint64_t)g[rt];
                cpu->lo = (uint32_t)acc; cpu->hi = (uint32_t)(acc >> 32);
                break;
            }
            case 0x02: g[rd] = (uint32_t)((int32_t)g[rs] * (int32_t)g[rt]); break; /* mul */
            case 0x04: { /* msub / S32MSUB */
                if ((inst & 0x0000C000u) == 0x00008000u) { mxu_exec(cpu, inst); break; }
                int64_t acc = ((int64_t)(int32_t)cpu->hi << 32) | cpu->lo;
                acc -= (int64_t)(int32_t)g[rs] * (int64_t)(int32_t)g[rt];
                cpu->lo = (uint32_t)acc; cpu->hi = (uint32_t)(acc >> 32);
                break;
            }
            case 0x05: { /* msubu / S32MSUBU */
                if ((inst & 0x0000C000u) == 0x00008000u) { mxu_exec(cpu, inst); break; }
                uint64_t acc = ((uint64_t)cpu->hi << 32) | cpu->lo;
                acc -= (uint64_t)g[rs] * (uint64_t)g[rt];
                cpu->lo = (uint32_t)acc; cpu->hi = (uint32_t)(acc >> 32);
                break;
            }
            case 0x20: g[rd] = clz32(g[rs]); break; /* clz */
            case 0x21: g[rd] = clz32(~g[rs]); break; /* clo */
            default:
                if (mxu_exec(cpu, inst)) break;
                fprintf(stderr, "[MIPS] Unimplemented SPECIAL2 fn=0x%02X inst=0x%08X @ 0x%08X\n", fn, inst, pc);
                cpu->pc = pc; cpu->next_pc = next_pc; cpu->in_delay_slot = in_delay;
                cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
                cpu->halted = true;
                return executed;
            }
            break;

        case 0x1F: /* SPECIAL3 */
            if (fn == 0x00) { /* ext */
                uint32_t pos = sa, size = rd + 1;
                uint32_t mask = (size == 32) ? 0xFFFFFFFFu : ((1u << size) - 1u);
                g[rt] = (g[rs] >> pos) & mask;
            } else if (fn == 0x04) { /* ins */
                uint32_t pos = sa, msb = rd, size = msb - pos + 1;
                uint32_t mask = (size == 32) ? 0xFFFFFFFFu : ((1u << size) - 1u);
                g[rt] = (g[rt] & ~(mask << pos)) | ((g[rs] & mask) << pos);
            } else if (fn == 0x20) {
                if (sa == 0x10) g[rd] = sign_ext8((uint8_t)g[rt]); /* seb */
                else if (sa == 0x18) g[rd] = sign_ext16((uint16_t)g[rt]); /* seh */
                else if (sa == 0x02) { /* wsbh */
                    uint32_t v = g[rt];
                    g[rd] = ((v & 0x00FF00FFu) << 8) | ((v & 0xFF00FF00u) >> 8);
                } else {
                    fprintf(stderr, "[MIPS] Unimplemented BSHFL sa=0x%02X @ 0x%08X\n", sa, pc);
                    cpu->pc = pc; cpu->next_pc = next_pc; cpu->in_delay_slot = in_delay;
                    cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
                    cpu->halted = true; return executed;
                }
            } else {
                fprintf(stderr, "[MIPS] Unimplemented SPECIAL3 fn=0x%02X @ 0x%08X\n", fn, pc);
                cpu->pc = pc; cpu->next_pc = next_pc; cpu->in_delay_slot = in_delay;
                cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
                cpu->halted = true; return executed;
            }
            break;

        case 0x20: g[rt] = sign_ext8(fast_read8(cpu, g[rs] + sign_ext16(imm), pc)); break; /* lb */
        case 0x21: g[rt] = sign_ext16(fast_read16(cpu, g[rs] + sign_ext16(imm), pc)); break; /* lh */
        case 0x22: { /* lwl */
            uint32_t addr = g[rs] + sign_ext16(imm);
            uint32_t w = fast_read32(cpu, addr & ~3u, pc);
            uint32_t s = (3 - (addr & 3)) * 8;
            uint32_t m = 0xFFFFFFFFu << s;
            g[rt] = (g[rt] & ~m) | (w << s);
            break;
        }
        case 0x23: g[rt] = fast_read32(cpu, g[rs] + sign_ext16(imm), pc); break; /* lw */
        case 0x24: g[rt] = fast_read8(cpu, g[rs] + sign_ext16(imm), pc); break; /* lbu */
        case 0x25: g[rt] = fast_read16(cpu, g[rs] + sign_ext16(imm), pc); break; /* lhu */
        case 0x26: { /* lwr */
            uint32_t addr = g[rs] + sign_ext16(imm);
            uint32_t w = fast_read32(cpu, addr & ~3u, pc);
            uint32_t s = (addr & 3) * 8;
            uint32_t m = 0xFFFFFFFFu >> s;
            g[rt] = (g[rt] & ~m) | (w >> s);
            break;
        }
        case 0x28: fast_write8(cpu, g[rs] + sign_ext16(imm), (uint8_t)g[rt], pc); break; /* sb */
        case 0x29: fast_write16(cpu, g[rs] + sign_ext16(imm), (uint16_t)g[rt], pc); break; /* sh */
        case 0x2A: { /* swl */
            uint32_t addr = g[rs] + sign_ext16(imm);
            uint32_t aligned = addr & ~3u;
            uint32_t w = fast_read32(cpu, aligned, pc);
            uint32_t s = (3 - (addr & 3)) * 8;
            uint32_t m = 0xFFFFFFFFu >> s;
            fast_write32(cpu, aligned, (w & ~m) | (g[rt] >> s), pc);
            break;
        }
        case 0x2B: fast_write32(cpu, g[rs] + sign_ext16(imm), g[rt], pc); break; /* sw */
        case 0x2E: { /* swr */
            uint32_t addr = g[rs] + sign_ext16(imm);
            uint32_t aligned = addr & ~3u;
            uint32_t w = fast_read32(cpu, aligned, pc);
            uint32_t s = (addr & 3) * 8;
            uint32_t m = 0xFFFFFFFFu << s;
            fast_write32(cpu, aligned, (w & ~m) | (g[rt] << s), pc);
            break;
        }
        case 0x2F: break; /* cache */
        case 0x30: /* ll */
            g[rt] = fast_read32(cpu, g[rs] + sign_ext16(imm), pc);
            cpu->ll_bit = 1;
            break;
        case 0x33: break; /* pref */
        case 0x38: /* sc */
            if (cpu->ll_bit) {
                fast_write32(cpu, g[rs] + sign_ext16(imm), g[rt], pc);
                g[rt] = 1;
            } else {
                g[rt] = 0;
            }
            cpu->ll_bit = 0;
            break;

        default:
            fprintf(stderr, "[MIPS] Unimplemented opcode 0x%02X inst=0x%08X @ 0x%08X\n", op, inst, pc);
            cpu->pc = pc; cpu->next_pc = next_pc; cpu->in_delay_slot = in_delay;
            cpu->cycles += (uint64_t)executed; cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
            cpu->halted = true;
            return executed;
        }

        g[0] = 0;
        if (next_in_delay) {
            pc = pc + 4;
            next_pc = step_next_pc;
        } else {
            pc = step_next_pc;
            next_pc = step_next_pc + 4;
        }
        in_delay = next_in_delay;
        executed++;
        next_iter_direct:;
    }

    cpu->pc = pc;
    cpu->next_pc = next_pc;
    cpu->in_delay_slot = in_delay;
    cpu->cycles += (uint64_t)executed;
    cpu->cp0[CP0_COUNT][0] += (uint32_t)executed;
    return executed;
}

void mips_step(MipsCpu *cpu) {
    mips_run_batch(cpu, 1);
}
