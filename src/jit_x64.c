#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "jit_x64.h"
#include "mxu.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JIT_CODE_SIZE   (16u * 1024u * 1024u)
#define JIT_TABLE_BITS  16u
#define JIT_TABLE_SIZE  (1u << JIT_TABLE_BITS)
#define JIT_TABLE_MASK  (JIT_TABLE_SIZE - 1u)
#define JIT_MAX_INSNS   128

typedef struct {
    uint32_t pc;
    uint32_t pad;
    void    *code;
} JitEntry;

typedef int (*JitEnterFn)(MipsCpu *cpu, int budget, JitEntry *table, void *entry_code);

static uint8_t   *g_code = NULL;
static size_t     g_code_pos = 0;
static size_t     g_code_base = 0;
static JitEntry  *g_table = NULL;
static JitEnterFn g_jit_enter = NULL;
static uint8_t   *g_jit_dispatch = NULL;
static uint8_t   *g_jit_exit = NULL;

/* ---------- Minimal x86-64 emitter ---------- */

typedef struct {
    uint8_t *buf;
    size_t   pos;
    size_t   cap;
    bool     oom;
} Emit;

static inline void e8(Emit *e, uint8_t v) {
    if (e->pos + 1 <= e->cap) e->buf[e->pos++] = v;
    else e->oom = true;
}
static inline void e16(Emit *e, uint16_t v) {
    if (e->pos + 2 <= e->cap) { memcpy(e->buf + e->pos, &v, 2); e->pos += 2; }
    else e->oom = true;
}
static inline void e32(Emit *e, uint32_t v) {
    if (e->pos + 4 <= e->cap) { memcpy(e->buf + e->pos, &v, 4); e->pos += 4; }
    else e->oom = true;
}
static inline void e64(Emit *e, uint64_t v) {
    if (e->pos + 8 <= e->cap) { memcpy(e->buf + e->pos, &v, 8); e->pos += 8; }
    else e->oom = true;
}

static inline void patch32(Emit *e, size_t at, int32_t rel) {
    if (!e->oom) memcpy(e->buf + at, &rel, 4);
}
static inline void patch8(Emit *e, size_t at, int8_t rel) {
    if (!e->oom) e->buf[at] = (uint8_t)rel;
}

/* Load cpu->gpr[reg] into x86 32-bit reg (0=eax,1=ecx,2=edx,5=ebp) */
static inline void emit_load_gpr(Emit *e, int xreg, uint32_t mreg) {
    if (mreg == 0) {
        /* xor xreg, xreg */
        e8(e, 0x31); e8(e, (uint8_t)(0xC0 | (xreg << 3) | xreg));
    } else {
        /* mov xreg, [rbx + mreg*4] */
        e8(e, 0x8B); e8(e, (uint8_t)(0x43 | (xreg << 3))); e8(e, (uint8_t)(mreg * 4));
    }
}

/* Store x86 32-bit reg (0=eax,1=ecx,2=edx) into cpu->gpr[reg] */
static inline void emit_store_gpr(Emit *e, uint32_t mreg, int xreg) {
    if (mreg == 0) return;
    /* mov [rbx + mreg*4], xreg */
    e8(e, 0x89); e8(e, (uint8_t)(0x43 | (xreg << 3))); e8(e, (uint8_t)(mreg * 4));
}

/* Store imm32 into cpu->gpr[reg] */
static inline void emit_store_gpr_imm(Emit *e, uint32_t mreg, uint32_t imm) {
    if (mreg == 0) return;
    /* mov dword ptr [rbx + mreg*4], imm32 */
    e8(e, 0xC7); e8(e, 0x43); e8(e, (uint8_t)(mreg * 4)); e32(e, imm);
}

/* mov eax, [rbx + disp32] */
static inline void emit_load_cpu32(Emit *e, int xreg, size_t off) {
    e8(e, 0x8B); e8(e, (uint8_t)(0x83 | (xreg << 3))); e32(e, (uint32_t)off);
}
/* mov [rbx + disp32], xreg */
static inline void emit_store_cpu32(Emit *e, size_t off, int xreg) {
    e8(e, 0x89); e8(e, (uint8_t)(0x83 | (xreg << 3))); e32(e, (uint32_t)off);
}

/* mov eax, imm32 */
static inline void emit_mov_r32_imm(Emit *e, int xreg, uint32_t imm) {
    if (imm == 0) {
        e8(e, 0x31); e8(e, (uint8_t)(0xC0 | (xreg << 3) | xreg));
    } else {
        e8(e, (uint8_t)(0xB8 + xreg)); e32(e, imm);
    }
}

/* call C helper (64-bit absolute address in RAX) */
static inline void emit_call_abs(Emit *e, void *fn) {
    e8(e, 0x48); e8(e, 0xB8); e64(e, (uint64_t)(uintptr_t)fn); /* mov rax, fn */
    e8(e, 0xFF); e8(e, 0xD0);                                   /* call rax */
}

/* ---------- C helpers for slow/rare ops ---------- */

static uint32_t helper_read8_s(MipsCpu *cpu, uint32_t vaddr, uint32_t cur_pc) {
    cpu->pc = cur_pc;
    return (uint32_t)(int32_t)(int8_t)cpu->read8(cpu->bus, vaddr);
}
static uint32_t helper_read8_u(MipsCpu *cpu, uint32_t vaddr, uint32_t cur_pc) {
    cpu->pc = cur_pc;
    return (uint32_t)cpu->read8(cpu->bus, vaddr);
}
static uint32_t helper_read16_s(MipsCpu *cpu, uint32_t vaddr, uint32_t cur_pc) {
    cpu->pc = cur_pc;
    return (uint32_t)(int32_t)(int16_t)cpu->read16(cpu->bus, vaddr);
}
static uint32_t helper_read16_u(MipsCpu *cpu, uint32_t vaddr, uint32_t cur_pc) {
    cpu->pc = cur_pc;
    return (uint32_t)cpu->read16(cpu->bus, vaddr);
}
static uint32_t helper_read32(MipsCpu *cpu, uint32_t vaddr, uint32_t cur_pc) {
    cpu->pc = cur_pc;
    return cpu->read32(cpu->bus, vaddr);
}
static void helper_write8(MipsCpu *cpu, uint32_t vaddr, uint32_t val, uint32_t cur_pc) {
    cpu->pc = cur_pc;
    cpu->write8(cpu->bus, vaddr, (uint8_t)val);
}
static void helper_write16(MipsCpu *cpu, uint32_t vaddr, uint32_t val, uint32_t cur_pc) {
    cpu->pc = cur_pc;
    cpu->write16(cpu->bus, vaddr, (uint16_t)val);
}
static void helper_write32(MipsCpu *cpu, uint32_t vaddr, uint32_t val, uint32_t cur_pc) {
    cpu->pc = cur_pc;
    cpu->write32(cpu->bus, vaddr, val);
}

static void helper_lwl(MipsCpu *cpu, uint32_t rt, uint32_t addr, uint32_t cur_pc) {
    if (rt == 0) return;
    uint32_t w;
    uint32_t aligned = addr & ~3u;
    if ((aligned & 0xDE000000u) == 0x80000000u) {
        memcpy(&w, cpu->ram + (aligned & 0x01FFFFFFu), 4);
    } else {
        cpu->pc = cur_pc;
        w = cpu->read32(cpu->bus, aligned);
    }
    uint32_t s = (3u - (addr & 3u)) * 8u;
    uint32_t m = 0xFFFFFFFFu << s;
    cpu->gpr[rt] = (cpu->gpr[rt] & ~m) | (w << s);
}

static void helper_lwr(MipsCpu *cpu, uint32_t rt, uint32_t addr, uint32_t cur_pc) {
    if (rt == 0) return;
    uint32_t w;
    uint32_t aligned = addr & ~3u;
    if ((aligned & 0xDE000000u) == 0x80000000u) {
        memcpy(&w, cpu->ram + (aligned & 0x01FFFFFFu), 4);
    } else {
        cpu->pc = cur_pc;
        w = cpu->read32(cpu->bus, aligned);
    }
    uint32_t s = (addr & 3u) * 8u;
    uint32_t m = 0xFFFFFFFFu >> s;
    cpu->gpr[rt] = (cpu->gpr[rt] & ~m) | (w >> s);
}

static void helper_swl(MipsCpu *cpu, uint32_t rt, uint32_t addr, uint32_t cur_pc) {
    uint32_t aligned = addr & ~3u;
    uint32_t s = (3u - (addr & 3u)) * 8u;
    uint32_t m = 0xFFFFFFFFu >> s;
    if ((aligned & 0xDE000000u) == 0x80000000u) {
        uint32_t p = aligned & 0x01FFFFFFu;
        uint32_t w; memcpy(&w, cpu->ram + p, 4);
        w = (w & ~m) | (cpu->gpr[rt] >> s);
        memcpy(cpu->ram + p, &w, 4);
    } else {
        cpu->pc = cur_pc;
        uint32_t w = cpu->read32(cpu->bus, aligned);
        cpu->write32(cpu->bus, aligned, (w & ~m) | (cpu->gpr[rt] >> s));
    }
}

static void helper_swr(MipsCpu *cpu, uint32_t rt, uint32_t addr, uint32_t cur_pc) {
    uint32_t aligned = addr & ~3u;
    uint32_t s = (addr & 3u) * 8u;
    uint32_t m = 0xFFFFFFFFu << s;
    if ((aligned & 0xDE000000u) == 0x80000000u) {
        uint32_t p = aligned & 0x01FFFFFFu;
        uint32_t w; memcpy(&w, cpu->ram + p, 4);
        w = (w & ~m) | (cpu->gpr[rt] << s);
        memcpy(cpu->ram + p, &w, 4);
    } else {
        cpu->pc = cur_pc;
        uint32_t w = cpu->read32(cpu->bus, aligned);
        cpu->write32(cpu->bus, aligned, (w & ~m) | (cpu->gpr[rt] << s));
    }
}

static void helper_div(MipsCpu *cpu, uint32_t rs, uint32_t rt) {
    uint32_t b_u = cpu->gpr[rt];
    if (b_u != 0) {
        int32_t a = (int32_t)cpu->gpr[rs], b = (int32_t)b_u;
        if (a == INT32_MIN && b == -1) { cpu->lo = (uint32_t)INT32_MIN; cpu->hi = 0; }
        else { cpu->lo = (uint32_t)(a / b); cpu->hi = (uint32_t)(a % b); }
    }
}

static void helper_divu(MipsCpu *cpu, uint32_t rs, uint32_t rt) {
    uint32_t b = cpu->gpr[rt];
    if (b != 0) {
        uint32_t a = cpu->gpr[rs];
        cpu->lo = a / b;
        cpu->hi = a % b;
    }
}

static void helper_madd_sub(MipsCpu *cpu, uint32_t fn, uint32_t rs, uint32_t rt) {
    if (fn == 0x00) {
        int64_t acc = ((int64_t)(int32_t)cpu->hi << 32) | cpu->lo;
        acc += (int64_t)(int32_t)cpu->gpr[rs] * (int64_t)(int32_t)cpu->gpr[rt];
        cpu->lo = (uint32_t)acc; cpu->hi = (uint32_t)(acc >> 32);
    } else if (fn == 0x01) {
        uint64_t acc = ((uint64_t)cpu->hi << 32) | cpu->lo;
        acc += (uint64_t)cpu->gpr[rs] * (uint64_t)cpu->gpr[rt];
        cpu->lo = (uint32_t)acc; cpu->hi = (uint32_t)(acc >> 32);
    } else if (fn == 0x04) {
        int64_t acc = ((int64_t)(int32_t)cpu->hi << 32) | cpu->lo;
        acc -= (int64_t)(int32_t)cpu->gpr[rs] * (int64_t)(int32_t)cpu->gpr[rt];
        cpu->lo = (uint32_t)acc; cpu->hi = (uint32_t)(acc >> 32);
    } else if (fn == 0x05) {
        uint64_t acc = ((uint64_t)cpu->hi << 32) | cpu->lo;
        acc -= (uint64_t)cpu->gpr[rs] * (uint64_t)cpu->gpr[rt];
        cpu->lo = (uint32_t)acc; cpu->hi = (uint32_t)(acc >> 32);
    }
}

static void helper_mxu(MipsCpu *cpu, uint32_t inst) {
    cpu->gpr[0] = 0;
    mxu_exec(cpu, inst);
    cpu->gpr[0] = 0;
}

static uint32_t helper_clz(uint32_t x) {
    return x ? (uint32_t)__builtin_clz(x) : 32u;
}

/* ---------- Init / stubs ---------- */

static void emit_stubs(void) {
    Emit e = { g_code, 0, 512, false };

    /* jit_enter(rcx=cpu, edx=budget, r8=table, r9=entry_code) */
    g_jit_enter = (JitEnterFn)(void *)(e.buf + e.pos);
    e8(&e, 0x53);               /* push rbx */
    e8(&e, 0x55);               /* push rbp */
    e8(&e, 0x56);               /* push rsi */
    e8(&e, 0x57);               /* push rdi */
    e8(&e, 0x41); e8(&e, 0x54); /* push r12 */
    e8(&e, 0x41); e8(&e, 0x55); /* push r13 */
    e8(&e, 0x41); e8(&e, 0x56); /* push r14 */
    e8(&e, 0x41); e8(&e, 0x57); /* push r15 */
    e8(&e, 0x48); e8(&e, 0x83); e8(&e, 0xEC); e8(&e, 40); /* sub rsp, 40 */
    e8(&e, 0x48); e8(&e, 0x89); e8(&e, 0xCB); /* mov rbx, rcx */
    /* mov r12, [rbx + offsetof(MipsCpu, ram)] */
    e8(&e, 0x4C); e8(&e, 0x8B); e8(&e, 0xA3); e32(&e, (uint32_t)offsetof(MipsCpu, ram));
    /* mov r14d, edx */
    e8(&e, 0x41); e8(&e, 0x89); e8(&e, 0xD6);
    /* mov r15, r8 */
    e8(&e, 0x4D); e8(&e, 0x89); e8(&e, 0xC7);
    /* jmp r9 */
    e8(&e, 0x41); e8(&e, 0xFF); e8(&e, 0xE1);

    /* Align dispatch */
    while (e.pos & 15) e8(&e, 0x90);

    /* jit_dispatch: eax = next_pc, r14d = remaining budget */
    g_jit_dispatch = e.buf + e.pos;
    /* test r14d, r14d */
    e8(&e, 0x45); e8(&e, 0x85); e8(&e, 0xF6);
    /* jle jit_exit (short) */
    e8(&e, 0x7E); size_t jle_pos = e.pos; e8(&e, 0);
    /* mov ecx, eax */
    e8(&e, 0x89); e8(&e, 0xC1);
    /* shr ecx, 2 */
    e8(&e, 0xC1); e8(&e, 0xE9); e8(&e, 2);
    /* and ecx, JIT_TABLE_MASK (0xFFFF) */
    e8(&e, 0x81); e8(&e, 0xE1); e32(&e, JIT_TABLE_MASK);
    /* shl rcx, 4 */
    e8(&e, 0x48); e8(&e, 0xC1); e8(&e, 0xE1); e8(&e, 4);
    /* cmp [r15 + rcx], eax */
    e8(&e, 0x41); e8(&e, 0x39); e8(&e, 0x04); e8(&e, 0x0F);
    /* jne jit_exit (short) */
    e8(&e, 0x75); size_t jne_pos = e.pos; e8(&e, 0);
    /* jmp qword ptr [r15 + rcx + 8] */
    e8(&e, 0x41); e8(&e, 0xFF); e8(&e, 0x64); e8(&e, 0x0F); e8(&e, 0x08);

    /* jit_exit: eax = next_pc */
    g_jit_exit = e.buf + e.pos;
    patch8(&e, jle_pos, (int8_t)(e.pos - (jle_pos + 1)));
    patch8(&e, jne_pos, (int8_t)(e.pos - (jne_pos + 1)));
    /* mov [rbx + offsetof(pc)], eax */
    emit_store_cpu32(&e, offsetof(MipsCpu, pc), 0);
    /* lea ecx, [eax + 4] */
    e8(&e, 0x8D); e8(&e, 0x48); e8(&e, 4);
    /* mov [rbx + offsetof(next_pc)], ecx */
    emit_store_cpu32(&e, offsetof(MipsCpu, next_pc), 1);
    /* mov eax, r14d */
    e8(&e, 0x44); e8(&e, 0x89); e8(&e, 0xF0);
    e8(&e, 0x48); e8(&e, 0x83); e8(&e, 0xC4); e8(&e, 40); /* add rsp, 40 */
    e8(&e, 0x41); e8(&e, 0x5F); /* pop r15 */
    e8(&e, 0x41); e8(&e, 0x5E); /* pop r14 */
    e8(&e, 0x41); e8(&e, 0x5D); /* pop r13 */
    e8(&e, 0x41); e8(&e, 0x5C); /* pop r12 */
    e8(&e, 0x5F);               /* pop rdi */
    e8(&e, 0x5E);               /* pop rsi */
    e8(&e, 0x5D);               /* pop rbp */
    e8(&e, 0x5B);               /* pop rbx */
    e8(&e, 0xC3);               /* ret */

    while (e.pos & 15) e8(&e, 0x90);
    g_code_base = e.pos;
    g_code_pos = e.pos;
}

void jit_init(void) {
    if (g_code) return;
    g_code = (uint8_t *)VirtualAlloc(NULL, JIT_CODE_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    g_table = (JitEntry *)malloc(sizeof(JitEntry) * JIT_TABLE_SIZE);
    if (!g_code || !g_table) {
        if (g_code) { VirtualFree(g_code, 0, MEM_RELEASE); g_code = NULL; }
        free(g_table); g_table = NULL;
        return;
    }
    emit_stubs();
    jit_invalidate_all();
}

void jit_destroy(void) {
    if (g_code) { VirtualFree(g_code, 0, MEM_RELEASE); g_code = NULL; }
    free(g_table); g_table = NULL;
    g_jit_enter = NULL;
}

void jit_invalidate_all(void) {
    if (!g_table) return;
    for (uint32_t i = 0; i < JIT_TABLE_SIZE; i++) {
        g_table[i].pc = 0xFFFFFFFFu;
        g_table[i].code = NULL;
    }
    g_code_pos = g_code_base;
}

/* ---------- Instruction compiler ---------- */

static inline bool is_branch_or_jump(uint32_t inst) {
    uint32_t op = inst >> 26;
    if (op == 0x00) {
        uint32_t fn = inst & 63u;
        return fn == 0x08 || fn == 0x09;
    }
    return op == 0x01 || op == 0x02 || op == 0x03 ||
           (op >= 0x04 && op <= 0x07) || (op >= 0x14 && op <= 0x17);
}

static bool can_compile_nonbranch(uint32_t inst) {
    uint32_t op = inst >> 26;
    uint32_t fn = inst & 63u;
    uint32_t sa = (inst >> 6) & 31u;
    uint32_t rt = (inst >> 16) & 31u;
    switch (op) {
    case 0x00:
        switch (fn) {
        case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07:
        case 0x0A: case 0x0B: case 0x0F:
        case 0x10: case 0x11: case 0x12: case 0x13:
        case 0x18: case 0x19: case 0x1A: case 0x1B:
        case 0x20: case 0x21: case 0x22: case 0x23:
        case 0x24: case 0x25: case 0x26: case 0x27:
        case 0x2A: case 0x2B:
            return true;
        default:
            return false;
        }
    case 0x08: case 0x09: case 0x0A: case 0x0B:
    case 0x0C: case 0x0D: case 0x0E: case 0x0F:
        return true;
    case 0x1C: /* SPECIAL2 + MXU */
        return true;
    case 0x1F: /* SPECIAL3 */
        if (fn == 0x00 || fn == 0x04) return true;
        if (fn == 0x20 && (sa == 0x10 || sa == 0x18 || sa == 0x02)) return true;
        return false;
    case 0x20: case 0x21: case 0x22: case 0x23:
    case 0x24: case 0x25: case 0x26:
    case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2E:
    case 0x33: /* pref */
        return true;
    case 0x2F: /* cache: only compile non-icache ops inline; icache falls back to invalidate */
        return (rt & 3u) != 0u;
    default:
        return false;
    }
}

static void emit_mem_load(Emit *e, uint32_t op, uint32_t rs, uint32_t rt, int32_t simm, uint32_t pc) {
    /* eax = gpr[rs] + simm */
    emit_load_gpr(e, 0, rs);
    if (simm != 0) {
        if (simm >= -128 && simm <= 127) {
            e8(e, 0x83); e8(e, 0xC0); e8(e, (uint8_t)simm);
        } else {
            e8(e, 0x05); e32(e, (uint32_t)simm);
        }
    }
    /* mov ecx, eax; and ecx, 0xDE000000; cmp ecx, 0x80000000; jne slow */
    e8(e, 0x89); e8(e, 0xC1);
    e8(e, 0x81); e8(e, 0xE1); e32(e, 0xDE000000u);
    e8(e, 0x81); e8(e, 0xF9); e32(e, 0x80000000u);
    e8(e, 0x75); size_t jne_slow = e->pos; e8(e, 0);

    /* Fast RAM path: and eax, 0x01FFFFFF; load from [r12 + rax] */
    e8(e, 0x25); e32(e, 0x01FFFFFFu);
    if (op == 0x20) { /* lb: movsx eax, byte ptr [r12 + rax] */
        e8(e, 0x41); e8(e, 0x0F); e8(e, 0xBE); e8(e, 0x04); e8(e, 0x04);
    } else if (op == 0x24) { /* lbu: movzx eax, byte ptr [r12 + rax] */
        e8(e, 0x41); e8(e, 0x0F); e8(e, 0xB6); e8(e, 0x04); e8(e, 0x04);
    } else if (op == 0x21) { /* lh: movsx eax, word ptr [r12 + rax] */
        e8(e, 0x41); e8(e, 0x0F); e8(e, 0xBF); e8(e, 0x04); e8(e, 0x04);
    } else if (op == 0x25) { /* lhu: movzx eax, word ptr [r12 + rax] */
        e8(e, 0x41); e8(e, 0x0F); e8(e, 0xB7); e8(e, 0x04); e8(e, 0x04);
    } else { /* lw: mov eax, [r12 + rax] */
        e8(e, 0x41); e8(e, 0x8B); e8(e, 0x04); e8(e, 0x04);
    }
    e8(e, 0xEB); size_t jmp_done = e->pos; e8(e, 0);

    /* Slow MMIO/unmapped path: helper(rcx=rbx, edx=eax, r8d=pc) */
    patch8(e, jne_slow, (int8_t)(e->pos - (jne_slow + 1)));
    e8(e, 0x89); e8(e, 0xC2);                   /* mov edx, eax */
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xD9);      /* mov rcx, rbx */
    e8(e, 0x41); e8(e, 0xB8); e32(e, pc);       /* mov r8d, pc */
    void *fn = (op == 0x20) ? (void *)helper_read8_s :
               (op == 0x24) ? (void *)helper_read8_u :
               (op == 0x21) ? (void *)helper_read16_s :
               (op == 0x25) ? (void *)helper_read16_u : (void *)helper_read32;
    emit_call_abs(e, fn);

    patch8(e, jmp_done, (int8_t)(e->pos - (jmp_done + 1)));
    emit_store_gpr(e, rt, 0);
}

static void emit_mem_store(Emit *e, uint32_t op, uint32_t rs, uint32_t rt, int32_t simm, uint32_t pc) {
    /* eax = gpr[rs] + simm; edx = gpr[rt] */
    emit_load_gpr(e, 0, rs);
    if (simm != 0) {
        if (simm >= -128 && simm <= 127) {
            e8(e, 0x83); e8(e, 0xC0); e8(e, (uint8_t)simm);
        } else {
            e8(e, 0x05); e32(e, (uint32_t)simm);
        }
    }
    emit_load_gpr(e, 2, rt); /* edx = val */

    e8(e, 0x89); e8(e, 0xC1);
    e8(e, 0x81); e8(e, 0xE1); e32(e, 0xDE000000u);
    e8(e, 0x81); e8(e, 0xF9); e32(e, 0x80000000u);
    e8(e, 0x75); size_t jne_slow = e->pos; e8(e, 0);

    /* Fast RAM path */
    e8(e, 0x25); e32(e, 0x01FFFFFFu);
    if (op == 0x28) { /* sb: mov [r12 + rax], dl */
        e8(e, 0x41); e8(e, 0x88); e8(e, 0x14); e8(e, 0x04);
    } else if (op == 0x29) { /* sh: mov [r12 + rax], dx */
        e8(e, 0x66); e8(e, 0x41); e8(e, 0x89); e8(e, 0x14); e8(e, 0x04);
    } else { /* sw: mov [r12 + rax], edx */
        e8(e, 0x41); e8(e, 0x89); e8(e, 0x14); e8(e, 0x04);
    }
    e8(e, 0xEB); size_t jmp_done = e->pos; e8(e, 0);

    /* Slow path: helper(rcx=rbx, edx=vaddr, r8d=val, r9d=pc) */
    patch8(e, jne_slow, (int8_t)(e->pos - (jne_slow + 1)));
    e8(e, 0x41); e8(e, 0x89); e8(e, 0xD0);      /* mov r8d, edx (val) */
    e8(e, 0x89); e8(e, 0xC2);                   /* mov edx, eax (vaddr) */
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xD9);      /* mov rcx, rbx */
    e8(e, 0x41); e8(e, 0xB9); e32(e, pc);       /* mov r9d, pc */
    void *fn = (op == 0x28) ? (void *)helper_write8 :
               (op == 0x29) ? (void *)helper_write16 : (void *)helper_write32;
    emit_call_abs(e, fn);

    patch8(e, jmp_done, (int8_t)(e->pos - (jmp_done + 1)));
}

static void emit_unaligned_mem(Emit *e, void *fn, uint32_t rs, uint32_t rt, int32_t simm, uint32_t pc) {
    /* helper(rcx=rbx, edx=rt, r8d=gpr[rs]+simm, r9d=pc) */
    emit_load_gpr(e, 0, rs);
    if (simm != 0) {
        if (simm >= -128 && simm <= 127) { e8(e, 0x83); e8(e, 0xC0); e8(e, (uint8_t)simm); }
        else { e8(e, 0x05); e32(e, (uint32_t)simm); }
    }
    e8(e, 0x41); e8(e, 0x89); e8(e, 0xC0);      /* mov r8d, eax */
    emit_mov_r32_imm(e, 2, rt);                 /* mov edx, rt */
    e8(e, 0x48); e8(e, 0x89); e8(e, 0xD9);      /* mov rcx, rbx */
    e8(e, 0x41); e8(e, 0xB9); e32(e, pc);       /* mov r9d, pc */
    emit_call_abs(e, fn);
}

static void emit_nonbranch(Emit *e, uint32_t inst, uint32_t pc) {
    if (inst == 0) return; /* nop */
    uint32_t op = inst >> 26;
    uint32_t rs = (inst >> 21) & 31u;
    uint32_t rt = (inst >> 16) & 31u;
    uint32_t rd = (inst >> 11) & 31u;
    uint32_t sa = (inst >> 6) & 31u;
    uint32_t fn = inst & 63u;
    uint16_t imm = (uint16_t)(inst & 0xFFFFu);
    int32_t simm = (int32_t)(int16_t)imm;

    switch (op) {
    case 0x00:
        switch (fn) {
        case 0x00: /* sll */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rt);
            if (sa) { e8(e, 0xC1); e8(e, 0xE0); e8(e, (uint8_t)sa); }
            emit_store_gpr(e, rd, 0);
            break;
        case 0x02: /* srl / rotr */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rt);
            if (sa) { e8(e, 0xC1); e8(e, (rs & 1u) ? 0xC8 : 0xE8); e8(e, (uint8_t)sa); }
            emit_store_gpr(e, rd, 0);
            break;
        case 0x03: /* sra */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rt);
            if (sa) { e8(e, 0xC1); e8(e, 0xF8); e8(e, (uint8_t)sa); }
            emit_store_gpr(e, rd, 0);
            break;
        case 0x04: /* sllv */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rt);
            emit_load_gpr(e, 1, rs);
            e8(e, 0xD3); e8(e, 0xE0);
            emit_store_gpr(e, rd, 0);
            break;
        case 0x06: /* srlv / rotrv */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rt);
            emit_load_gpr(e, 1, rs);
            e8(e, 0xD3); e8(e, (sa & 1u) ? 0xC8 : 0xE8);
            emit_store_gpr(e, rd, 0);
            break;
        case 0x07: /* srav */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rt);
            emit_load_gpr(e, 1, rs);
            e8(e, 0xD3); e8(e, 0xF8);
            emit_store_gpr(e, rd, 0);
            break;
        case 0x0A: /* movz */
            if (rd == 0) break;
            emit_load_gpr(e, 1, rt);
            e8(e, 0x85); e8(e, 0xC9); /* test ecx, ecx */
            e8(e, 0x75); { size_t sk = e->pos; e8(e, 0);
                emit_load_gpr(e, 0, rs);
                emit_store_gpr(e, rd, 0);
                patch8(e, sk, (int8_t)(e->pos - (sk + 1)));
            }
            break;
        case 0x0B: /* movn */
            if (rd == 0) break;
            emit_load_gpr(e, 1, rt);
            e8(e, 0x85); e8(e, 0xC9);
            e8(e, 0x74); { size_t sk = e->pos; e8(e, 0);
                emit_load_gpr(e, 0, rs);
                emit_store_gpr(e, rd, 0);
                patch8(e, sk, (int8_t)(e->pos - (sk + 1)));
            }
            break;
        case 0x0F: /* sync */ break;
        case 0x10: /* mfhi */
            if (rd == 0) break;
            emit_load_cpu32(e, 0, offsetof(MipsCpu, hi));
            emit_store_gpr(e, rd, 0);
            break;
        case 0x11: /* mthi */
            emit_load_gpr(e, 0, rs);
            emit_store_cpu32(e, offsetof(MipsCpu, hi), 0);
            break;
        case 0x12: /* mflo */
            if (rd == 0) break;
            emit_load_cpu32(e, 0, offsetof(MipsCpu, lo));
            emit_store_gpr(e, rd, 0);
            break;
        case 0x13: /* mtlo */
            emit_load_gpr(e, 0, rs);
            emit_store_cpu32(e, offsetof(MipsCpu, lo), 0);
            break;
        case 0x18: /* mult */
            emit_load_gpr(e, 0, rs);
            emit_load_gpr(e, 1, rt);
            e8(e, 0xF7); e8(e, 0xE9); /* imul ecx -> edx:eax */
            emit_store_cpu32(e, offsetof(MipsCpu, lo), 0);
            emit_store_cpu32(e, offsetof(MipsCpu, hi), 2);
            break;
        case 0x19: /* multu */
            emit_load_gpr(e, 0, rs);
            emit_load_gpr(e, 1, rt);
            e8(e, 0xF7); e8(e, 0xE1); /* mul ecx -> edx:eax */
            emit_store_cpu32(e, offsetof(MipsCpu, lo), 0);
            emit_store_cpu32(e, offsetof(MipsCpu, hi), 2);
            break;
        case 0x1A: /* div */
            e8(e, 0x48); e8(e, 0x89); e8(e, 0xD9);
            emit_mov_r32_imm(e, 2, rs);
            e8(e, 0x41); e8(e, 0xB8); e32(e, rt);
            emit_call_abs(e, (void *)helper_div);
            break;
        case 0x1B: /* divu */
            e8(e, 0x48); e8(e, 0x89); e8(e, 0xD9);
            emit_mov_r32_imm(e, 2, rs);
            e8(e, 0x41); e8(e, 0xB8); e32(e, rt);
            emit_call_abs(e, (void *)helper_divu);
            break;
        case 0x20: case 0x21: /* add / addu */
            if (rd == 0) break;
            if (rt == 0) { emit_load_gpr(e, 0, rs); emit_store_gpr(e, rd, 0); }
            else if (rs == 0) { emit_load_gpr(e, 0, rt); emit_store_gpr(e, rd, 0); }
            else {
                emit_load_gpr(e, 0, rs);
                e8(e, 0x03); e8(e, 0x43); e8(e, (uint8_t)(rt * 4)); /* add eax, [rbx + rt*4] */
                emit_store_gpr(e, rd, 0);
            }
            break;
        case 0x22: case 0x23: /* sub / subu */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rs);
            if (rt != 0) { e8(e, 0x2B); e8(e, 0x43); e8(e, (uint8_t)(rt * 4)); }
            emit_store_gpr(e, rd, 0);
            break;
        case 0x24: /* and */
            if (rd == 0) break;
            if (rs == 0 || rt == 0) { emit_store_gpr_imm(e, rd, 0); }
            else {
                emit_load_gpr(e, 0, rs);
                e8(e, 0x23); e8(e, 0x43); e8(e, (uint8_t)(rt * 4));
                emit_store_gpr(e, rd, 0);
            }
            break;
        case 0x25: /* or */
            if (rd == 0) break;
            if (rt == 0) { emit_load_gpr(e, 0, rs); emit_store_gpr(e, rd, 0); }
            else if (rs == 0) { emit_load_gpr(e, 0, rt); emit_store_gpr(e, rd, 0); }
            else {
                emit_load_gpr(e, 0, rs);
                e8(e, 0x0B); e8(e, 0x43); e8(e, (uint8_t)(rt * 4));
                emit_store_gpr(e, rd, 0);
            }
            break;
        case 0x26: /* xor */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rs);
            if (rt != 0) { e8(e, 0x33); e8(e, 0x43); e8(e, (uint8_t)(rt * 4)); }
            emit_store_gpr(e, rd, 0);
            break;
        case 0x27: /* nor */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rs);
            if (rt != 0) { e8(e, 0x0B); e8(e, 0x43); e8(e, (uint8_t)(rt * 4)); }
            e8(e, 0xF7); e8(e, 0xD0); /* not eax */
            emit_store_gpr(e, rd, 0);
            break;
        case 0x2A: /* slt */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rs);
            emit_load_gpr(e, 1, rt);
            e8(e, 0x39); e8(e, 0xC8);       /* cmp eax, ecx */
            e8(e, 0x0F); e8(e, 0x9C); e8(e, 0xC0); /* setl al */
            e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xC0); /* movzx eax, al */
            emit_store_gpr(e, rd, 0);
            break;
        case 0x2B: /* sltu */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rs);
            emit_load_gpr(e, 1, rt);
            e8(e, 0x39); e8(e, 0xC8);       /* cmp eax, ecx */
            e8(e, 0x0F); e8(e, 0x92); e8(e, 0xC0); /* setb al */
            e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xC0); /* movzx eax, al */
            emit_store_gpr(e, rd, 0);
            break;
        }
        break;

    case 0x08: case 0x09: /* addi / addiu */
        if (rt == 0) break;
        if (rs == 0) {
            emit_store_gpr_imm(e, rt, (uint32_t)simm);
        } else if (rt == rs && simm != 0) {
            if (simm >= -128 && simm <= 127) {
                e8(e, 0x83); e8(e, 0x43); e8(e, (uint8_t)(rt * 4)); e8(e, (uint8_t)simm);
            } else {
                e8(e, 0x81); e8(e, 0x43); e8(e, (uint8_t)(rt * 4)); e32(e, (uint32_t)simm);
            }
        } else {
            emit_load_gpr(e, 0, rs);
            if (simm != 0) {
                if (simm >= -128 && simm <= 127) { e8(e, 0x83); e8(e, 0xC0); e8(e, (uint8_t)simm); }
                else { e8(e, 0x05); e32(e, (uint32_t)simm); }
            }
            emit_store_gpr(e, rt, 0);
        }
        break;

    case 0x0A: /* slti */
        if (rt == 0) break;
        emit_load_gpr(e, 0, rs);
        e8(e, 0x3D); e32(e, (uint32_t)simm); /* cmp eax, simm */
        e8(e, 0x0F); e8(e, 0x9C); e8(e, 0xC0);
        e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xC0);
        emit_store_gpr(e, rt, 0);
        break;

    case 0x0B: /* sltiu */
        if (rt == 0) break;
        emit_load_gpr(e, 0, rs);
        e8(e, 0x3D); e32(e, (uint32_t)simm);
        e8(e, 0x0F); e8(e, 0x92); e8(e, 0xC0);
        e8(e, 0x0F); e8(e, 0xB6); e8(e, 0xC0);
        emit_store_gpr(e, rt, 0);
        break;

    case 0x0C: /* andi */
        if (rt == 0) break;
        if (rs == 0) { emit_store_gpr_imm(e, rt, 0); }
        else {
            emit_load_gpr(e, 0, rs);
            e8(e, 0x25); e32(e, (uint32_t)imm);
            emit_store_gpr(e, rt, 0);
        }
        break;

    case 0x0D: /* ori */
        if (rt == 0) break;
        if (rs == 0) { emit_store_gpr_imm(e, rt, (uint32_t)imm); }
        else {
            emit_load_gpr(e, 0, rs);
            if (imm) { e8(e, 0x0D); e32(e, (uint32_t)imm); }
            emit_store_gpr(e, rt, 0);
        }
        break;

    case 0x0E: /* xori */
        if (rt == 0) break;
        emit_load_gpr(e, 0, rs);
        if (imm) { e8(e, 0x35); e32(e, (uint32_t)imm); }
        emit_store_gpr(e, rt, 0);
        break;

    case 0x0F: /* lui */
        emit_store_gpr_imm(e, rt, (uint32_t)imm << 16);
        break;

    case 0x1C: /* SPECIAL2 / MXU */
        if (fn == 0x02) { /* mul */
            if (rd == 0) break;
            emit_load_gpr(e, 0, rs);
            emit_load_gpr(e, 1, rt);
            e8(e, 0x0F); e8(e, 0xAF); e8(e, 0xC1); /* imul eax, ecx */
            emit_store_gpr(e, rd, 0);
        } else if ((fn == 0x00 || fn == 0x01 || fn == 0x04 || fn == 0x05) &&
                   (inst & 0x0000C000u) != 0x00008000u) {
            e8(e, 0x48); e8(e, 0x89); e8(e, 0xD9); /* rcx = cpu */
            emit_mov_r32_imm(e, 2, fn);            /* edx = fn */
            e8(e, 0x41); e8(e, 0xB8); e32(e, rs);  /* r8d = rs */
            e8(e, 0x41); e8(e, 0xB9); e32(e, rt);  /* r9d = rt */
            emit_call_abs(e, (void *)helper_madd_sub);
        } else if (fn == 0x20 || fn == 0x21) { /* clz / clo */
            if (rd == 0) break;
            emit_load_gpr(e, 1, rs); /* ecx = g[rs] */
            if (fn == 0x21) { e8(e, 0xF7); e8(e, 0xD1); } /* not ecx */
            emit_call_abs(e, (void *)helper_clz);
            emit_store_gpr(e, rd, 0);
        } else {
            e8(e, 0x48); e8(e, 0x89); e8(e, 0xD9);
            emit_mov_r32_imm(e, 2, inst);
            emit_call_abs(e, (void *)helper_mxu);
        }
        break;

    case 0x1F: /* SPECIAL3 */
        if (fn == 0x00) { /* ext */
            if (rt == 0) break;
            uint32_t pos = sa, size = rd + 1u;
            uint32_t mask = (size == 32u) ? 0xFFFFFFFFu : ((1u << size) - 1u);
            emit_load_gpr(e, 0, rs);
            if (pos) { e8(e, 0xC1); e8(e, 0xE8); e8(e, (uint8_t)pos); }
            if (mask != 0xFFFFFFFFu) { e8(e, 0x25); e32(e, mask); }
            emit_store_gpr(e, rt, 0);
        } else if (fn == 0x04) { /* ins */
            if (rt == 0) break;
            uint32_t pos = sa, size = rd - pos + 1u;
            uint32_t mask = (size == 32u) ? 0xFFFFFFFFu : ((1u << size) - 1u);
            emit_load_gpr(e, 0, rs);
            if (mask != 0xFFFFFFFFu) { e8(e, 0x25); e32(e, mask); }
            if (pos) { e8(e, 0xC1); e8(e, 0xE0); e8(e, (uint8_t)pos); }
            emit_load_gpr(e, 1, rt);
            e8(e, 0x81); e8(e, 0xE1); e32(e, ~(mask << pos)); /* and ecx, ~(mask<<pos) */
            e8(e, 0x09); e8(e, 0xC8); /* or eax, ecx */
            emit_store_gpr(e, rt, 0);
        } else if (fn == 0x20) {
            if (rd == 0) break;
            emit_load_gpr(e, 0, rt);
            if (sa == 0x10) { /* seb */
                e8(e, 0x0F); e8(e, 0xBE); e8(e, 0xC0);
            } else if (sa == 0x18) { /* seh */
                e8(e, 0x0F); e8(e, 0xBF); e8(e, 0xC0);
            } else { /* wsbh: rol ax, 8; ror eax, 16; rol ax, 8; ror eax, 16 */
                e8(e, 0x66); e8(e, 0xC1); e8(e, 0xC0); e8(e, 8);
                e8(e, 0xC1); e8(e, 0xC8); e8(e, 16);
                e8(e, 0x66); e8(e, 0xC1); e8(e, 0xC0); e8(e, 8);
                e8(e, 0xC1); e8(e, 0xC8); e8(e, 16);
            }
            emit_store_gpr(e, rd, 0);
        }
        break;

    case 0x20: case 0x21: case 0x23: case 0x24: case 0x25:
        emit_mem_load(e, op, rs, rt, simm, pc);
        break;
    case 0x28: case 0x29: case 0x2B:
        emit_mem_store(e, op, rs, rt, simm, pc);
        break;
    case 0x22: emit_unaligned_mem(e, (void *)helper_lwl, rs, rt, simm, pc); break;
    case 0x26: emit_unaligned_mem(e, (void *)helper_lwr, rs, rt, simm, pc); break;
    case 0x2A: emit_unaligned_mem(e, (void *)helper_swl, rs, rt, simm, pc); break;
    case 0x2E: emit_unaligned_mem(e, (void *)helper_swr, rs, rt, simm, pc); break;
    case 0x2F: case 0x33: /* cache / pref */ break;
    }
}

/* Emit block epilogue: eax already holds next_pc; subtract insns from r14d and jmp jit_dispatch */
static void emit_block_end(Emit *e, int insns) {
    if (insns <= 127) {
        e8(e, 0x41); e8(e, 0x83); e8(e, 0xEE); e8(e, (uint8_t)insns); /* sub r14d, imm8 */
    } else {
        e8(e, 0x41); e8(e, 0x81); e8(e, 0xEE); e32(e, (uint32_t)insns);
    }
    e8(e, 0xE9);
    int32_t rel = (int32_t)((intptr_t)g_jit_dispatch - (intptr_t)(e->buf + e->pos + 4));
    e32(e, (uint32_t)rel);
}

static inline uint32_t fetch_ram_inst(const MipsCpu *cpu, uint32_t pc) {
    uint32_t inst = 0;
    uint32_t p = pc & 0x01FFFFFFu;
    memcpy(&inst, cpu->ram + p, 4);
    return inst;
}

/* Compile a basic block starting at start_pc. Returns NULL if first instruction must run in interpreter. */
static void *jit_compile_block(const MipsCpu *cpu, uint32_t start_pc) {
    if ((start_pc & 0xDE000003u) != 0x80000000u) return NULL;
    if (g_code_pos + 32768u > JIT_CODE_SIZE) {
        jit_invalidate_all();
    }

    size_t start_off = (g_code_pos + 15u) & ~(size_t)15u;
    Emit e = { g_code, start_off, JIT_CODE_SIZE, false };

    uint32_t pc = start_pc;
    int insns = 0;

    while (insns < JIT_MAX_INSNS) {
        if ((pc & 0xDE000003u) != 0x80000000u) break;
        uint32_t inst = fetch_ram_inst(cpu, pc);

        if (is_branch_or_jump(inst)) {
            uint32_t next_p = pc + 4u;
            if ((next_p & 0xDE000003u) != 0x80000000u) break;
            uint32_t delay_inst = fetch_ram_inst(cpu, next_p);
            if (!can_compile_nonbranch(delay_inst)) {
                /* Stop before this branch so interpreter handles branch + rare delay slot */
                break;
            }

            uint32_t op = inst >> 26;
            uint32_t rs = (inst >> 21) & 31u;
            uint32_t rt = (inst >> 16) & 31u;
            uint32_t rd = (inst >> 11) & 31u;
            uint32_t fn = inst & 63u;
            int32_t  simm = (int32_t)(int16_t)(inst & 0xFFFFu);
            uint32_t fall = pc + 8u;
            uint32_t btarget = pc + 4u + ((uint32_t)simm << 2);

            bool is_likely = false;
            bool is_uncond = false;
            uint8_t jcc_not_taken = 0; /* x86 short jcc opcode to skip taken path */

            if (op == 0x02) { /* j */
                is_uncond = true;
                uint32_t tgt = ((pc + 4u) & 0xF0000000u) | ((inst & 0x03FFFFFFu) << 2);
                emit_mov_r32_imm(&e, 5, tgt); /* ebp = tgt */
            } else if (op == 0x03) { /* jal */
                is_uncond = true;
                uint32_t tgt = ((pc + 4u) & 0xF0000000u) | ((inst & 0x03FFFFFFu) << 2);
                emit_store_gpr_imm(&e, 31, fall);
                emit_mov_r32_imm(&e, 5, tgt);
            } else if (op == 0x00 && fn == 0x08) { /* jr */
                is_uncond = true;
                emit_load_gpr(&e, 5, rs); /* ebp = g[rs] */
            } else if (op == 0x00 && fn == 0x09) { /* jalr */
                is_uncond = true;
                emit_load_gpr(&e, 5, rs); /* read target BEFORE writing rd! */
                emit_store_gpr_imm(&e, rd, fall);
            } else if (op == 0x04 || op == 0x14) { /* beq / beql */
                is_likely = (op == 0x14);
                emit_load_gpr(&e, 0, rs);
                emit_load_gpr(&e, 1, rt);
                e8(&e, 0x39); e8(&e, 0xC8); /* cmp eax, ecx */
                jcc_not_taken = 0x75; /* jne */
            } else if (op == 0x05 || op == 0x15) { /* bne / bnel */
                is_likely = (op == 0x15);
                emit_load_gpr(&e, 0, rs);
                emit_load_gpr(&e, 1, rt);
                e8(&e, 0x39); e8(&e, 0xC8);
                jcc_not_taken = 0x74; /* je */
            } else if (op == 0x06 || op == 0x16) { /* blez / blezl */
                is_likely = (op == 0x16);
                emit_load_gpr(&e, 0, rs);
                e8(&e, 0x85); e8(&e, 0xC0); /* test eax, eax */
                jcc_not_taken = 0x7F; /* jg */
            } else if (op == 0x07 || op == 0x17) { /* bgtz / bgtzl */
                is_likely = (op == 0x17);
                emit_load_gpr(&e, 0, rs);
                e8(&e, 0x85); e8(&e, 0xC0);
                jcc_not_taken = 0x7E; /* jle */
            } else if (op == 0x01) { /* REGIMM */
                bool link = (rt == 0x10 || rt == 0x11 || rt == 0x12 || rt == 0x13);
                is_likely = (rt == 0x02 || rt == 0x03 || rt == 0x12 || rt == 0x13);
                bool is_gez = (rt & 1u) != 0;
                if (rt != 0x00 && rt != 0x01 && rt != 0x02 && rt != 0x03 &&
                    rt != 0x10 && rt != 0x11 && rt != 0x12 && rt != 0x13) {
                    break;
                }
                emit_load_gpr(&e, 0, rs);
                if (link) emit_store_gpr_imm(&e, 31, fall);
                e8(&e, 0x85); e8(&e, 0xC0); /* test eax, eax */
                jcc_not_taken = is_gez ? 0x78 : 0x79; /* js (if <0 not taken) / jns (if >=0 not taken) */
            } else {
                break;
            }

            if (is_uncond) {
                /* Delay slot always runs, target is in ebp */
                emit_nonbranch(&e, delay_inst, next_p);
                e8(&e, 0x89); e8(&e, 0xE8); /* mov eax, ebp */
                emit_block_end(&e, insns + 2);
            } else if (!is_likely) {
                /* Compute target into ebp BEFORE delay slot so delay slot can overwrite rs/rt safely */
                e8(&e, jcc_not_taken); size_t jnt = e.pos; e8(&e, 0);
                emit_mov_r32_imm(&e, 5, btarget);
                e8(&e, 0xEB); size_t jskip = e.pos; e8(&e, 0);
                patch8(&e, jnt, (int8_t)(e.pos - (jnt + 1)));
                emit_mov_r32_imm(&e, 5, fall);
                patch8(&e, jskip, (int8_t)(e.pos - (jskip + 1)));

                emit_nonbranch(&e, delay_inst, next_p);
                e8(&e, 0x89); e8(&e, 0xE8); /* mov eax, ebp */
                emit_block_end(&e, insns + 2);
            } else {
                /* Branch-likely: if not taken, skip delay slot and jump to fall (insns + 1) */
                /* Use near jcc (0F 8x rel32) because delay slot code may exceed 127 bytes */
                e8(&e, 0x0F); e8(&e, (uint8_t)(jcc_not_taken + 0x10u));
                size_t jnt32 = e.pos; e32(&e, 0);
                /* Taken path */
                emit_nonbranch(&e, delay_inst, next_p);
                emit_mov_r32_imm(&e, 0, btarget);
                emit_block_end(&e, insns + 2);
                /* Not-taken path */
                patch32(&e, jnt32, (int32_t)(e.pos - (jnt32 + 4)));
                emit_mov_r32_imm(&e, 0, fall);
                emit_block_end(&e, insns + 1);
            }

            insns += 2;
            goto finish_block;
        }

        if (!can_compile_nonbranch(inst)) break;
        emit_nonbranch(&e, inst, pc);
        pc += 4u;
        insns++;
    }

    if (insns == 0) return NULL;
    emit_mov_r32_imm(&e, 0, pc);
    emit_block_end(&e, insns);

finish_block:
    if (e.oom) return NULL;
    g_code_pos = e.pos;

    uint32_t idx = (start_pc >> 2) & JIT_TABLE_MASK;
    void *fn = (void *)(g_code + start_off);
    g_table[idx].pc = start_pc;
    g_table[idx].code = fn;
    return fn;
}

int jit_run_batch(MipsCpu *cpu, int max_steps) {
    if (cpu->halted || max_steps <= 0) return 0;
    if (cpu->wait_idle) {
        cpu->cycles += (uint64_t)max_steps;
        cpu->cp0[9][0] += (uint32_t)max_steps;
        return max_steps;
    }
    if (!g_code) jit_init();
    if (!g_code) return mips_run_batch(cpu, max_steps);

    int total = 0;
    while (total < max_steps && !cpu->halted && !cpu->wait_idle) {
        if (cpu->in_delay_slot || (cpu->pc & 0xDE000003u) != 0x80000000u) {
            int r = mips_run_batch(cpu, 1);
            if (r <= 0) break;
            total += r;
            continue;
        }
        uint32_t pc = cpu->pc;
        uint32_t idx = (pc >> 2) & JIT_TABLE_MASK;
        void *block = (g_table[idx].pc == pc) ? g_table[idx].code : jit_compile_block(cpu, pc);
        if (!block) {
            /* Check if this is an I-cache invalidate instruction (cache op with rt&3 == 0) */
            uint32_t inst = fetch_ram_inst(cpu, pc);
            uint32_t op = inst >> 26;
            if (op == 0x2Fu && (((inst >> 16) & 3u) == 0u)) {
                jit_invalidate_all();
            }
            int r = mips_run_batch(cpu, 1);
            if (r <= 0) break;
            total += r;
            if (op == 0x3Fu || op == 0x10u) break;
            continue;
        }
        int budget = max_steps - total;
        cpu->gpr[0] = 0;
        int rem = g_jit_enter(cpu, budget, g_table, block);
        int ran = budget - rem;
        if (ran > 0) {
            cpu->cycles += (uint64_t)ran;
            cpu->cp0[9][0] += (uint32_t)ran;
            total += ran;
        } else {
            break;
        }
    }
    return total;
}
