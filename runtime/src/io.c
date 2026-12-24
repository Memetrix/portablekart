/* ARM9 I/O registers (0x04000000). Plain registers live in g_io; the ones with side effects are
 * dispatched below. 8- and 16-bit writes update g_io first and then run the side effect of the
 * 32-bit register they belong to. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"

u8 g_io[0x2000] __attribute__((aligned(16)));

/* Debug watchpoints (MKDS_MWATCH=addr,..): the page holding a watched word is unmapped so every
 * access comes here; accesses that touch a watched word are logged with the call trace. */
#ifdef RT_TRACE
static u8 *wpage_mem[8];
static u32 wpage[8], waddr[8];
static int nw, nwp;
void mwatch_init(void) {
    const char *w = getenv("MKDS_MWATCH");
    while (w && *w && nw < 8) {
        u32 a = (u32)strtoul(w, (char **)&w, 16);
        if (*w == ',') w++;
        waddr[nw++] = a & ~3u;
        u32 pg = a >> PAGE_SHIFT;
        int found = 0;
        for (int i = 0; i < nwp; i++) found |= wpage[i] == pg;
        if (!found && g_pages[pg]) {
            wpage[nwp] = pg;
            wpage_mem[nwp++] = g_pages[pg];
            g_pages[pg] = 0;
        }
    }
}
static u8 *watched(u32 a) {
    for (int i = 0; i < nwp; i++)
        if (wpage[i] == a >> PAGE_SHIFT) return wpage_mem[i] + (a & PAGE_MASK);
    return 0;
}
static void wlog(const char *op, u32 a, u32 v) {
    for (int i = 0; i < nw; i++)
        if ((a & ~3u) == waddr[i]) {
            plat_log("mwatch %s %08X = %08X f%u trace:", op, a, v, g_frame);
            for (int k = 6; k > 0; k--) plat_log(" %08X", g_trace[(g_trace_i - k) & 255]);
            plat_log("\n");
#ifdef __APPLE__
            {
                extern int backtrace(void **, int);
                extern void backtrace_symbols_fd(void *const *, int, int);
                void *bt[48];
                int n = backtrace(bt, 48);
                backtrace_symbols_fd(bt, n, 2);
            }
#endif
        }
}
#define WATCH_RD(a, T) { u8 *p_ = watched(a); if (p_) return *(T *)p_; }
#define WATCH_WR(a, v, T) { u8 *p_ = watched(a); if (p_) { wlog("wr", a, v); *(T *)p_ = (T)(v); return; } }
#else
void mwatch_init(void) {}
#define WATCH_RD(a, T)
#define WATCH_WR(a, v, T)
#endif

static u32 open_bus(u32 a) {
    (void)a;
    return 0;
}

/* --- reads ------------------------------------------------------------------------------------ */

int g_div_dirty, g_sqrt_dirty; /* hardware math inputs written since the last result (cpu.h writes them too) */

static u32 reg_read32(u32 a) {
    u32 r = a & 0x1FFC;
    if (r >= 0x280 && r < 0x2B0 && g_div_dirty) {
        g_div_dirty = 0;
        math_div();
    }
    if (r >= 0x2B0 && r < 0x2C0 && g_sqrt_dirty) {
        g_sqrt_dirty = 0;
        math_sqrt();
    }
    if (a >= 0x04000600 && a < 0x04000700) return gx_read(a);
    switch (r) {
    case 0x004: { /* DISPSTAT | VCOUNT << 16 */
        u32 st = IO16(0x004) & ~7u;
        if (g_vcount >= 192 && g_vcount < 262) st |= 1;
        st |= (g_vcount & 1) << 1; /* HBlank flag toggles for polling loops */
        u32 match = ((st >> 8) & 0xFF) | ((st & 0x80) << 1);
        if (g_vcount == match) st |= 4;
        g_vcount = g_vcount + 1;
        if (g_vcount >= 192 && g_frame_open) g_vcount = 191;
        return st | (g_vcount << 16);
    }
    case 0x100: case 0x104: case 0x108: case 0x10C: {
        int t = (r - 0x100) >> 2;
        return timer_read(t) | ((u32)IO16(r + 2) << 16);
    }
    case 0x130: /* KEYINPUT | KEYCNT */
        return (~plat_keys() & 0x3FF) | ((u32)IO16(0x132) << 16);
    case 0x184: /* IPCFIFOCNT */
        return ipc_fifocnt_read();
    case 0x1A4: return card_ctrl_read();
    }
    return IO32(r);
}

u32 io_rd32(u32 a) {
    WATCH_RD(a, u32)
    if ((a >> 24) == 4) {
        if (a < 0x04002000) return reg_read32(a);
        if (a == 0x04100000) return ipc_recv();
        if (a == 0x04100010) return card_read_data();
        return 0;
    }
    if ((a >> 24) >= 8 && (a >> 24) < 0x0B) return 0xFFFFFFFF; /* GBA slot: nothing inserted */
    return open_bus(a);
}

u32 io_rd16(u32 a) {
    WATCH_RD(a, u16)
    if ((a >> 24) == 4 && a < 0x04002000) {
        u32 r = a & 0x1FFE;
        /* registers whose read has a side effect are read as words */
        if (r == 0x004 || r == 0x006 || (r >= 0x100 && r < 0x110) || r == 0x130 || r == 0x184 ||
            (r >= 0x280 && r < 0x2C0) ||
            (r >= 0x1A4 && r < 0x1A8) || (a >= 0x04000600 && a < 0x04000700))
            return (io_rd32(a & ~3u) >> ((a & 2) * 8)) & 0xFFFF;
        return IO16(r);
    }
    return (io_rd32(a & ~3u) >> ((a & 2) * 8)) & 0xFFFF;
}

u32 io_rd8(u32 a) {
    WATCH_RD(a, u8)
    return (io_rd16(a & ~1u) >> ((a & 1) * 8)) & 0xFF;
}

/* --- writes ----------------------------------------------------------------------------------- */

static void reg_effect(u32 r, u32 v, u32 size) {
    /* r: register offset (aligned to `size`), v: written value */
    if (r >= 0x0B0 && r < 0x0E0) {
        int ch = (r - 0x0B0) / 12;
        if (((r - 0x0B0) % 12) >= 8 && ((r - 0x0B0) % 12) + size > 10) dma_write_cnt(ch);
        return;
    }
    if (r >= 0x100 && r < 0x110) {
        if ((r & 3) + size > 2) timer_write_cnt((r - 0x100) >> 2, IO16((r & ~3u) + 2));
        else if ((r & 3) == 0) timer_write_reload((r - 0x100) >> 2, IO16(r & ~3u));
        return;
    }
    if (r >= 0x240 && r < 0x24A) {
        mem_map_vram();
        return;
    }
    if (r >= 0x280 && r < 0x2A0) { /* inputs: results are computed when read */
        g_div_dirty = 1;
        return;
    }
    if (r >= 0x2B0 && r < 0x2C0 && r != 0x2B4) {
        g_sqrt_dirty = 1;
        return;
    }
    switch (r & ~3u) {
    case 0x180: ipc_write_sync(IO16(0x180)); return;
    case 0x184: ipc_write_fifocnt(v); return;
    case 0x1A4: if ((r & 3) + size > 3 || size == 4) card_write_ctrl(IO32(0x1A4)); return;
    case 0x208: case 0x210: g_irq_pending = 1; return;
    }
}

static void reg_write(u32 a, u32 v, u32 size) {
    u32 r = a & 0x1FFF;
    if (a >= 0x04000400 && a < 0x04000440) {  /* GXFIFO */
        if (size == 4) gx_fifo_write(v);
        return;
    }
    if (a >= 0x04000440 && a < 0x04000600) {  /* geometry command ports */
        if (size == 4) gx_cmd_write(a, v);
        return;
    }
    if (r == 0x214 || r == 0x216) {  /* IF: write 1 to acknowledge */
        u32 mask = size == 4 ? v : size == 2 ? v << ((r & 2) * 8) : v << ((r & 3) * 8);
        IO32(0x214) &= ~mask;
        return;
    }
    if (r == 0x188 && size == 4) {
        ipc_send(v);
        return;
    }
    if (a >= 0x04000600 && a < 0x04000700) {
        gx_reg_write(a, v, size);
        return;
    }
    if (size == 4) IO32(r) = v;
    else if (size == 2) IO16(r) = (u16)v;
    else g_io[r] = (u8)v;
    reg_effect(r, v, size);
}

void io_wr32(u32 a, u32 v) {
    if ((a & 0xFFFFFE00u) == 0x04000400u) { /* geometry FIFO and command ports: the hot path */
        if (a < 0x04000440u) gx_fifo_write(v);
        else gx_cmd_write(a, v);
        return;
    }
    WATCH_WR(a, v, u32)
    if ((a >> 24) == 4 && a < 0x04002000) reg_write(a, v, 4);
    else if ((a >> 24) == 4 && a == 0x04100010) card_write_data(v);
}
void io_wr16(u32 a, u32 v) {
    WATCH_WR(a, v, u16)
    if ((a >> 24) == 4 && a < 0x04002000) reg_write(a, v & 0xFFFF, 2);
}
void io_wr8(u32 a, u32 v) {
    WATCH_WR(a, v, u8)
    if ((a >> 24) == 4 && a < 0x04002000) reg_write(a, v & 0xFF, 1);
}

/* --- hardware math ---------------------------------------------------------------------------- */

static void math_div_(void);

void math_div(void) {
    PROF_SCOPE(PROF_DIV);
    math_div_();
    PROF_END();
}

/* u64 / u32 with 32-bit divides only (the Allegrex has no 64-bit divide; libgcc's __udivdi3 takes
 * about a thousand cycles): the high word, then (remainder:low) by long division in 16-bit digits
 * (Hacker's Delight, divlu). Exact; *rem gets the remainder. */
static u64 udiv64_32(u64 n, u32 d, u32 *rem) {
    u32 hi = (u32)(n >> 32), lo = (u32)n;
    u32 qhi = hi / d, r = hi % d; /* r < d */
    /* (r:lo) / d, quotient fits 32 bits */
    int s = __builtin_clz(d);
    u32 dn = d << s, rn = s ? (r << s) | (lo >> (32 - s)) : r, ln = lo << s;
    u32 d1 = dn >> 16, d0 = dn & 0xFFFF, l1 = ln >> 16, l0 = ln & 0xFFFF;
    u32 q1 = rn / d1, rh = rn - q1 * d1;
    while (q1 >= 0x10000u || q1 * d0 > ((rh << 16) | l1)) {
        q1--;
        rh += d1;
        if (rh >= 0x10000u) break;
    }
    u32 r21 = (rn << 16) + l1 - q1 * dn;
    u32 q0 = r21 / d1;
    rh = r21 - q0 * d1;
    while (q0 >= 0x10000u || q0 * d0 > ((rh << 16) | l0)) {
        q0--;
        rh += d1;
        if (rh >= 0x10000u) break;
    }
    u32 r0 = (r21 << 16) + l0 - q0 * dn;
    *rem = r0 >> s;
    return ((u64)qhi << 32) | (q1 << 16) | q0;
}

static void math_div_(void) {
    u32 mode = IO16(0x280) & 3;
    s64 num = (s64)((u64)IO32(0x290) | ((u64)IO32(0x294) << 32));
    s64 den = (s64)((u64)IO32(0x298) | ((u64)IO32(0x29C) << 32));
    if (mode == 0) {
        num = (s32)num;
        den = (s32)den;
    } else if (mode == 1 || mode == 3) {
        den = (s32)den;
    }
    s64 q, rem;
    u16 cnt = IO16(0x280) & ~0x4000;
    if (den == 0) {
        cnt |= 0x4000;
        q = num < 0 ? 1 : -1;
        rem = num;
        if (mode == 0) q = (s64)(((u64)(u32)q) | ((u64)(~(u32)(q >> 32)) << 32)) ^ 0;
    } else if (num == (s64)0x8000000000000000LL && den == -1) {
        q = num;
        rem = 0;
    } else if (mode == 0 && num == (s32)0x80000000 && den == -1) {
        q = 0x80000000LL;
        rem = 0;
    } else if (num == (s32)num && den == (s32)den) {
        /* both fit 32 bits (the usual case): one native division gives both (the Allegrex has no 64-bit
         * divide; libgcc's takes ~1000 cycles a call) */
        q = (s32)num / (s32)den;
        rem = (s32)num % (s32)den;
    } else if (den == (s32)den) {
        /* 64 / 32 (FX_Div: num << 32): magnitudes, then the signs (truncation toward zero) */
        u64 un = num < 0 ? 0 - (u64)num : (u64)num;
        u32 ud = den < 0 ? 0 - (u32)den : (u32)den, ur;
        u64 uq = udiv64_32(un, ud, &ur);
        q = (num < 0) != (den < 0) ? -(s64)uq : (s64)uq;
        rem = num < 0 ? -(s64)ur : (s64)ur;
    } else {
        q = num / den;
        rem = num - q * den;
    }
    if (IO32(0x29C) == 0 && IO32(0x298) == 0) cnt |= 0x4000;
    IO16(0x280) = cnt;
    IO32(0x2A0) = (u32)q;
    IO32(0x2A4) = (u32)((u64)q >> 32);
    IO32(0x2A8) = (u32)rem;
    IO32(0x2AC) = (u32)((u64)rem >> 32);
}

/* exact floor(sqrt(v)) for v of 33 to 64 bits (VEC_Mag's squared lengths; the bit-by-bit loop it
 * replaces took up to 32 rounds of 64-bit steps): the FPU's root of v's top 24 bits is within a few
 * hundred of it, one Newton step in float on (v - r * r) / 4096 (|v - r * r| < 2^42) brings it
 * within one or two, and the 64-bit products settle it. Checked against the loop on the host: 20M
 * random values of every length, the squares around every power of two and their neighbours. */
static u32 isqrt64(u64 v) {
    float f = __builtin_sqrtf((float)(u32)(v >> 32) * 4294967296.0f + (float)(u32)v);
    u32 r = f >= 4294967040.0f ? 0xFFFFFF00u : (u32)f;
    s64 e = (s64)(v - (u64)r * r);
    s64 r1 = (s64)r + (s32)((float)(s32)(e >> 12) * (2048.0f / (float)r));
    r = r1 < 0x10000 ? 0x10000u : r1 > 0xFFFFFFFFll ? 0xFFFFFFFFu : (u32)r1;
    while ((u64)r * r > v) r--;
    while (r != 0xFFFFFFFFu && (u64)(r + 1) * (r + 1) <= v) r++;
    return r;
}

/* exact floor(sqrt(v)) for 32-bit v: the FPU's estimate is within one of it */
static u32 isqrt32(u32 v) {
    u32 r = (u32)__builtin_sqrtf((float)v);
    while ((u64)r * r > v) r--;
    while ((u64)(r + 1) * (r + 1) <= v) r++;
    return r;
}

void math_sqrt(void) {
    u64 v = IO32(0x2B8);
    if (IO16(0x2B0) & 1) v |= (u64)IO32(0x2BC) << 32;
    IO32(0x2B4) = v >> 32 ? isqrt64(v) : isqrt32((u32)v);
}
