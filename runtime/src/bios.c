/* ARM9 BIOS calls (SWI), implemented natively. Numbers as in the ARM9 BIOS. */
#include <string.h>
#include "rt.h"

void frame_halt(Cpu *c);

static void cpu_set(Cpu *c) {
    u32 src = c->r[0], dst = c->r[1], cnt = c->r[2];
    u32 n = cnt & 0x1FFFFF;
    int fill = (cnt >> 24) & 1, word = (cnt >> 26) & 1;
    if (word) {
        src &= ~3u;
        dst &= ~3u;
        u32 v = rd32(src);
        for (u32 i = 0; i < n; i++, dst += 4) {
            if (!fill) v = rd32(src + 4 * i);
            wr32(dst, v);
        }
    } else {
        src &= ~1u;
        dst &= ~1u;
        u32 v = rd16(src);
        for (u32 i = 0; i < n; i++, dst += 2) {
            if (!fill) v = rd16(src + 2 * i);
            wr16(dst, v);
        }
    }
}

static void cpu_fast_set(Cpu *c) {
    u32 src = c->r[0] & ~3u, dst = c->r[1] & ~3u, cnt = c->r[2];
    u32 n = ((cnt & 0x1FFFFF) + 7) & ~7u;
    int fill = (cnt >> 24) & 1;
    u32 v = rd32(src);
    for (u32 i = 0; i < n; i++, dst += 4) {
        if (!fill) v = rd32(src + 4 * i);
        wr32(dst, v);
    }
}

/* LZ77 (type 0x10). vram: 16-bit writes only. */
static void lz77(Cpu *c, int vram) {
    u32 src = c->r[0], dst = c->r[1];
    u32 hdr = rd32(src);
    src += 4;
    u32 size = hdr >> 8;
    u32 out = 0;
    u32 half = 0;
    while (out < size) {
        u32 flags = rd8(src++);
        for (int i = 0; i < 8 && out < size; i++, flags <<= 1) {
            if (flags & 0x80) {
                u32 b1 = rd8(src++), b2 = rd8(src++);
                u32 len = (b1 >> 4) + 3, disp = (((b1 & 0xF) << 8) | b2) + 1;
                for (u32 k = 0; k < len && out < size; k++, out++) {
                    u32 v = rd8(dst + out - disp);
                    if (vram) {
                        /* the byte written before may only be in `half` yet */
                        if (((out - disp) & ~1u) == (out & ~1u)) v = (out - disp) & 1 ? half >> 8 : half & 0xFF;
                        if (out & 1) wr16(dst + out - 1, half | (v << 8));
                        else half = v;
                    } else {
                        wr8(dst + out, v);
                    }
                }
            } else {
                u32 v = rd8(src++);
                if (vram) {
                    if (out & 1) wr16(dst + out - 1, half | (v << 8));
                    else half = v;
                } else {
                    wr8(dst + out, v);
                }
                out++;
            }
        }
    }
}

static void rl_uncomp(Cpu *c, int vram) {
    u32 src = c->r[0], dst = c->r[1];
    u32 size = rd32(src) >> 8;
    src += 4;
    u32 out = 0, half = 0;
    while (out < size) {
        u32 f = rd8(src++);
        u32 n = f & 0x80 ? (f & 0x7F) + 3 : (f & 0x7F) + 1;
        u32 v = f & 0x80 ? rd8(src++) : 0;
        for (u32 k = 0; k < n && out < size; k++, out++) {
            if (!(f & 0x80)) v = rd8(src++);
            if (vram) {
                if (out & 1) wr16(dst + out - 1, half | (v << 8));
                else half = v;
            } else {
                wr8(dst + out, v);
            }
        }
    }
}

static void huff_uncomp(Cpu *c) {
    u32 src = c->r[0], dst = c->r[1];
    u32 hdr = rd32(src);
    u32 bits = hdr & 0xF, size = hdr >> 8;
    u32 tree = src + 4;
    u32 tree_size = rd8(tree);
    u32 data = tree + (tree_size + 1) * 2;
    u32 node = tree + 1, out = 0, acc = 0, accbits = 0;
    while (out < size) {
        u32 word = rd32(data);
        data += 4;
        for (int i = 31; i >= 0 && out < size; i--) {
            u32 n = rd8(node);
            u32 bit = (word >> i) & 1;
            u32 next = (node & ~1u) + ((n & 0x3F) + 1) * 2 + bit;
            int leaf = bit ? (n & 0x40) : (n & 0x80);
            if (leaf) {
                acc |= rd8(next) << accbits;
                accbits += bits;
                node = tree + 1;
                if (accbits == 32) {
                    wr32(dst + out, acc);
                    out += 4;
                    acc = accbits = 0;
                }
            } else {
                node = next;
            }
        }
    }
}

static u16 crc16(u32 crc, u32 addr, u32 len) {
    static const u16 tbl[8] = {0xC0C1, 0xC181, 0xC301, 0xC601, 0xCC01, 0xD801, 0xF001, 0xA001};
    for (u32 i = 0; i < len; i++) {
        crc ^= rd8(addr + i);
        for (int j = 0; j < 8; j++) {
            int carry = crc & 1;
            crc >>= 1;
            if (carry) crc ^= (u32)tbl[j] << (7 - j);
        }
    }
    return (u16)crc;
}

void bios_swi(Cpu *c, u32 n) {
    switch (n) {
    case 0x03: /* WaitByLoop */
        break;
    case 0x04: /* IntrWait(discard, mask) */
        if (c->r[0]) wr32(0x027E3FF8, rd32(0x027E3FF8) & ~c->r[1]);
        frame_wait(c, c->r[1]);
        break;
    case 0x05: /* VBlankIntrWait */
        wr32(0x027E3FF8, rd32(0x027E3FF8) & ~1u);
        frame_wait(c, 1);
        break;
    case 0x06: /* Halt */
        frame_halt(c);
        break;
    case 0x09: { /* Div */
        s32 num = (s32)c->r[0], den = (s32)c->r[1];
        if (den == 0) plat_fatal("bios Div by zero");
        c->r[0] = (u32)(num / den);
        c->r[1] = (u32)(num % den);
        c->r[3] = (u32)(num / den < 0 ? -(num / den) : num / den);
        break;
    }
    case 0x0B: cpu_set(c); break;
    case 0x0C: cpu_fast_set(c); break;
    case 0x0D: { /* Sqrt */
        u32 v = c->r[0], r = 0, bit = 1u << 30;
        while (bit > v) bit >>= 2;
        while (bit) {
            if (v >= r + bit) {
                v -= r + bit;
                r = (r >> 1) + bit;
            } else {
                r >>= 1;
            }
            bit >>= 2;
        }
        c->r[0] = r;
        break;
    }
    case 0x0E: c->r[0] = crc16(c->r[0], c->r[1], c->r[2]); break;
    case 0x0F: c->r[0] = 0; break; /* IsDebugger */
    case 0x11: lz77(c, 0); break;
    case 0x12: lz77(c, 1); break;
    case 0x13: huff_uncomp(c); break;
    case 0x14: rl_uncomp(c, 0); break;
    case 0x15: rl_uncomp(c, 1); break;
    default: {
        plat_log("bios: SWI %02X not implemented (r0 %08X r1 %08X r2 %08X)\n", n, c->r[0], c->r[1], c->r[2]);
        plat_fatal("unimplemented SWI");
    }
    }
}
