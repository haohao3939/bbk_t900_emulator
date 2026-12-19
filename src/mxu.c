#include "mxu.h"
#include <stddef.h>
#include <string.h>

static inline uint8_t mxu_read8(MipsCpu *cpu, uint32_t addr) {
    if ((addr & 0xDE000000u) == 0x80000000u) {
        return cpu->ram[addr & 0x01FFFFFFu];
    }
    return cpu->read8(cpu->bus, addr);
}

static inline uint16_t mxu_read16(MipsCpu *cpu, uint32_t addr) {
    if ((addr & 0xDE000000u) == 0x80000000u) {
        uint16_t v;
        memcpy(&v, cpu->ram + (addr & 0x01FFFFFFu), 2);
        return v;
    }
    return cpu->read16(cpu->bus, addr);
}

static inline uint32_t mxu_read32(MipsCpu *cpu, uint32_t addr) {
    if ((addr & 0xDE000000u) == 0x80000000u) {
        uint32_t v;
        memcpy(&v, cpu->ram + (addr & 0x01FFFFFFu), 4);
        return v;
    }
    return cpu->read32(cpu->bus, addr);
}

static inline void mxu_write8(MipsCpu *cpu, uint32_t addr, uint8_t val) {
    if ((addr & 0xDE000000u) == 0x80000000u) {
        cpu->ram[addr & 0x01FFFFFFu] = val;
        return;
    }
    cpu->write8(cpu->bus, addr, val);
}

static inline void mxu_write16(MipsCpu *cpu, uint32_t addr, uint16_t val) {
    if ((addr & 0xDE000000u) == 0x80000000u) {
        memcpy(cpu->ram + (addr & 0x01FFFFFFu), &val, 2);
        return;
    }
    cpu->write16(cpu->bus, addr, val);
}

static inline void mxu_write32(MipsCpu *cpu, uint32_t addr, uint32_t val) {
    if ((addr & 0xDE000000u) == 0x80000000u) {
        memcpy(cpu->ram + (addr & 0x01FFFFFFu), &val, 4);
        return;
    }
    cpu->write32(cpu->bus, addr, val);
}

static inline uint32_t ext32(uint32_t v, int pos, int len) {
    uint32_t mask = (len >= 32) ? 0xFFFFFFFFu : ((1u << len) - 1u);
    return (v >> pos) & mask;
}

static inline int32_t sext32(uint32_t v, int pos, int len) {
    uint32_t val = ext32(v, pos, len);
    uint32_t sign = 1u << (len - 1);
    if (val & sign) {
        val |= ~((1u << len) - 1u);
    }
    return (int32_t)val;
}

static inline uint32_t bswap32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8)  |
           ((v & 0x00FF0000u) >> 8)  |
           ((v & 0xFF000000u) >> 24);
}

static inline uint32_t get_x(const MipsCpu *cpu, uint32_t r) {
    return (r >= 1u && r <= 15u) ? cpu->mxu[r] : 0u;
}

static inline void set_x(MipsCpu *cpu, uint32_t r, uint32_t v) {
    if (r >= 1u && r <= 15u) cpu->mxu[r] = v;
}

static inline void set_g(MipsCpu *cpu, uint32_t r, uint32_t v) {
    if (r >= 1u && r < 32u) cpu->gpr[r] = v;
}

static inline uint32_t clamp_u8(int32_t v) {
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint32_t)v;
}

static void mxu_d16mul_exec(MipsCpu *cpu, uint32_t inst, bool fractional, bool packed) {
    uint32_t xra = ext32(inst, 6, 4);
    uint32_t xrb = ext32(inst, 10, 4);
    uint32_t xrc = ext32(inst, 14, 4);
    uint32_t xrd = ext32(inst, 18, 4);
    uint32_t optn2 = ext32(inst, 22, 2);

    uint32_t vb = get_x(cpu, xrb);
    uint32_t vc = get_x(cpu, xrc);
    int32_t b0 = (int16_t)(vb & 0xFFFFu), b1 = (int16_t)(vb >> 16);
    int32_t c0 = (int16_t)(vc & 0xFFFFu), c1 = (int16_t)(vc >> 16);

    int32_t lop = 0, rop = 0;
    switch (optn2) {
    case 0: lop = b1 * c1; rop = b0 * c0; break;
    case 1: lop = b0 * c1; rop = b0 * c0; break;
    case 2: lop = b1 * c1; rop = b1 * c0; break;
    case 3: lop = b0 * c1; rop = b1 * c0; break;
    }

    uint32_t t3 = (uint32_t)lop;
    uint32_t t2 = (uint32_t)rop;
    if (fractional) {
        t3 <<= 1;
        t2 <<= 1;
        if (cpu->mxu[16] & 0x2u) {
            if (packed) {
                uint32_t bias = cpu->mxu[16] & 0x4u;
                if (bias || (t3 & 0x1FFFFu) != 0x8000u) t3 += 0x8000u;
                if (bias || (t2 & 0x1FFFFu) != 0x8000u) t2 += 0x8000u;
            } else {
                t3 += 0x8000u;
                t2 += 0x8000u;
            }
        }
    }
    if (!packed) {
        set_x(cpu, xra, t3);
        set_x(cpu, xrd, t2);
    } else {
        set_x(cpu, xra, (t3 & 0xFFFF0000u) | (t2 >> 16));
    }
}

static void mxu_d16mac_exec(MipsCpu *cpu, uint32_t inst, bool fractional, bool packed) {
    uint32_t xra = ext32(inst, 6, 4);
    uint32_t xrb = ext32(inst, 10, 4);
    uint32_t xrc = ext32(inst, 14, 4);
    uint32_t xrd = ext32(inst, 18, 4);
    uint32_t optn2 = ext32(inst, 22, 2);
    uint32_t aptn2 = ext32(inst, 24, 2);

    uint32_t vb = get_x(cpu, xrb);
    uint32_t vc = get_x(cpu, xrc);
    int32_t b0 = (int16_t)(vb & 0xFFFFu), b1 = (int16_t)(vb >> 16);
    int32_t c0 = (int16_t)(vc & 0xFFFFu), c1 = (int16_t)(vc >> 16);

    uint32_t t3 = 0, t2 = 0;
    switch (optn2) {
    case 0: t3 = (uint32_t)(b1 * c1); t2 = (uint32_t)(b0 * c0); break;
    case 1: t3 = (uint32_t)(b0 * c1); t2 = (uint32_t)(b0 * c0); break;
    case 2: t3 = (uint32_t)(b1 * c1); t2 = (uint32_t)(b1 * c0); break;
    case 3: t3 = (uint32_t)(b0 * c1); t2 = (uint32_t)(b1 * c0); break;
    }
    if (fractional) {
        t3 <<= 1;
        t2 <<= 1;
    }
    uint32_t va = get_x(cpu, xra);
    uint32_t vd = get_x(cpu, xrd);
    t3 = (aptn2 & 2u) ? (va - t3) : (va + t3);
    t2 = (aptn2 & 1u) ? (vd - t2) : (vd + t2);

    if (fractional && (cpu->mxu[16] & 0x2u)) {
        if (packed) {
            uint32_t bias = cpu->mxu[16] & 0x4u;
            if (bias || (t3 & 0x1FFFFu) != 0x8000u) t3 += 0x8000u;
            if (bias || (t2 & 0x1FFFFu) != 0x8000u) t2 += 0x8000u;
        } else {
            t3 += 0x8000u;
            t2 += 0x8000u;
        }
    }
    if (!packed) {
        set_x(cpu, xra, t3);
        set_x(cpu, xrd, t2);
    } else {
        set_x(cpu, xra, (t3 & 0xFFFF0000u) | (t2 >> 16));
    }
}

bool mxu_exec(MipsCpu *cpu, uint32_t inst) {
    uint32_t fn = inst & 0x3Fu;

    /* S32M2I and S32I2M always execute regardless of MXU_EN */
    if (fn == 0x2Eu) { /* S32M2I */
        uint32_t xra = ext32(inst, 6, 5);
        uint32_t rb  = ext32(inst, 16, 5);
        uint32_t v = (xra <= 15u) ? get_x(cpu, xra) : (xra == 16u ? cpu->mxu[16] : 0u);
        set_g(cpu, rb, v);
        return true;
    }
    if (fn == 0x2Fu) { /* S32I2M */
        uint32_t xra = ext32(inst, 6, 5);
        uint32_t rb  = ext32(inst, 16, 5);
        uint32_t v = cpu->gpr[rb];
        if (xra <= 15u) set_x(cpu, xra, v);
        else if (xra == 16u) cpu->mxu[16] = v;
        return true;
    }

    /* All other MXU ops are NOPs when MXU_EN (bit 0 of X16/CR) is 0 */
    if ((cpu->mxu[16] & 1u) == 0u) {
        return true;
    }

    switch (fn) {
    case 0x00: /* S32MADD */
    case 0x01: /* S32MADDU */
    case 0x04: /* S32MSUB */
    case 0x05: { /* S32MSUBU */
        if (ext32(inst, 14, 2) != 2u) return false;
        uint32_t xra = ext32(inst, 6, 4);
        uint32_t xrd = ext32(inst, 10, 4);
        uint32_t rb  = ext32(inst, 16, 5);
        uint32_t rc  = ext32(inst, 21, 5);
        if (rb == 0 || rc == 0 || (xra == 0 && xrd == 0)) return true;
        bool sub = (fn == 0x04 || fn == 0x05);
        bool uns = (fn == 0x01 || fn == 0x05);
        uint64_t prod = uns
            ? ((uint64_t)cpu->gpr[rb] * (uint64_t)cpu->gpr[rc])
            : (uint64_t)((int64_t)(int32_t)cpu->gpr[rb] * (int64_t)(int32_t)cpu->gpr[rc]);
        uint64_t acc = ((uint64_t)get_x(cpu, xra) << 32) | (uint64_t)get_x(cpu, xrd);
        acc = sub ? (acc - prod) : (acc + prod);
        uint32_t hi = (uint32_t)(acc >> 32);
        uint32_t lo = (uint32_t)acc;
        cpu->hi = hi;
        cpu->lo = lo;
        set_x(cpu, xrd, lo);
        set_x(cpu, xra, hi);
        return true;
    }

    case 0x03: { /* POOL00 */
        uint32_t sub = ext32(inst, 18, 3);
        uint32_t pad = ext32(inst, 21, 5);
        uint32_t xrc = ext32(inst, 14, 4);
        uint32_t xrb = ext32(inst, 10, 4);
        uint32_t xra = ext32(inst, 6, 4);
        if (pad != 0 || xra == 0) return true;
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        uint32_t res = 0;
        switch (sub) {
        case 0: res = ((int32_t)vb > (int32_t)vc) ? vb : vc; break; /* S32MAX */
        case 1: res = ((int32_t)vb < (int32_t)vc) ? vb : vc; break; /* S32MIN */
        case 2: { /* D16MAX */
            int16_t b0 = (int16_t)(vb & 0xFFFFu), b1 = (int16_t)(vb >> 16);
            int16_t c0 = (int16_t)(vc & 0xFFFFu), c1 = (int16_t)(vc >> 16);
            uint16_t r0 = (uint16_t)(b0 > c0 ? b0 : c0);
            uint16_t r1 = (uint16_t)(b1 > c1 ? b1 : c1);
            res = ((uint32_t)r1 << 16) | r0;
            break;
        }
        case 3: { /* D16MIN */
            int16_t b0 = (int16_t)(vb & 0xFFFFu), b1 = (int16_t)(vb >> 16);
            int16_t c0 = (int16_t)(vc & 0xFFFFu), c1 = (int16_t)(vc >> 16);
            uint16_t r0 = (uint16_t)(b0 < c0 ? b0 : c0);
            uint16_t r1 = (uint16_t)(b1 < c1 ? b1 : c1);
            res = ((uint32_t)r1 << 16) | r0;
            break;
        }
        case 4: /* Q8MAX */
            for (int i = 0; i < 4; i++) {
                int8_t b = (int8_t)((vb >> (8 * i)) & 0xFFu);
                int8_t c = (int8_t)((vc >> (8 * i)) & 0xFFu);
                res |= ((uint32_t)(uint8_t)(b > c ? b : c)) << (8 * i);
            }
            break;
        case 5: /* Q8MIN */
            for (int i = 0; i < 4; i++) {
                int8_t b = (int8_t)((vb >> (8 * i)) & 0xFFu);
                int8_t c = (int8_t)((vc >> (8 * i)) & 0xFFu);
                res |= ((uint32_t)(uint8_t)(b < c ? b : c)) << (8 * i);
            }
            break;
        case 6: /* Q8SLT */
            for (int i = 0; i < 4; i++) {
                int8_t b = (int8_t)((vb >> (8 * i)) & 0xFFu);
                int8_t c = (int8_t)((vc >> (8 * i)) & 0xFFu);
                if (b < c) res |= (1u << (8 * i));
            }
            break;
        case 7: /* Q8SLTU */
            for (int i = 0; i < 4; i++) {
                uint8_t b = (uint8_t)((vb >> (8 * i)) & 0xFFu);
                uint8_t c = (uint8_t)((vc >> (8 * i)) & 0xFFu);
                if (b < c) res |= (1u << (8 * i));
            }
            break;
        }
        set_x(cpu, xra, res);
        return true;
    }

    case 0x06: { /* POOL01 */
        uint32_t sub = ext32(inst, 18, 3);
        uint32_t pad = ext32(inst, 21, 5);
        uint32_t xrc = ext32(inst, 14, 4);
        uint32_t xrb = ext32(inst, 10, 4);
        uint32_t xra = ext32(inst, 6, 4);
        if (sub == 7u) { /* Q8ADD */
            uint32_t qpad = ext32(inst, 21, 3);
            uint32_t aptn2 = ext32(inst, 24, 2);
            if (qpad != 0 || xra == 0) return true;
            uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc), res = 0;
            for (int i = 0; i < 4; i++) {
                uint32_t b = (vb >> (8 * i)) & 0xFFu;
                uint32_t c = (vc >> (8 * i)) & 0xFFu;
                bool is_sub = (i < 2) ? (aptn2 & 1u) : (aptn2 & 2u);
                uint32_t r = (is_sub ? (b - c) : (b + c)) & 0xFFu;
                res |= (r << (8 * i));
            }
            set_x(cpu, xra, res);
            return true;
        }
        if (pad != 0 || xra == 0) return true;
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc), res = 0;
        switch (sub) {
        case 0: res = ((int32_t)vb < (int32_t)vc) ? 1u : 0u; break; /* S32SLT */
        case 1: { /* D16SLT */
            int16_t b0 = (int16_t)(vb & 0xFFFFu), b1 = (int16_t)(vb >> 16);
            int16_t c0 = (int16_t)(vc & 0xFFFFu), c1 = (int16_t)(vc >> 16);
            res = ((b1 < c1 ? 1u : 0u) << 16) | (b0 < c0 ? 1u : 0u);
            break;
        }
        case 2: /* D16AVG */
        case 3: { /* D16AVGR */
            int32_t rnd = (sub == 3) ? 1 : 0;
            int32_t b0 = (int16_t)(vb & 0xFFFFu), b1 = (int16_t)(vb >> 16);
            int32_t c0 = (int16_t)(vc & 0xFFFFu), c1 = (int16_t)(vc >> 16);
            uint16_t r0 = (uint16_t)((uint32_t)(b0 + c0 + rnd) >> 1);
            uint16_t r1 = (uint16_t)((uint32_t)(b1 + c1 + rnd) >> 1);
            res = ((uint32_t)r1 << 16) | r0;
            break;
        }
        case 4: /* Q8AVG */
        case 5: { /* Q8AVGR */
            uint32_t rnd = (sub == 5) ? 1u : 0u;
            for (int i = 0; i < 4; i++) {
                uint32_t b = (vb >> (8 * i)) & 0xFFu;
                uint32_t c = (vc >> (8 * i)) & 0xFFu;
                uint32_t r = ((b + c + rnd) >> 1) & 0xFFu;
                res |= (r << (8 * i));
            }
            break;
        }
        default: return false;
        }
        set_x(cpu, xra, res);
        return true;
    }

    case 0x07: { /* POOL02 */
        uint32_t sub = ext32(inst, 18, 3);
        uint32_t xrc = ext32(inst, 14, 4);
        uint32_t xrb = ext32(inst, 10, 4);
        uint32_t xra = ext32(inst, 6, 4);
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc), res = 0;
        switch (sub) {
        case 0: /* S32CPS */
            if (ext32(inst, 21, 5) != 0) return true;
            res = ((int32_t)vc < 0) ? (uint32_t)(-(int32_t)vb) : vb;
            break;
        case 2: { /* D16CPS */
            if (ext32(inst, 21, 5) != 0) return true;
            int16_t b0 = (int16_t)(vb & 0xFFFFu), b1 = (int16_t)(vb >> 16);
            int16_t c0 = (int16_t)(vc & 0xFFFFu), c1 = (int16_t)(vc >> 16);
            uint16_t r0 = (c0 < 0) ? (uint16_t)(-b0) : (uint16_t)b0;
            uint16_t r1 = (c1 < 0) ? (uint16_t)(-b1) : (uint16_t)b1;
            res = ((uint32_t)r1 << 16) | r0;
            break;
        }
        case 4: /* Q8ABD */
            if (ext32(inst, 21, 3) != 0) return true;
            for (int i = 0; i < 4; i++) {
                int32_t b = (int32_t)((vb >> (8 * i)) & 0xFFu);
                int32_t c = (int32_t)((vc >> (8 * i)) & 0xFFu);
                int32_t d = b - c;
                if (d < 0) d = -d;
                res |= ((uint32_t)(d & 0xFF)) << (8 * i);
            }
            break;
        case 6: { /* Q16SAT */
            if (ext32(inst, 21, 3) != 0) return true;
            uint32_t b1 = clamp_u8((int16_t)(vb >> 16));
            uint32_t b0 = clamp_u8((int16_t)(vb & 0xFFFFu));
            uint32_t c1 = clamp_u8((int16_t)(vc >> 16));
            uint32_t c0 = clamp_u8((int16_t)(vc & 0xFFFFu));
            res = (b1 << 24) | (b0 << 16) | (c1 << 8) | c0;
            break;
        }
        default: return false;
        }
        set_x(cpu, xra, res);
        return true;
    }

    case 0x08: mxu_d16mul_exec(cpu, inst, false, false); return true; /* D16MUL */
    case 0x09: { /* POOL03 */
        uint32_t sub = ext32(inst, 24, 2);
        if (sub == 0) mxu_d16mul_exec(cpu, inst, true, true);       /* D16MULF */
        else if (sub == 1) mxu_d16mul_exec(cpu, inst, true, false); /* D16MULE */
        else return false;
        return true;
    }
    case 0x0A: mxu_d16mac_exec(cpu, inst, false, false); return true; /* D16MAC */
    case 0x0B: mxu_d16mac_exec(cpu, inst, true, true);   return true; /* D16MACF */
    case 0x0F: mxu_d16mac_exec(cpu, inst, true, false);  return true; /* D16MACE */

    case 0x0C: { /* D16MADL */
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4);
        uint32_t xrc = ext32(inst, 14, 4), xrd = ext32(inst, 18, 4);
        uint32_t optn2 = ext32(inst, 22, 2), aptn2 = ext32(inst, 24, 2);
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc), va = get_x(cpu, xra);
        int32_t b0 = (int16_t)(vb & 0xFFFFu), b1 = (int16_t)(vb >> 16);
        int32_t c0 = (int16_t)(vc & 0xFFFFu), c1 = (int16_t)(vc >> 16);
        uint32_t p1 = 0, p0 = 0;
        switch (optn2) {
        case 0: p1 = (uint32_t)(b1 * c1); p0 = (uint32_t)(b0 * c0); break;
        case 1: p1 = (uint32_t)(b0 * c1); p0 = (uint32_t)(b0 * c0); break;
        case 2: p1 = (uint32_t)(b1 * c1); p0 = (uint32_t)(b1 * c0); break;
        case 3: p1 = (uint32_t)(b0 * c1); p0 = (uint32_t)(b1 * c0); break;
        }
        p1 &= 0xFFFFu; p0 &= 0xFFFFu;
        uint32_t a1 = va >> 16, a0 = va & 0xFFFFu;
        uint32_t r1 = (aptn2 & 2u) ? (a1 - p1) : (a1 + p1);
        uint32_t r0 = (aptn2 & 1u) ? (a0 - p0) : (a0 + p0);
        set_x(cpu, xrd, ((r1 & 0xFFFFu) << 16) | (r0 & 0xFFFFu));
        return true;
    }

    case 0x0D: { /* S16MAD */
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4);
        uint32_t xrc = ext32(inst, 14, 4), xrd = ext32(inst, 18, 4);
        uint32_t optn2 = ext32(inst, 22, 2), aptn1 = ext32(inst, 24, 1);
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        int32_t b0 = (int16_t)(vb & 0xFFFFu), b1 = (int16_t)(vb >> 16);
        int32_t c0 = (int16_t)(vc & 0xFFFFu), c1 = (int16_t)(vc >> 16);
        int32_t p = 0;
        switch (optn2) {
        case 0: p = b1 * c1; break;
        case 1: p = b0 * c0; break;
        case 2: p = b1 * c0; break;
        case 3: p = b0 * c1; break;
        }
        uint32_t va = get_x(cpu, xra);
        set_x(cpu, xrd, aptn1 ? (va - (uint32_t)p) : (va + (uint32_t)p));
        return true;
    }

    case 0x0E: { /* Q16ADD */
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4);
        uint32_t xrc = ext32(inst, 14, 4), xrd = ext32(inst, 18, 4);
        uint32_t optn2 = ext32(inst, 22, 2), aptn2 = ext32(inst, 24, 2);
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        uint32_t b0 = vb & 0xFFFFu, b1 = vb >> 16;
        uint32_t c0 = vc & 0xFFFFu, c1 = vc >> 16;
        uint32_t t4 = (optn2 & 1u) ? b0 : b1;
        uint32_t t5 = (optn2 & 2u) ? b1 : b0;
        uint32_t r_a1 = (aptn2 & 2u) ? (t4 - c1) : (t4 + c1);
        uint32_t r_a0 = (aptn2 & 2u) ? (t5 - c0) : (t5 + c0);
        uint32_t r_d1 = (aptn2 & 1u) ? (t4 - c1) : (t4 + c1);
        uint32_t r_d0 = (aptn2 & 1u) ? (t5 - c0) : (t5 + c0);
        set_x(cpu, xra, ((r_a1 & 0xFFFFu) << 16) | (r_a0 & 0xFFFFu));
        set_x(cpu, xrd, ((r_d1 & 0xFFFFu) << 16) | (r_d0 & 0xFFFFu));
        return true;
    }

    case 0x10: /* S32LDD / S32LDDR */
    case 0x14: { /* S32LDI / S32LDIR */
        bool rev = ext32(inst, 20, 1) != 0;
        bool post = (fn == 0x14);
        uint32_t xra = ext32(inst, 6, 4);
        int32_t s12 = sext32(inst, 10, 10) * 4;
        uint32_t rb = ext32(inst, 21, 5);
        uint32_t addr = cpu->gpr[rb] + (uint32_t)s12;
        uint32_t val = mxu_read32(cpu, addr);
        if (rev) val = bswap32(val);
        set_x(cpu, xra, val);
        if (post) set_g(cpu, rb, addr);
        return true;
    }

    case 0x11: /* S32STD / S32STDR */
    case 0x15: { /* S32SDI / S32SDIR */
        bool rev = ext32(inst, 20, 1) != 0;
        bool post = (fn == 0x15);
        uint32_t xra = ext32(inst, 6, 4);
        int32_t s12 = sext32(inst, 10, 10) * 4;
        uint32_t rb = ext32(inst, 21, 5);
        uint32_t addr = cpu->gpr[rb] + (uint32_t)s12;
        uint32_t val = get_x(cpu, xra);
        if (rev) val = bswap32(val);
        mxu_write32(cpu, addr, val);
        if (post) set_g(cpu, rb, addr);
        return true;
    }

    case 0x12: /* S32LDDV / S32LDDVR */
    case 0x16: { /* S32LDIV / S32LDIVR */
        uint32_t sub = ext32(inst, 10, 4);
        uint32_t strd2 = ext32(inst, 14, 2);
        if (sub > 1u || strd2 > 2u) return false;
        bool post = (fn == 0x16);
        uint32_t xra = ext32(inst, 6, 4);
        uint32_t rc = ext32(inst, 16, 5);
        uint32_t rb = ext32(inst, 21, 5);
        uint32_t addr = cpu->gpr[rb] + (cpu->gpr[rc] << strd2);
        uint32_t val = mxu_read32(cpu, addr);
        if (sub == 1u) val = bswap32(val);
        set_x(cpu, xra, val);
        if (post) set_g(cpu, rb, addr);
        return true;
    }

    case 0x13: /* S32STDV / S32STDVR */
    case 0x17: { /* S32SDIV / S32SDIVR */
        uint32_t sub = ext32(inst, 10, 4);
        uint32_t strd2 = ext32(inst, 14, 2);
        if (sub > 1u || strd2 > 2u) return false;
        bool post = (fn == 0x17);
        uint32_t xra = ext32(inst, 6, 4);
        uint32_t rc = ext32(inst, 16, 5);
        uint32_t rb = ext32(inst, 21, 5);
        uint32_t addr = cpu->gpr[rb] + (cpu->gpr[rc] << strd2);
        uint32_t val = get_x(cpu, xra);
        if (sub == 1u) val = bswap32(val);
        mxu_write32(cpu, addr, val);
        if (post) set_g(cpu, rb, addr);
        return true;
    }

    case 0x18: { /* D32ADD / D32ADDC */
        uint32_t aptn2 = ext32(inst, 24, 2);
        uint32_t addc = ext32(inst, 22, 2);
        uint32_t xrd = ext32(inst, 18, 4), xrc = ext32(inst, 14, 4);
        uint32_t xrb = ext32(inst, 10, 4), xra = ext32(inst, 6, 4);
        if (addc > 1u || (xra == 0 && xrd == 0)) return true;
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        uint32_t cr = cpu->mxu[16];
        if (addc == 1u) {
            if (xra != 0) set_x(cpu, xra, get_x(cpu, xra) + vb + ((cr >> 31) & 1u));
            if (xrd != 0) set_x(cpu, xrd, get_x(cpu, xrd) + vc + ((cr >> 30) & 1u));
        } else {
            if (xra != 0) {
                uint32_t res, carry;
                if (aptn2 & 2u) { res = vb - vc; carry = (vb > vc) ? 1u : 0u; }
                else            { res = vb + vc; carry = (vb > res) ? 1u : 0u; }
                cr = (cr & 0x7FFFFFFFu) | (carry << 31);
                set_x(cpu, xra, res);
            }
            if (xrd != 0) {
                uint32_t res, carry;
                if (aptn2 & 1u) { res = vb - vc; carry = (vb > vc) ? 1u : 0u; }
                else            { res = vb + vc; carry = (vb > res) ? 1u : 0u; }
                cr = (cr & 0xBFFFFFFFu) | (carry << 30);
                set_x(cpu, xrd, res);
            }
            cpu->mxu[16] = cr;
        }
        return true;
    }

    case 0x19: { /* POOL12: D32ACC / D32ACCM / D32ASUM */
        uint32_t sub = ext32(inst, 22, 2);
        uint32_t aptn2 = ext32(inst, 24, 2);
        uint32_t xrd = ext32(inst, 18, 4), xrc = ext32(inst, 14, 4);
        uint32_t xrb = ext32(inst, 10, 4), xra = ext32(inst, 6, 4);
        if (sub > 2u) return false;
        if (xra == 0 && xrd == 0) return true;
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        if (sub == 0u) { /* D32ACC */
            if (xra != 0) set_x(cpu, xra, get_x(cpu, xra) + ((aptn2 & 2u) ? (vb - vc) : (vb + vc)));
            if (xrd != 0) set_x(cpu, xrd, get_x(cpu, xrd) + ((aptn2 & 1u) ? (vb - vc) : (vb + vc)));
        } else if (sub == 1u) { /* D32ACCM */
            if (xra != 0) {
                uint32_t d = vb + vc;
                set_x(cpu, xra, (aptn2 & 2u) ? (get_x(cpu, xra) - d) : (get_x(cpu, xra) + d));
            }
            if (xrd != 0) {
                uint32_t d = vb - vc;
                set_x(cpu, xrd, (aptn2 & 1u) ? (get_x(cpu, xrd) - d) : (get_x(cpu, xrd) + d));
            }
        } else { /* D32ASUM */
            if (xra != 0) set_x(cpu, xra, (aptn2 & 2u) ? (get_x(cpu, xra) - vb) : (get_x(cpu, xra) + vb));
            if (xrd != 0) set_x(cpu, xrd, (aptn2 & 1u) ? (get_x(cpu, xrd) - vc) : (get_x(cpu, xrd) + vc));
        }
        return true;
    }

    case 0x1B: { /* POOL13: Q16ACC / Q16ACCM / D16ASUM */
        uint32_t sub = ext32(inst, 22, 2);
        uint32_t aptn2 = ext32(inst, 24, 2);
        uint32_t xrd = ext32(inst, 18, 4), xrc = ext32(inst, 14, 4);
        uint32_t xrb = ext32(inst, 10, 4), xra = ext32(inst, 6, 4);
        if (sub > 2u) return false;
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        if (sub == 0u) { /* Q16ACC */
            uint32_t b0 = vb & 0xFFFFu, b1 = vb >> 16, c0 = vc & 0xFFFFu, c1 = vc >> 16;
            uint32_t s3 = (aptn2 & 1u) ? (b1 - c1) : (b1 + c1);
            uint32_t s2 = (aptn2 & 1u) ? (b0 - c0) : (b0 + c0);
            uint32_t s1 = (aptn2 & 2u) ? (b1 - c1) : (b1 + c1);
            uint32_t s0 = (aptn2 & 2u) ? (b0 - c0) : (b0 + c0);
            if (xra != 0) {
                uint32_t va = get_x(cpu, xra);
                uint32_t r0 = ((va & 0xFFFFu) + s0) & 0xFFFFu;
                uint32_t r1 = ((va >> 16) + s1) & 0xFFFFu;
                set_x(cpu, xra, (r1 << 16) | r0);
            }
            if (xrd != 0) {
                uint32_t vd = get_x(cpu, xrd);
                uint32_t r0 = ((vd & 0xFFFFu) + s2) & 0xFFFFu;
                uint32_t r1 = ((vd >> 16) + s3) & 0xFFFFu;
                set_x(cpu, xrd, (r1 << 16) | r0);
            }
        } else if (sub == 1u) { /* Q16ACCM */
            if (xra != 0) {
                uint32_t b0 = vb & 0xFFFFu, b1 = vb >> 16, va = get_x(cpu, xra);
                uint32_t a0 = va & 0xFFFFu, a1 = va >> 16;
                uint32_t r0 = (aptn2 & 2u) ? (a0 - b0) : (a0 + b0);
                uint32_t r1 = (aptn2 & 2u) ? (a1 - b1) : (a1 + b1);
                set_x(cpu, xra, ((r1 & 0xFFFFu) << 16) | (r0 & 0xFFFFu));
            }
            if (xrd != 0) {
                uint32_t c0 = vc & 0xFFFFu, c1 = vc >> 16, vd = get_x(cpu, xrd);
                uint32_t a0 = vd & 0xFFFFu, a1 = vd >> 16;
                uint32_t r0 = (aptn2 & 1u) ? (a0 - c0) : (a0 + c0);
                uint32_t r1 = (aptn2 & 1u) ? (a1 - c1) : (a1 + c1);
                set_x(cpu, xrd, ((r1 & 0xFFFFu) << 16) | (r0 & 0xFFFFu));
            }
        } else { /* D16ASUM */
            if (xra != 0) {
                int32_t s = (int16_t)(vb & 0xFFFFu) + (int16_t)(vb >> 16);
                uint32_t va = get_x(cpu, xra);
                set_x(cpu, xra, (aptn2 & 2u) ? (va - (uint32_t)s) : (va + (uint32_t)s));
            }
            if (xrd != 0) {
                int32_t s = (int16_t)(vc & 0xFFFFu) + (int16_t)(vc >> 16);
                uint32_t vd = get_x(cpu, xrd);
                set_x(cpu, xrd, (aptn2 & 1u) ? (vd - (uint32_t)s) : (vd + (uint32_t)s));
            }
        }
        return true;
    }

    case 0x1C: /* POOL14: Q8ADDE / D8SUM / D8SUMC */
    case 0x1D: { /* Q8ACCE */
        uint32_t sub = (fn == 0x1D) ? 0u : ext32(inst, 22, 2);
        bool acc = (fn == 0x1D);
        uint32_t xrd = ext32(inst, 18, 4), xrc = ext32(inst, 14, 4);
        uint32_t xrb = ext32(inst, 10, 4), xra = ext32(inst, 6, 4);
        if (sub == 0u) { /* Q8ADDE / Q8ACCE */
            uint32_t aptn2 = ext32(inst, 24, 2);
            uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
            if (xrb == 0 && xrc == 0) {
                set_x(cpu, xra, 0); set_x(cpu, xrd, 0);
                return true;
            }
            if (xra != 0) {
                uint32_t b2 = (vb >> 16) & 0xFFu, c2 = (vc >> 16) & 0xFFu;
                uint32_t b3 = (vb >> 24) & 0xFFu, c3 = (vc >> 24) & 0xFFu;
                uint32_t r0 = (aptn2 & 2u) ? (b2 - c2) : (b2 + c2);
                uint32_t r1 = (aptn2 & 2u) ? (b3 - c3) : (b3 + c3);
                if (acc) {
                    uint32_t va = get_x(cpu, xra);
                    r0 += (va & 0xFFFFu); r1 += (va >> 16);
                }
                set_x(cpu, xra, ((r1 & 0xFFFFu) << 16) | (r0 & 0xFFFFu));
            }
            if (xrd != 0) {
                uint32_t b0 = vb & 0xFFu, c0 = vc & 0xFFu;
                uint32_t b1 = (vb >> 8) & 0xFFu, c1 = (vc >> 8) & 0xFFu;
                uint32_t r0 = (aptn2 & 1u) ? (b0 - c0) : (b0 + c0);
                uint32_t r1 = (aptn2 & 1u) ? (b1 - c1) : (b1 + c1);
                if (acc) {
                    uint32_t vd = get_x(cpu, xrd);
                    r0 += (vd & 0xFFFFu); r1 += (vd >> 16);
                }
                set_x(cpu, xrd, ((r1 & 0xFFFFu) << 16) | (r0 & 0xFFFFu));
            }
            return true;
        } else if (sub == 1u || sub == 2u) { /* D8SUM / D8SUMC */
            if (ext32(inst, 24, 2) != 0 || ext32(inst, 18, 4) != 0 || xra == 0) return true;
            uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
            uint32_t sb = (vb & 0xFFu) + ((vb >> 8) & 0xFFu) + ((vb >> 16) & 0xFFu) + ((vb >> 24) & 0xFFu);
            uint32_t sc = (vc & 0xFFu) + ((vc >> 8) & 0xFFu) + ((vc >> 16) & 0xFFu) + ((vc >> 24) & 0xFFu);
            if (sub == 2u) { sb += 2u; sc += 2u; }
            set_x(cpu, xra, (sb << 16) | (sc & 0xFFFFu));
            return true;
        }
        return false;
    }

    case 0x22: /* S8LDD */
    case 0x24: { /* S8LDI */
        bool post = (fn == 0x24);
        uint32_t xra = ext32(inst, 6, 4);
        int32_t s8 = (int8_t)ext32(inst, 10, 8);
        uint32_t optn3 = ext32(inst, 18, 3);
        uint32_t rb = ext32(inst, 21, 5);
        uint32_t addr = cpu->gpr[rb] + (uint32_t)s8;
        if (post) set_g(cpu, rb, addr);
        uint8_t b = mxu_read8(cpu, addr);
        uint32_t va = get_x(cpu, xra);
        uint32_t res = 0;
        switch (optn3) {
        case 0: res = (va & 0xFFFFFF00u) | b; break;
        case 1: res = (va & 0xFFFF00FFu) | ((uint32_t)b << 8); break;
        case 2: res = (va & 0xFF00FFFFu) | ((uint32_t)b << 16); break;
        case 3: res = (va & 0x00FFFFFFu) | ((uint32_t)b << 24); break;
        case 4: res = ((uint32_t)b << 16) | b; break;
        case 5: res = ((uint32_t)b << 24) | ((uint32_t)b << 8); break;
        case 6: { uint32_t sb = (uint32_t)(int32_t)(int8_t)b; res = (sb & 0xFF00FFFFu) | (sb << 16); break; }
        case 7: res = (uint32_t)b * 0x01010101u; break;
        }
        set_x(cpu, xra, res);
        return true;
    }

    case 0x23: /* S8STD */
    case 0x25: { /* S8SDI */
        bool post = (fn == 0x25);
        uint32_t xra = ext32(inst, 6, 4);
        int32_t s8 = (int8_t)ext32(inst, 10, 8);
        uint32_t optn3 = ext32(inst, 18, 3);
        uint32_t rb = ext32(inst, 21, 5);
        if (optn3 > 3u) return true;
        uint32_t addr = cpu->gpr[rb] + (uint32_t)s8;
        if (post) set_g(cpu, rb, addr);
        uint8_t b = (uint8_t)((get_x(cpu, xra) >> (8u * optn3)) & 0xFFu);
        mxu_write8(cpu, addr, b);
        return true;
    }

    case 0x26: { /* POOL15 */
        uint32_t sub = ext32(inst, 14, 2);
        uint32_t xra = ext32(inst, 6, 4), xrd = ext32(inst, 10, 4);
        if (sub == 0u || sub == 1u) { /* S32MUL / S32MULU */
            uint32_t rs = ext32(inst, 16, 5), rt = ext32(inst, 21, 5);
            uint64_t p = (sub == 1u)
                ? ((uint64_t)cpu->gpr[rs] * (uint64_t)cpu->gpr[rt])
                : (uint64_t)((int64_t)(int32_t)cpu->gpr[rs] * (int64_t)(int32_t)cpu->gpr[rt]);
            uint32_t hi = (uint32_t)(p >> 32), lo = (uint32_t)p;
            cpu->hi = hi; cpu->lo = lo;
            set_x(cpu, xra, hi); set_x(cpu, xrd, lo);
        } else if (sub == 2u) { /* S32EXTR */
            uint32_t bits5 = ext32(inst, 16, 5), rs = ext32(inst, 21, 5);
            if (bits5 == 0) { set_x(cpu, xra, 0); return true; }
            uint64_t pair = ((uint64_t)get_x(cpu, xra) << 32) | (uint64_t)get_x(cpu, xrd);
            uint32_t sh = 64u - (cpu->gpr[rs] & 0x1Fu) - bits5;
            uint32_t val = (uint32_t)((sh < 64u) ? (pair >> sh) : 0ULL);
            uint32_t mask = (bits5 == 32u) ? 0xFFFFFFFFu : ((1u << bits5) - 1u);
            set_x(cpu, xra, val & mask);
        } else { /* S32EXTRV */
            uint32_t rt = ext32(inst, 16, 5), rs = ext32(inst, 21, 5);
            uint32_t nbits = cpu->gpr[rt] & 0x1Fu;
            if (cpu->gpr[rt] == 0) { set_x(cpu, xra, 0); return true; }
            if (nbits == 0) nbits = 32u;
            uint64_t pair = ((uint64_t)get_x(cpu, xra) << 32) | (uint64_t)get_x(cpu, xrd);
            uint32_t sh = 64u - (cpu->gpr[rs] & 0x1Fu) - nbits;
            uint32_t val = (uint32_t)((sh < 64u) ? (pair >> sh) : 0ULL);
            uint32_t mask = (nbits >= 32u) ? 0xFFFFFFFFu : ((1u << nbits) - 1u);
            set_x(cpu, xra, val & mask);
        }
        return true;
    }

    case 0x27: { /* POOL16 */
        uint32_t sub = ext32(inst, 18, 3);
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4), xrc = ext32(inst, 14, 4);
        switch (sub) {
        case 0: { /* D32SARW */
            uint32_t rb = ext32(inst, 21, 5);
            uint32_t sh = cpu->gpr[rb] & 0x0Fu;
            uint32_t vb = (uint32_t)((int32_t)get_x(cpu, xrb) >> sh);
            uint32_t vc = (uint32_t)((int32_t)get_x(cpu, xrc) >> sh);
            set_x(cpu, xra, ((vb & 0xFFFFu) << 16) | (vc & 0xFFFFu));
            return true;
        }
        case 1: { /* S32ALN */
            uint32_t rs = ext32(inst, 21, 5);
            uint32_t sh = cpu->gpr[rs] & 0x07u;
            if (sh >= 5u) return true;
            uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
            if (sh == 0u) set_x(cpu, xra, vb);
            else if (sh == 4u) set_x(cpu, xra, vc);
            else set_x(cpu, xra, (vb << (sh * 8u)) | (vc >> (32u - sh * 8u)));
            return true;
        }
        case 2: { /* S32ALNI */
            if (ext32(inst, 21, 2) != 0) return true;
            uint32_t optn3 = ext32(inst, 23, 3);
            uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
            if (optn3 == 0u) set_x(cpu, xra, vb);
            else if (optn3 == 4u) set_x(cpu, xra, vc);
            else if (optn3 < 4u) set_x(cpu, xra, (vb << (optn3 * 8u)) | (vc >> (32u - optn3 * 8u)));
            return true;
        }
        case 3: { /* S32LUI */
            if (ext32(inst, 21, 2) != 0) return true;
            uint32_t s8 = ext32(inst, 10, 8);
            uint32_t optn3 = ext32(inst, 23, 3);
            uint32_t res = 0;
            switch (optn3) {
            case 0: res = s8; break;
            case 1: res = s8 << 8; break;
            case 2: res = s8 << 16; break;
            case 3: res = s8 << 24; break;
            case 4: res = (s8 << 16) | s8; break;
            case 5: res = (s8 << 24) | (s8 << 8); break;
            case 6: { uint32_t s16 = (uint16_t)(int16_t)(int8_t)s8; res = (s16 << 16) | s16; break; }
            case 7: res = s8 * 0x01010101u; break;
            }
            set_x(cpu, xra, res);
            return true;
        }
        case 4: if (ext32(inst, 21, 5) == 0) set_x(cpu, xra, ~(get_x(cpu, xrb) | get_x(cpu, xrc))); return true; /* S32NOR */
        case 5: if (ext32(inst, 21, 5) == 0) set_x(cpu, xra, get_x(cpu, xrb) & get_x(cpu, xrc)); return true;    /* S32AND */
        case 6: if (ext32(inst, 21, 5) == 0) set_x(cpu, xra, get_x(cpu, xrb) | get_x(cpu, xrc)); return true;    /* S32OR */
        case 7: if (ext32(inst, 21, 5) == 0) set_x(cpu, xra, get_x(cpu, xrb) ^ get_x(cpu, xrc)); return true;    /* S32XOR */
        }
        return false;
    }

    case 0x28: { /* POOL17: LXB / LXH / LXW / LXBU / LXHU */
        uint32_t sub = ext32(inst, 6, 3);
        uint32_t strd2 = ext32(inst, 9, 2);
        if (strd2 > 2u) return false;
        uint32_t ra = ext32(inst, 11, 5), rc = ext32(inst, 16, 5), rb = ext32(inst, 21, 5);
        uint32_t addr = cpu->gpr[rb] + (cpu->gpr[rc] << strd2);
        switch (sub) {
        case 0: set_g(cpu, ra, (uint32_t)(int32_t)(int8_t)mxu_read8(cpu, addr)); return true;
        case 1: set_g(cpu, ra, (uint32_t)(int32_t)(int16_t)mxu_read16(cpu, addr)); return true;
        case 3: set_g(cpu, ra, mxu_read32(cpu, addr)); return true;
        case 4: set_g(cpu, ra, (uint32_t)mxu_read8(cpu, addr)); return true;
        case 5: set_g(cpu, ra, (uint32_t)mxu_read16(cpu, addr)); return true;
        default: return false;
        }
    }

    case 0x2A: /* S16LDD */
    case 0x2C: { /* S16LDI */
        bool post = (fn == 0x2C);
        uint32_t xra = ext32(inst, 6, 4);
        int32_t s10 = sext32(inst, 10, 9) * 2;
        uint32_t optn2 = ext32(inst, 19, 2);
        uint32_t rb = ext32(inst, 21, 5);
        uint32_t addr = cpu->gpr[rb] + (uint32_t)s10;
        if (post) set_g(cpu, rb, addr);
        uint16_t w = mxu_read16(cpu, addr);
        uint32_t va = get_x(cpu, xra);
        switch (optn2) {
        case 0: set_x(cpu, xra, (va & 0xFFFF0000u) | w); break;
        case 1: set_x(cpu, xra, (va & 0x0000FFFFu) | ((uint32_t)w << 16)); break;
        case 2: set_x(cpu, xra, (uint32_t)(int32_t)(int16_t)w); break;
        case 3: set_x(cpu, xra, ((uint32_t)w << 16) | w); break;
        }
        return true;
    }

    case 0x2B: /* S16STD */
    case 0x2D: { /* S16SDI */
        bool post = (fn == 0x2D);
        uint32_t xra = ext32(inst, 6, 4);
        int32_t s10 = sext32(inst, 10, 9) * 2;
        uint32_t optn2 = ext32(inst, 19, 2);
        uint32_t rb = ext32(inst, 21, 5);
        if (optn2 > 1u) return true;
        uint32_t addr = cpu->gpr[rb] + (uint32_t)s10;
        if (post) set_g(cpu, rb, addr);
        uint16_t w = (uint16_t)((get_x(cpu, xra) >> (16u * optn2)) & 0xFFFFu);
        mxu_write16(cpu, addr, w);
        return true;
    }

    case 0x30: /* D32SLL */
    case 0x31: /* D32SLR */
    case 0x33: { /* D32SAR */
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4);
        uint32_t xrc = ext32(inst, 14, 4), xrd = ext32(inst, 18, 4);
        uint32_t sft4 = ext32(inst, 22, 4);
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        if (fn == 0x30) { vb <<= sft4; vc <<= sft4; }
        else if (fn == 0x31) { vb >>= sft4; vc >>= sft4; }
        else { vb = (uint32_t)((int32_t)vb >> sft4); vc = (uint32_t)((int32_t)vc >> sft4); }
        set_x(cpu, xra, vb); set_x(cpu, xrd, vc);
        return true;
    }

    case 0x32: { /* D32SARL */
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4), xrc = ext32(inst, 14, 4);
        uint32_t sft4 = ext32(inst, 21, 5) >> 1;
        uint32_t vb = (uint32_t)((int32_t)get_x(cpu, xrb) >> sft4);
        uint32_t vc = (uint32_t)((int32_t)get_x(cpu, xrc) >> sft4);
        set_x(cpu, xra, ((vb & 0xFFFFu) << 16) | (vc & 0xFFFFu));
        return true;
    }

    case 0x34: /* Q16SLL */
    case 0x35: /* Q16SLR */
    case 0x37: { /* Q16SAR */
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4);
        uint32_t xrc = ext32(inst, 14, 4), xrd = ext32(inst, 18, 4);
        uint32_t sft4 = ext32(inst, 22, 4);
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        uint32_t b0 = vb & 0xFFFFu, b1 = vb >> 16, c0 = vc & 0xFFFFu, c1 = vc >> 16;
        if (fn == 0x34) {
            b0 <<= sft4; b1 <<= sft4; c0 <<= sft4; c1 <<= sft4;
        } else if (fn == 0x35) {
            b0 >>= sft4; b1 >>= sft4; c0 >>= sft4; c1 >>= sft4;
        } else {
            b0 = (uint32_t)((int16_t)b0 >> sft4); b1 = (uint32_t)((int16_t)b1 >> sft4);
            c0 = (uint32_t)((int16_t)c0 >> sft4); c1 = (uint32_t)((int16_t)c1 >> sft4);
        }
        set_x(cpu, xra, ((b1 & 0xFFFFu) << 16) | (b0 & 0xFFFFu));
        set_x(cpu, xrd, ((c1 & 0xFFFFu) << 16) | (c0 & 0xFFFFu));
        return true;
    }

    case 0x36: { /* POOL18 */
        uint32_t sub = ext32(inst, 18, 3);
        uint32_t xra = ext32(inst, 10, 4), xrd = ext32(inst, 14, 4), rs = ext32(inst, 21, 5);
        uint32_t sh = cpu->gpr[rs] & 0x0Fu;
        uint32_t va = get_x(cpu, xra), vd = get_x(cpu, xrd);
        switch (sub) {
        case 0: set_x(cpu, xra, va << sh); set_x(cpu, xrd, vd << sh); return true;
        case 1: set_x(cpu, xra, va >> sh); set_x(cpu, xrd, vd >> sh); return true;
        case 3: set_x(cpu, xra, (uint32_t)((int32_t)va >> sh)); set_x(cpu, xrd, (uint32_t)((int32_t)vd >> sh)); return true;
        case 4: {
            uint32_t a0 = (va & 0xFFFFu) << sh, a1 = (va >> 16) << sh;
            uint32_t d0 = (vd & 0xFFFFu) << sh, d1 = (vd >> 16) << sh;
            set_x(cpu, xra, ((a1 & 0xFFFFu) << 16) | (a0 & 0xFFFFu));
            set_x(cpu, xrd, ((d1 & 0xFFFFu) << 16) | (d0 & 0xFFFFu));
            return true;
        }
        case 5: {
            uint32_t a0 = (va & 0xFFFFu) >> sh, a1 = (va >> 16) >> sh;
            uint32_t d0 = (vd & 0xFFFFu) >> sh, d1 = (vd >> 16) >> sh;
            set_x(cpu, xra, (a1 << 16) | a0);
            set_x(cpu, xrd, (d1 << 16) | d0);
            return true;
        }
        case 7: {
            uint32_t a0 = (uint32_t)((int16_t)(va & 0xFFFFu) >> sh);
            uint32_t a1 = (uint32_t)((int16_t)(va >> 16) >> sh);
            uint32_t d0 = (uint32_t)((int16_t)(vd & 0xFFFFu) >> sh);
            uint32_t d1 = (uint32_t)((int16_t)(vd >> 16) >> sh);
            set_x(cpu, xra, ((a1 & 0xFFFFu) << 16) | (a0 & 0xFFFFu));
            set_x(cpu, xrd, ((d1 & 0xFFFFu) << 16) | (d0 & 0xFFFFu));
            return true;
        }
        default: return false;
        }
    }

    case 0x38: /* POOL19: Q8MUL / Q8MULSU */
    case 0x3A: { /* POOL21: Q8MAC / Q8MACSU */
        bool mac = (fn == 0x3A);
        uint32_t sub = mac ? ext32(inst, 22, 2) : ext32(inst, 22, 4);
        if (sub != 0u && sub != 2u) return false;
        bool su = (sub == 2u);
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4);
        uint32_t xrc = ext32(inst, 14, 4), xrd = ext32(inst, 18, 4);
        uint32_t aptn2 = ext32(inst, 24, 2);
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        uint32_t p[4];
        for (int i = 0; i < 4; i++) {
            int32_t b = su ? (int32_t)(int8_t)((vb >> (8 * i)) & 0xFFu)
                           : (int32_t)(uint8_t)((vb >> (8 * i)) & 0xFFu);
            int32_t c = (int32_t)(uint8_t)((vc >> (8 * i)) & 0xFFu);
            p[i] = (uint32_t)(b * c);
        }
        if (mac) {
            uint32_t vd = get_x(cpu, xrd), va = get_x(cpu, xra);
            uint32_t d0 = vd & 0xFFFFu, d1 = vd >> 16;
            uint32_t a0 = va & 0xFFFFu, a1 = va >> 16;
            p[0] = (aptn2 & 1u) ? (d0 - p[0]) : (d0 + p[0]);
            p[1] = (aptn2 & 1u) ? (d1 - p[1]) : (d1 + p[1]);
            p[2] = (aptn2 & 2u) ? (a0 - p[2]) : (a0 + p[2]);
            p[3] = (aptn2 & 2u) ? (a1 - p[3]) : (a1 + p[3]);
        }
        set_x(cpu, xrd, ((p[1] & 0xFFFFu) << 16) | (p[0] & 0xFFFFu));
        set_x(cpu, xra, ((p[3] & 0xFFFFu) << 16) | (p[2] & 0xFFFFu));
        return true;
    }

    case 0x39: { /* POOL20: Q8MOVZ/N, D16MOVZ/N, S32MOVZ/N */
        uint32_t sub = ext32(inst, 18, 3);
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4), xrc = ext32(inst, 14, 4);
        uint32_t va = get_x(cpu, xra), vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        switch (sub) {
        case 0: case 1: { /* Q8MOVZ / Q8MOVN */
            bool movn = (sub == 1u);
            for (int i = 0; i < 4; i++) {
                uint32_t cond = (vb >> (8 * i)) & 0xFFu;
                if (movn ? (cond != 0) : (cond == 0)) {
                    va = (va & ~(0xFFu << (8 * i))) | (vc & (0xFFu << (8 * i)));
                }
            }
            set_x(cpu, xra, va);
            return true;
        }
        case 2: case 3: { /* D16MOVZ / D16MOVN */
            bool movn = (sub == 3u);
            for (int i = 0; i < 2; i++) {
                uint32_t cond = (vb >> (16 * i)) & 0xFFFFu;
                if (movn ? (cond != 0) : (cond == 0)) {
                    va = (va & ~(0xFFFFu << (16 * i))) | (vc & (0xFFFFu << (16 * i)));
                }
            }
            set_x(cpu, xra, va);
            return true;
        }
        case 4: if (vb == 0) set_x(cpu, xra, vc); return true; /* S32MOVZ */
        case 5: if (vb != 0) set_x(cpu, xra, vc); return true; /* S32MOVN */
        default: return false;
        }
    }

    case 0x3B: { /* Q16SCOP */
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4);
        uint32_t xrc = ext32(inst, 14, 4), xrd = ext32(inst, 18, 4);
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        int16_t b0 = (int16_t)(vb & 0xFFFFu), b1 = (int16_t)(vb >> 16);
        int16_t c0 = (int16_t)(vc & 0xFFFFu), c1 = (int16_t)(vc >> 16);
        uint32_t rb0 = (b0 < 0) ? 0xFFFFu : (b0 > 0 ? 1u : 0u);
        uint32_t rb1 = (b1 < 0) ? 0xFFFFu : (b1 > 0 ? 1u : 0u);
        uint32_t rc0 = (c0 < 0) ? 0xFFFFu : (c0 > 0 ? 1u : 0u);
        uint32_t rc1 = (c1 < 0) ? 0xFFFFu : (c1 > 0 ? 1u : 0u);
        set_x(cpu, xra, (rb1 << 16) | rb0);
        set_x(cpu, xrd, (rc1 << 16) | rc0);
        return true;
    }

    case 0x3C: { /* Q8MADL */
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4);
        uint32_t xrc = ext32(inst, 14, 4), xrd = ext32(inst, 18, 4);
        uint32_t aptn2 = ext32(inst, 24, 2);
        uint32_t va = get_x(cpu, xra), vb = get_x(cpu, xrb), vc = get_x(cpu, xrc);
        uint32_t res = 0;
        for (int i = 0; i < 4; i++) {
            uint32_t a = (va >> (8 * i)) & 0xFFu;
            uint32_t b = (vb >> (8 * i)) & 0xFFu;
            uint32_t c = (vc >> (8 * i)) & 0xFFu;
            uint32_t p = b * c;
            bool sub = (i < 2) ? (aptn2 & 1u) : (aptn2 & 2u);
            uint32_t r = (sub ? (a - p) : (a + p)) & 0xFFu;
            res |= (r << (8 * i));
        }
        set_x(cpu, xrd, res);
        return true;
    }

    case 0x3D: { /* S32SFL */
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4);
        uint32_t xrc = ext32(inst, 14, 4), xrd = ext32(inst, 18, 4);
        uint32_t ptn2 = ext32(inst, 24, 2);
        uint32_t b = get_x(cpu, xrb), c = get_x(cpu, xrc);
        uint32_t b3 = (b >> 24) & 0xFFu, b2 = (b >> 16) & 0xFFu, b1 = (b >> 8) & 0xFFu, b0 = b & 0xFFu;
        uint32_t c3 = (c >> 24) & 0xFFu, c2 = (c >> 16) & 0xFFu, c1 = (c >> 8) & 0xFFu, c0 = c & 0xFFu;
        uint32_t ra = 0, rd = 0;
        switch (ptn2) {
        case 0:
            ra = (b3 << 24) | (c3 << 16) | (b2 << 8) | c2;
            rd = (b1 << 24) | (c1 << 16) | (b0 << 8) | c0;
            break;
        case 1:
            ra = (b3 << 24) | (b1 << 16) | (c3 << 8) | c1;
            rd = (b2 << 24) | (b0 << 16) | (c2 << 8) | c0;
            break;
        case 2:
            ra = (b3 << 24) | (c3 << 16) | (b1 << 8) | c1;
            rd = (b2 << 24) | (c2 << 16) | (b0 << 8) | c0;
            break;
        case 3:
            ra = (b & 0xFFFF0000u) | (c >> 16);
            rd = (b << 16) | (c & 0x0000FFFFu);
            break;
        }
        set_x(cpu, xra, ra);
        set_x(cpu, xrd, rd);
        return true;
    }

    case 0x3E: { /* Q8SAD */
        uint32_t xra = ext32(inst, 6, 4), xrb = ext32(inst, 10, 4);
        uint32_t xrc = ext32(inst, 14, 4), xrd = ext32(inst, 18, 4);
        uint32_t vb = get_x(cpu, xrb), vc = get_x(cpu, xrc), vd = get_x(cpu, xrd);
        uint32_t sum = 0;
        for (int i = 0; i < 4; i++) {
            int32_t d = (int32_t)((vb >> (8 * i)) & 0xFFu) - (int32_t)((vc >> (8 * i)) & 0xFFu);
            if (d < 0) d = -d;
            sum += (uint32_t)d;
        }
        set_x(cpu, xra, sum);
        set_x(cpu, xrd, vd + sum);
        return true;
    }

    default:
        return false;
    }
}
