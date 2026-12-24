/* NitroSDK fixed-point routines the game calls hundreds of times a frame, replaced at their call sites
 * (recomp.py HLE_INLINE): no register sync, no call, the guest vectors read through one page lookup
 * each. Same memory accesses in the same order and the same registers on return as the ARM code
 * (r0-r3 and r12; the routines restore what they push), so the game cannot tell. */
#pragma once
#include "cpu.h"

/* host pointer to a word-aligned guest vector of `bytes` inside one mapped page, else 0 */
static inline __attribute__((always_inline)) u32 *hle_vec(u32 a, u32 bytes) {
    u8 *p = g_pages[a >> PAGE_SHIFT];
    u32 o = a & PAGE_MASK;
    if (LIKELY(p != 0 && !(a & 3) && o + bytes <= 0x4000u)) return (u32 *)(p + o);
    return 0;
}
#define HLE_RD(p, a, i) ((p) ? (p)[i] : rd32((a) + 4 * (i)))
#define HLE_WR(p, a, i, v) ((p) ? (void)((p)[i] = (v)) : wr32((a) + 4 * (i), (v)))

/* 021484D0 VEC_Subtract(a, b, out) and 02148504 VEC_Add(a, b, out) */
static inline __attribute__((always_inline)) void hle_vec_addsub_body(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12, int sub) {
    u32 a = *r0, b = *r1, o = *r2;
    u32 *pa = hle_vec(a, 12), *pb = hle_vec(b, 12), *po = hle_vec(o, 12);
    u32 a0 = HLE_RD(pa, a, 0), b0 = HLE_RD(pb, b, 0);
    HLE_WR(po, o, 0, sub ? a0 - b0 : a0 + b0);
    u32 a1 = HLE_RD(pa, a, 1), b1 = HLE_RD(pb, b, 1);
    HLE_WR(po, o, 1, sub ? a1 - b1 : a1 + b1);
    u32 a2 = HLE_RD(pa, a, 2), b2 = HLE_RD(pb, b, 2);
    u32 v2 = sub ? a2 - b2 : a2 + b2;
    HLE_WR(po, o, 2, v2);
    *r0 = v2, *r3 = a2, *r12 = a1;
}

/* 0214848C VEC_DotProduct(a, b): (a.b + 0x800) >> 12 from the 64-bit sum */
static inline __attribute__((always_inline)) void hle_dot_body(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    u32 a = *r0, b = *r1;
    u32 *pa = hle_vec(a, 12), *pb = hle_vec(b, 12);
    u32 a1 = HLE_RD(pa, a, 1), b1 = HLE_RD(pb, b, 1), a0 = HLE_RD(pa, a, 0), b0 = HLE_RD(pb, b, 0);
    u32 a2 = HLE_RD(pa, a, 2), b2 = HLE_RD(pb, b, 2);
    u64 t = (u64)((s64)(s32)a1 * (s32)b1 + (s64)(s32)a0 * (s32)b0 + (s64)(s32)a2 * (s32)b2) + 0x800;
    *r0 = (u32)(t >> 12), *r1 = (u32)(t >> 32), *r2 = b0, *r3 = a2, *r12 = a0;
}

/* 02147FD8 VEC_MultAdd(s, a, b, out): out = b + s * a, each product's bits 12..43 */
static inline __attribute__((always_inline)) void hle_multadd_body(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    s32 s = (s32)*r0;
    u32 a = *r1, b = *r2, o = *r3;
    u32 *pa = hle_vec(a, 12), *pb = hle_vec(b, 12), *po = hle_vec(o, 12);
    u64 p;
    u32 v = 0, bi = 0;
    for (int i = 0; i < 3; i++) {
        u32 ai = HLE_RD(pa, a, i);
        bi = HLE_RD(pb, b, i);
        p = (u64)((s64)s * (s32)ai);
        v = bi + (u32)(p >> 12);
        HLE_WR(po, o, i, v);
    }
    *r0 = v, *r1 = (u32)(p >> 32), *r2 = (u32)p, *r12 = bi;
}


/* the bodies above out of line, on values (a call site's registers stay in registers) */
typedef struct { u32 r0, r1, r2, r3, r12; } HleRegs;
static __attribute__((noinline, unused)) HleRegs hle_vec_addsub_slowv(u32 r0, u32 r1, u32 r2, u32 r3, u32 r12, int sub) {
    hle_vec_addsub_body(&r0, &r1, &r2, &r3, &r12, sub);
    return (HleRegs){r0, r1, r2, r3, r12};
}
static __attribute__((noinline, unused)) HleRegs hle_dot_slowv(u32 r0, u32 r1, u32 r2, u32 r3, u32 r12) {
    hle_dot_body(&r0, &r1, &r2, &r3, &r12);
    return (HleRegs){r0, r1, r2, r3, r12};
}
static __attribute__((noinline, unused)) HleRegs hle_multadd_slowv(u32 r0, u32 r1, u32 r2, u32 r3, u32 r12) {
    hle_multadd_body(&r0, &r1, &r2, &r3, &r12);
    return (HleRegs){r0, r1, r2, r3, r12};
}
#define HLE_SLOW(fn, ...)                                                                               \
    do {                                                                                              \
        HleRegs o_ = fn(*r0, *r1, *r2, *r3, *r12, ##__VA_ARGS__);                                     \
        *r0 = o_.r0, *r1 = o_.r1, *r2 = o_.r2, *r3 = o_.r3, *r12 = o_.r12;                            \
    } while (0)

/* The fast forms at every call site: all three vectors in main RAM or DTCM (word-aligned) are read
 * straight through the bias; anything else takes the out-of-line forms above (page table, I/O).
 * Same accesses in the same order either way. */
#define HLE_OK(a) (!((a) & 3) && (((a) - 0x02000000u) <= 0x3FFFF4u || ((a) - 0x027E0000u) <= 0x3FF4u))
#define HLE_P(a) ((u32 *)(RAM_BIAS + (a)))

static inline __attribute__((always_inline)) void hle_vec_addsub(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12, int sub) {
    u32 a = *r0, b = *r1, o = *r2;
    if (UNLIKELY(!(HLE_OK(a) && HLE_OK(b) && HLE_OK(o)))) {
        HLE_SLOW(hle_vec_addsub_slowv, sub);
        return;
    }
    u32 *pa = HLE_P(a), *pb = HLE_P(b), *po = HLE_P(o);
    u32 a0 = pa[0], b0 = pb[0];
    po[0] = sub ? a0 - b0 : a0 + b0;
    u32 a1 = pa[1], b1 = pb[1];
    po[1] = sub ? a1 - b1 : a1 + b1;
    u32 a2 = pa[2], b2 = pb[2];
    u32 v2 = sub ? a2 - b2 : a2 + b2;
    po[2] = v2;
    *r0 = v2, *r3 = a2, *r12 = a1;
}
#define HLEI_VEC_Subtract(r0, r1, r2, r3, r12) hle_vec_addsub(r0, r1, r2, r3, r12, 1)
#define HLEI_VEC_Add(r0, r1, r2, r3, r12) hle_vec_addsub(r0, r1, r2, r3, r12, 0)

static inline __attribute__((always_inline)) void HLEI_VEC_DotProduct(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    u32 a = *r0, b = *r1;
    if (UNLIKELY(!(HLE_OK(a) && HLE_OK(b)))) {
        HLE_SLOW(hle_dot_slowv);
        return;
    }
    u32 *pa = HLE_P(a), *pb = HLE_P(b);
    u32 a1 = pa[1], b1 = pb[1], a0 = pa[0], b0 = pb[0], a2 = pa[2], b2 = pb[2];
    u64 t = (u64)((s64)(s32)a1 * (s32)b1 + (s64)(s32)a0 * (s32)b0 + (s64)(s32)a2 * (s32)b2) + 0x800;
    *r0 = (u32)(t >> 12), *r1 = (u32)(t >> 32), *r2 = b0, *r3 = a2, *r12 = a0;
}

static inline __attribute__((always_inline)) void HLEI_VEC_MultAdd(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    u32 a = *r1, b = *r2, o = *r3;
    if (UNLIKELY(!(HLE_OK(a) && HLE_OK(b) && HLE_OK(o)))) {
        HLE_SLOW(hle_multadd_slowv);
        return;
    }
    s32 s = (s32)*r0;
    u32 *pa = HLE_P(a), *pb = HLE_P(b), *po = HLE_P(o);
    u64 p = 0;
    u32 v = 0, bi = 0;
    for (int i = 0; i < 3; i++) {
        u32 ai = pa[i];
        bi = pb[i];
        p = (u64)((s64)s * (s32)ai);
        v = bi + (u32)(p >> 12);
        po[i] = v;
    }
    *r0 = v, *r1 = (u32)(p >> 32), *r2 = (u32)p, *r12 = bi;
}

/* 02147D88 FX_DivAsync(num, den): the hardware divider on (num << 32) / den */
static inline __attribute__((always_inline)) void HLEI_FX_DivAsync(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    wr16(0x04000280u, 1);
    wr32(0x04000290u, 0);
    wr32(0x04000294u, *r0);
    wr32(0x04000298u, *r1);
    wr32(0x0400029Cu, 0);
    *r2 = 0x04000298u, *r3 = 0x04000290u, *r12 = 0;
}

/* 02147E28 FX_GetDivResult(): the quotient rounded to 20.12 */
static inline __attribute__((always_inline)) void HLEI_FX_GetDivResult(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    (void)r3, (void)r12;
    while (rd16(0x04000280u) & 0x8000) {
    }
    u32 lo = rd32(0x040002A0u), hi = rd32(0x040002A4u);
    u64 t = (((u64)hi << 32) | lo) + 0x80000;
    *r0 = (u32)(t >> 20), *r1 = (u32)(t >> 32), *r2 = lo;
}

/* 02147F34 FX_Div(num, den): FX_DivAsync then FX_GetDivResult (out of line: the divider's I/O is
 * the cost, not the call) */
static __attribute__((noinline, unused)) void hle_fx_div(u32 *r) {
    HLEI_FX_DivAsync(&r[0], &r[1], &r[2], &r[3], &r[4]);
    HLEI_FX_GetDivResult(&r[0], &r[1], &r[2], &r[3], &r[4]);
}
static inline __attribute__((always_inline)) void HLEI_FX_Div(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    u32 r[5] = {*r0, *r1};
    hle_fx_div(r);
    *r0 = r[0], *r1 = r[1], *r2 = r[2], *r3 = r[3], *r12 = r[4];
}

/* 02146D78 MTX_MultVec33(v, m, out): out = v * m (rows of 3), each sum of 64-bit products >> 12 */
static inline __attribute__((always_inline)) void hle_multvec33_body(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    u32 v = *r0, m = *r1, o = *r2;
    s64 v1 = (s32)rd32(v + 4), v0 = (s32)rd32(v), v2 = (s32)rd32(v + 8);
    s64 t = v1 * (s32)rd32(m + 0xC) + v0 * (s32)rd32(m) + v2 * (s32)rd32(m + 0x18);
    wr32(o, (u32)((u64)t >> 12));
    t = v1 * (s32)rd32(m + 0x10) + v0 * (s32)rd32(m + 4) + v2 * (s32)rd32(m + 0x1C);
    wr32(o + 4, (u32)((u64)t >> 12));
    u32 m8 = rd32(m + 0x20);
    t = v1 * (s32)rd32(m + 0x14) + v0 * (s32)rd32(m + 8) + v2 * (s32)m8;
    u32 x = (u32)((u64)t >> 12);
    wr32(o + 8, x);
    *r0 = x, *r1 = m8, *r3 = (u32)v0, *r12 = (u32)v1;
}
static __attribute__((noinline, unused)) HleRegs hle_multvec33_slowv(u32 r0, u32 r1, u32 r2, u32 r3, u32 r12) {
    hle_multvec33_body(&r0, &r1, &r2, &r3, &r12);
    return (HleRegs){r0, r1, r2, r3, r12};
}
/* (the matrix: 36 bytes in main RAM or DTCM) */
#define HLE_OK36(a) (!((a) & 3) && (((a) - 0x02000000u) <= 0x3FFFDCu || ((a) - 0x027E0000u) <= 0x3FDCu))
static inline __attribute__((always_inline)) void HLEI_MTX_MultVec33(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    u32 v = *r0, m = *r1, o = *r2;
    if (UNLIKELY(!(HLE_OK(v) && HLE_OK36(m) && HLE_OK(o)))) {
        HLE_SLOW(hle_multvec33_slowv);
        return;
    }
    const s32 *pv = (const s32 *)HLE_P(v), *pm = (const s32 *)HLE_P(m);
    u32 *po = HLE_P(o);
    s64 v1 = pv[1], v0 = pv[0], v2 = pv[2];
    s64 t = v1 * pm[3] + v0 * pm[0] + v2 * pm[6];
    po[0] = (u32)((u64)t >> 12);
    t = v1 * pm[4] + v0 * pm[1] + v2 * pm[7];
    po[1] = (u32)((u64)t >> 12);
    u32 m8 = (u32)pm[8];
    t = v1 * pm[5] + v0 * pm[2] + v2 * (s32)m8;
    u32 x = (u32)((u64)t >> 12);
    po[2] = x;
    *r0 = x, *r1 = m8, *r3 = (u32)v0, *r12 = (u32)v1;
}

/* 02133068 signed divide (the runtime library's): r0 quotient, r1 remainder with the dividend's sign;
 * a zero divisor leaves the dividend in r0 and 0 in r1. r2 and r3 as the unrolled ARM loop leaves
 * them (its shift count, the remainder-sign bit). */
static inline __attribute__((always_inline)) void HLEI_DivS32(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    u32 n = *r0, d = *r1, s = (n ^ d) & 0x80000000u;
    if ((s32)n < 0) n = 0u - n, s += 1;
    if ((s32)d < 0) d = 0u - d;
    u32 q, r;
    if (d == 0) {
        q = n, r = 0;
    } else if (n < d) {
        q = 0, r = n;
    } else {
        s32 sh = 28;
        u32 t = n >> 4;
        if ((s32)d <= (s32)(t >> 12)) sh -= 16, t >>= 16;
        if ((s32)d <= (s32)(t >> 4)) sh -= 8, t >>= 8;
        if ((s32)d <= (s32)t) sh -= 4;
        *r2 = (u32)sh * 3;
        q = n / d, r = n % d;
    }
    *r0 = (s & 0x80000000u) ? 0u - q : q;
    *r1 = (s & 1) ? 0u - r : r;
    *r3 = s & 1;
    *r12 = s;
}

/* NitroSDK word fills and copies (0214D018 MI_CpuFill32, 0214D02C MI_CpuCopy32, 0214D05C
 * MI_CpuFillFast, 0214D0A8 MI_CpuCopyFast): the loads clear and copy whole buffers word by word
 * through these. Same stores, same registers on return (r0/r1 advanced, r12 the loop's end, r2/r3
 * as the ARM loops leave them); main RAM through the bias, anything else word by word. */
static inline __attribute__((always_inline)) int hle_win(u32 a, u32 bytes) {
    return !(a & 3) && a - 0x02000000u < 0x00400000u && bytes <= 0x02400000u - a;
}

static __attribute__((noinline, unused)) void hle_fill_words(u32 v, u32 d, u32 words) {
    if (hle_win(d, words * 4)) {
        u32 *p = HLE_P(d);
        for (u32 i = 0; i < words; i++) p[i] = v;
    } else
        for (u32 i = 0; i < words; i++) wr32(d + 4 * i, v);
}
static __attribute__((noinline, unused)) u32 hle_copy_words(u32 s, u32 d, u32 words) { /* the last word */
    u32 last = 0;
    if (hle_win(d, words * 4) && hle_win(s, words * 4) && (d + words * 4 <= s || s + words * 4 <= d || d <= s)) {
        u32 *pd = HLE_P(d);
        const u32 *ps = HLE_P(s);
        for (u32 i = 0; i < words; i++) pd[i] = last = ps[i];
    } else
        for (u32 i = 0; i < words; i++) wr32(d + 4 * i, last = rd32(s + 4 * i));
    return last;
}

static inline __attribute__((always_inline)) void HLEI_CpuFill32(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    (void)r3;
    u32 d = *r1, end = d + *r2;
    *r12 = end;
    if ((s32)d >= (s32)end) return;
    u32 words = (end - d + 3) >> 2;
    hle_fill_words(*r0, d, words);
    *r1 = d + words * 4;
}

static inline __attribute__((always_inline)) void HLEI_CpuCopy32(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    (void)r3;
    u32 s = *r0, d = *r1, end = d + *r2;
    *r12 = end;
    if ((s32)d >= (s32)end) return;
    u32 words = (end - d + 3) >> 2;
    *r2 = hle_copy_words(s, d, words);
    *r0 = s + words * 4, *r1 = d + words * 4;
}

static inline __attribute__((always_inline)) void HLEI_CpuFillFast(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    u32 v = *r0, d = *r1, n = *r2, end = d + n, bend = d + ((n >> 5) << 5);
    *r2 = v, *r3 = v, *r12 = bend;
    u32 words = 0;
    if ((s32)d < (s32)bend) words = (bend - d + 31) >> 5 << 3;
    u32 at = d + words * 4;
    if ((s32)at < (s32)end) words += (end - at + 3) >> 2;
    if (words) hle_fill_words(v, d, words);
    *r1 = d + words * 4;
}

static inline __attribute__((always_inline)) void HLEI_CpuCopyFast(u32 *r0, u32 *r1, u32 *r2, u32 *r3, u32 *r12) {
    u32 s = *r0, d = *r1, n = *r2, end = d + n, bend = d + ((n >> 5) << 5);
    *r12 = bend;
    u32 blocks = (s32)d < (s32)bend ? (bend - d + 31) >> 5 : 0, at = d + blocks * 32, tail = 0;
    if ((s32)at < (s32)end) tail = (end - at + 3) >> 2;
    u32 words = blocks * 8 + tail;
    if (!words) return;
    u32 last = hle_copy_words(s, d, words);
    if (tail) *r2 = last;
    else *r2 = rd32(s + (blocks - 1) * 32), *r3 = rd32(s + (blocks - 1) * 32 + 4);
    *r0 = s + words * 4, *r1 = d + words * 4;
}

/* NitroSDK cache maintenance over a range (0200EE3C DC_InvalidateRange, 0200EE58 DC_StoreRange,
 * 0200EE74 DC_FlushRange, 0200EEA4 IC_InvalidateRange): nothing to do for us (memory is coherent,
 * the code is compiled); the registers as the line loop leaves them (r0 past the last line, r1 the
 * end; FlushRange r12 0). The loads spend whole loops here. */
static inline __attribute__((always_inline)) void hle_cache_range(u32 *r0, u32 *r1) {
    u32 end = *r0 + *r1, a = *r0 & ~31u;
    s32 n = (s32)(end - a);
    a += n > 32 ? (u32)((n + 31) & ~31) : 32u;
    *r0 = a, *r1 = end;
}
#define HLEI_DcRange(r0, r1, r2, r3, r12) hle_cache_range(r0, r1)
#define HLEI_DcFlushRange(r0, r1, r2, r3, r12) (hle_cache_range(r0, r1), *(r12) = 0)
