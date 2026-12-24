/* Native rewrites of hot game functions: the same results as the recompiled code, in compact C, so
 * the race frame runs less code through the PSP's 16 KB instruction cache. Each replaces one guest
 * function (tools/recomp/hle.json, "Name+": the game's own version stays compiled). Host builds with
 * MKDS_NATIVE=check run both from the same memory for every call and report any difference in the
 * result or in memory (main RAM, and DTCM above the stack pointer: below it is the callee's scratch). */
#include "rt.h"
#include "hle_fx.h"
#include <string.h>
/* a guest structure of n bytes, word aligned in main RAM or DTCM: then reached through the window's bias
 * (the same memory rd32/wr32 reach); anything else through the general accessors */
#define NOK(a, n) (!((a) & 3) && (((a) - 0x02000000u) <= 0x400000u - (n) || ((a) - 0x027E0000u) <= 0x4000u - (n)))
#define NP(a) ((s32 *)(RAM_BIAS + (a)))

#ifndef __psp__
#include <stdlib.h>
static int native_mode = -1; /* 0 native, 1 the game's code, 2 check */
static u8 *s_main, *s_dtcm, *a_main, *a_dtcm;
static u32 n_checked[64], n_bad[64];
static const char *n_name[64];
static void native_init(void) {
    const char *e = getenv("MKDS_NATIVE");
    native_mode = !e ? 0 : !strcmp(e, "game") ? 1 : !strcmp(e, "check") ? 2 : 0;
}
static int check_depth; /* a native function called inside another's check runs as the game's code would */
/* MKDS_NATIVE_EVERY="37 38": these ids checked on every call, not one in 32 (a module's bit-exactness run) */
static int check_every(int id) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("MKDS_NATIVE_EVERY");
    if (!e) return 0;
    for (const char *p = e; *p;) {
        char *q;
        long v = strtol(p, &q, 10);
        if (q == p) break;
        if (v == id) return 1;
        p = q;
        while (*p == ' ' || *p == ',') p++;
    }
    return 0;
}
static u32 check_calls[64];
/* the check's mode for this call: 0 the native alone, 1 the game's code alone, 2 both from the same memory */
static int check_mode(int id, const char *name) {
    if (native_mode < 0) native_init();
    if (native_mode == 1) return 1;
    if (native_mode != 2) return 0;
    if (check_depth) return 1;
    if (n_checked[id] >= 2000 && check_calls[id]++ % 32 && !check_every(id)) return 0; /* after 2000 calls one in 32 (all of memory is copied) */
    n_name[id] = name;
    if (!s_main) s_main = malloc(sizeof g_main), s_dtcm = malloc(sizeof g_dtcm), a_main = malloc(sizeof g_main), a_dtcm = malloc(sizeof g_dtcm);
    return 2;
}
static void check_save(void) { memcpy(s_main, g_main, sizeof g_main), memcpy(s_dtcm, g_dtcm, sizeof g_dtcm); }
/* the native's memory kept aside, the memory from before it back for the game's code */
static void check_swap(void) {
    memcpy(a_main, g_main, sizeof g_main), memcpy(a_dtcm, g_dtcm, sizeof g_dtcm);
    memcpy(g_main, s_main, sizeof g_main), memcpy(g_dtcm, s_dtcm, sizeof g_dtcm);
}
/* the two runs' memory compared (main RAM, DTCM above sp); bad_r: the results differed */
static void check_compare(int id, const char *name, const Cpu *c0, int bad_r, u32 nr0, u32 nr1, u32 gr0, u32 gr1) {
    u32 sp = c0->r[13], above = sp - 0x027E0000u < 0x4000u ? sp - 0x027E0000u : 0x4000u;
    if (sp - 0x02000000u < 0x00400000u) { /* a stack in main RAM: the 4 KB below sp are scratch too */
        u32 lo = (sp - 0x02000000u) >= 0x1000u ? sp - 0x02000000u - 0x1000u : 0;
        memcpy(a_main + lo, g_main + lo, (sp - 0x02000000u) - lo);
    }
    /* memory a native leaves as it was on purpose (copied over from the game's run before comparing):
     * FS_ReadFile does no card transfer, so the card library's context, page buffer and the card
     * thread's saved context (0x0217FA20-0x021802FF) and the stack of a thread the game's path ran
     * (0x02170000-0x021700FF) stay as the last real card read left them */
    static const struct { int id; u32 lo, hi; } same[] = {{14, 0x0217FA20u, 0x02180300u}, {14, 0x02170000u, 0x02170100u}};
    for (unsigned k = 0; k < sizeof same / sizeof same[0]; k++)
        if (same[k].id == id) memcpy(a_main + (same[k].lo - 0x02000000u), g_main + (same[k].lo - 0x02000000u), same[k].hi - same[k].lo);
    int bad = bad_r || memcmp(a_main, g_main, sizeof g_main) || memcmp(a_dtcm + above, g_dtcm + above, sizeof g_dtcm - above);
    n_checked[id]++;
    if (bad && n_bad[id]++ < (getenv("MKDS_NATIVE_REPORTS") ? atoi(getenv("MKDS_NATIVE_REPORTS")) : 10)) {
        plat_log("native %s f%u: r0 native %08X game %08X, r1 native %08X game %08X (args %08X %08X %08X %08X, sp %08X, from %08X)\n",
                 name, g_frame, nr0, gr0, nr1, gr1, c0->r[0], c0->r[1], c0->r[2], c0->r[3], c0->r[13], c0->r[14]);
        static int kmax = -1;
        if (kmax < 0) kmax = getenv("MKDS_NATIVE_DIFFS") ? atoi(getenv("MKDS_NATIVE_DIFFS")) : 6;
        for (u32 i = 0, k = 0; i < sizeof g_main && k < (u32)kmax; i += 4)
            if (*(u32 *)(a_main + i) != *(u32 *)(g_main + i))
                k++, plat_log("   main %08X: native %08X game %08X\n", 0x02000000u + i, *(u32 *)(a_main + i), *(u32 *)(g_main + i));
        for (u32 i = above, k = 0; i < sizeof g_dtcm && k < (u32)kmax; i += 4)
            if (*(u32 *)(a_dtcm + i) != *(u32 *)(g_dtcm + i))
                k++, plat_log("   dtcm %08X: native %08X game %08X\n", 0x027E0000u + i, *(u32 *)(a_dtcm + i), *(u32 *)(g_dtcm + i));
    }
}
static int native_check(int id, const char *name, Cpu *c, void (*nat)(Cpu *), void (*game)(Cpu *), int cmp_r0) {
    int m = check_mode(id, name);
    if (m == 1) return game(c), 1;
    if (m == 0) return 0;
    check_depth++;
    Cpu c0 = *c;
    check_save();
    nat(c);
    Cpu c1 = *c;
    check_swap();
    *c = c0;
    game(c);
    check_compare(id, name, &c0, cmp_r0 && c1.r[0] != c->r[0], c1.r[0], c1.r[1], c->r[0], c->r[1]);
    check_depth--;
    return 1;
}
/* the same for a native on the native calling convention (hle.json "Name="): r1:r0 compared */
typedef u64 (*NatFn)(Cpu *, u32, u32, u32, u32, u32);
static int native_check_n(int id, const char *name, Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3, NatFn nat, NatFn game, u64 *rv, int cmp_r) {
    int m = check_mode(id, name);
    if (m == 1) return *rv = game(c, sp, r0, r1, r2, r3), 1;
    if (m == 0) return 0;
    check_depth++;
    Cpu c0 = *c;
    c0.r[0] = r0, c0.r[1] = r1, c0.r[2] = r2, c0.r[3] = r3, c0.r[13] = sp, c0.r[14] = c->ret; /* (for the report) */
    Cpu cs = *c;
    check_save();
    u64 n = nat(c, sp, r0, r1, r2, r3);
    check_swap();
    *c = cs;
    *rv = game(c, sp, r0, r1, r2, r3);
    check_compare(id, name, &c0, cmp_r && n != *rv, (u32)n, (u32)(n >> 32), (u32)*rv, (u32)(*rv >> 32));
    check_depth--;
    return 1;
}
void native_report(void) {
    for (int i = 0; i < 64; i++)
        if (n_name[i]) plat_log("native check %s: %u calls, %u differed\n", n_name[i], n_checked[i], n_bad[i]);
}
#define NATIVE_CHECK(id, name, c, nat, game)                                                          \
    if (native_check(id, name, c, nat, game, 1)) return;
#define NATIVE_CHECK_VOID(id, name, c, nat, game) /* (a function whose r0 nobody reads) */             \
    if (native_check(id, name, c, nat, game, 0)) return;
#define NATIVE_CHECK_N(id, name, nat, game)                                                           \
    {                                                                                                 \
        u64 rv_;                                                                                      \
        if (native_check_n(id, name, c, sp, r0, r1, r2, r3, nat, game, &rv_, 1)) return rv_;          \
    }
#define NATIVE_CHECK_NV(id, name, nat, game) /* (a function whose r1:r0 its callers never read) */    \
    {                                                                                                 \
        u64 rv_;                                                                                      \
        if (native_check_n(id, name, c, sp, r0, r1, r2, r3, nat, game, &rv_, 0)) return rv_;          \
    }
#else
void native_report(void) {}
#define NATIVE_CHECK(id, name, c, nat, game)
#define NATIVE_CHECK_VOID(id, name, c, nat, game)
#define NATIVE_CHECK_N(id, name, nat, game)
#define NATIVE_CHECK_NV(id, name, nat, game)
#endif

/* --- 020224E0: a cell's OBJ attributes into an OAM buffer -------------------------------------------
 * (dst, max, cell, mtx, ofs, affine index, double size) -> count. Copies up to min(max, cell count)
 * 6-byte attribute sets (cell +4) to 8-byte slots; with a 2x2 fx32 matrix and/or an offset vector the
 * position moves: the matrix rotates it about the OBJ's centre (shape/size tables 021530D0 width,
 * 021530B8 height) and turns the OBJ affine (attr0 mode 0x100, 0x300 double size, affine index in
 * attr1 bits 9-13), then the offset is added and the position rounded back into attr0/attr1. */
#define OBJ_W 0x021530D0u
#define OBJ_H 0x021530B8u

static s32 fx_mul2(s32 a, s32 x, s32 b, s32 y) { /* (a*x + b*y + 0x1000) >> 12, 64-bit as the ARM's SMLAL */
    s64 t = (s64)b * y + 0x1000 + (s64)a * x;
    return (s32)(u32)((u64)t >> 12);
}

static void obj_cell_copy(Cpu *c) {
    u32 dst = c->r[0], max = c->r[1], cell = c->r[2], m = c->r[3], sp = c->r[13];
    u32 ofs = rd32(sp), aff = (rd16(sp + 4) & 0xFFFFu) << 25, dbl = rd32(sp + 8);
    u32 n = rd16(cell);
    if (max < n) n = max;
    u32 src = rd32(cell + 4);
    for (u32 i = 0; i < n; i = (i + 1) & 0xFFFFu) {
        u32 d = dst + i * 8, s = src + i * 6;
        wr16(d, rd16(s));
        wr16(d + 2, rd16(s + 2));
        wr16(d + 4, rd16(s + 4));
        if (!m && !ofs) continue;
        u32 w = rd32(d);
        s32 x = (s32)((w & 0x1FF0000u) >> 16), y = (s32)(w & 0xFF);
        if (x > 0xFF) x = (s16)(x | 0xFF00);
        if (y > 0x7F) y = (s16)(y | 0xFF00);
        s32 sx = x << 12, sy = y << 12;
        if (m) {
            u32 mode = w & 0x300;
            if (mode != 0x100 && mode != 0x300) mode |= w & 0x30000000u;
            if (mode == 0x300) {
                u32 shape = (w >> 14) & 3, size = w >> 30;
                sx += (s32)rd16(OBJ_W + shape * 8 + size * 2) << 11;
                sy += (s32)rd16(OBJ_H + shape * 8 + size * 2) << 11;
            }
            s32 a = (s32)rd32(m), b = (s32)rd32(m + 4), cc = (s32)rd32(m + 8), dd = (s32)rd32(m + 12);
            u32 newmode = dbl ? 0x300 : 0x100;
            s32 nx = fx_mul2(a, sx, cc, sy), ny = fx_mul2(b, sx, dd, sy);
            w = (rd32(d) & 0xC1FFFCFFu) | newmode | aff;
            wr32(d, w);
            u32 shape = (w >> 14) & 3, size = w >> 30;
            s32 hw = (s32)rd16(OBJ_W + shape * 8 + size * 2) >> 1, hh = (s32)rd16(OBJ_H + shape * 8 + size * 2) >> 1;
            sx = nx + (s32)((u32)cc * (u32)hh + (u32)a * (u32)hw - ((u32)hw << 12));
            sy = ny + (s32)((u32)dd * (u32)hh + (u32)b * (u32)hw - ((u32)hh << 12));
            if (dbl) sx -= hw << 12, sy -= hh << 12;
        }
        if (ofs) sx += (s32)rd32(ofs), sy += (s32)rd32(ofs + 4);
        w = rd32(d);
        wr32(d, (w & 0xFE00FF00u) | ((u32)((sy + 0x800) >> 12) & 0xFF) | (((u32)((sx + 0x800) >> 12) & 0x1FF) << 16));
    }
    c->r[0] = n, c->r[1] = n;
}

void HLE_ObjCellCopy(Cpu *c) {
    NATIVE_CHECK(0, "020224E0 OBJ cell copy", c, obj_cell_copy, F_020224E0)
    obj_cell_copy(c);
}

/* --- 02146DFC MTX_Concat33(a, b, out): out = a * b, 3x3 fx32, each element's 64-bit sum >> 12
 * (truncated); out may be a or b (the game's version goes through a stack copy when out == b) */
static void mtx_concat33(Cpu *c) {
    u32 a = c->r[0], b = c->r[1], o = c->r[2];
    s32 A[9], B[9], R[9];
    for (int i = 0; i < 9; i++) A[i] = (s32)rd32(a + 4 * i), B[i] = (s32)rd32(b + 4 * i);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            s64 s = (s64)A[3 * i] * B[j] + (s64)A[3 * i + 1] * B[3 + j] + (s64)A[3 * i + 2] * B[6 + j];
            R[3 * i + j] = (s32)(u32)((u64)s >> 12);
        }
    for (int i = 0; i < 9; i++) wr32(o + 4 * i, (u32)R[i]);
    c->r[0] = (u32)R[8]; /* (as the game's version leaves it) */
}

void HLE_MtxConcat33(Cpu *c) {
    NATIVE_CHECK(3, "02146DFC MTX_Concat33", c, mtx_concat33, F_02146DFC)
    mtx_concat33(c);
}

/* --- 01FFCF7C: a quaternion (4 fx32 at a) normalised into b with the hardware divider and square
 * root, as the game does: d = 2^56 / |q|^2 (64-bit), s = sqrt(4 |q|^2), each component
 * ((d * s * q_i) >> 32 + 4096) >> 13 */
static __attribute__((noinline, cold)) void quat_normalize_slow(Cpu *c) {
    u32 a = c->r[0], b = c->r[1];
    s32 q0 = (s32)rd32(a), q1 = (s32)rd32(a + 4), q2 = (s32)rd32(a + 8), q3 = (s32)rd32(a + 12);
    u64 l2 = (u64)((s64)q1 * q1 + (s64)q0 * q0 + (s64)q2 * q2 + (s64)q3 * q3);
    wr16(0x04000280u, 2);
    wr32(0x04000290u, 0), wr32(0x04000294u, 0x01000000u);
    wr32(0x04000298u, (u32)l2), wr32(0x0400029Cu, (u32)(l2 >> 32));
    wr16(0x040002B0u, 1);
    u64 p = l2 << 2;
    wr32(0x040002B8u, (u32)p), wr32(0x040002BCu, (u32)(p >> 32));
    while (rd16(0x040002B0u) & 0x8000) {
    }
    s32 s = (s32)rd32(0x040002B4u);
    while (rd16(0x04000280u) & 0x8000) {
    }
    u64 d = (u64)rd32(0x040002A0u) | (u64)rd32(0x040002A4u) << 32;
    u64 m = d * (u64)(s64)s;
    u32 last = 0;
    for (int i = 0; i < 4; i++) {
        s32 qi = (s32)rd32(a + 4 * i); /* (re-read as the game does: b may be a) */
        u64 t = m * (u64)(s64)qi;
        last = (u32)((s32)((u32)(t >> 32) + 4096u) >> 13);
        wr32(b + 4 * i, last);
    }
    c->r[0] = last;
}
static void quat_normalize(Cpu *c) {
    u32 a = c->r[0], b = c->r[1];
    if (UNLIKELY(!(NOK(a, 16) && NOK(b, 16)))) {
        quat_normalize_slow(c);
        return;
    }
    const s32 *pa = NP(a);
    s32 *pb = NP(b);
    s32 q0 = pa[0], q1 = pa[1], q2 = pa[2], q3 = pa[3];
    u64 l2 = (u64)((s64)q1 * q1 + (s64)q0 * q0 + (s64)q2 * q2 + (s64)q3 * q3);
    wr16(0x04000280u, 2);
    wr32(0x04000290u, 0), wr32(0x04000294u, 0x01000000u);
    wr32(0x04000298u, (u32)l2), wr32(0x0400029Cu, (u32)(l2 >> 32));
    wr16(0x040002B0u, 1);
    u64 p = l2 << 2;
    wr32(0x040002B8u, (u32)p), wr32(0x040002BCu, (u32)(p >> 32));
    while (rd16(0x040002B0u) & 0x8000) {
    }
    s32 s = (s32)rd32(0x040002B4u);
    while (rd16(0x04000280u) & 0x8000) {
    }
    u64 d = (u64)rd32(0x040002A0u) | (u64)rd32(0x040002A4u) << 32;
    u64 m = d * (u64)(s64)s;
    u32 last = 0;
    for (int i = 0; i < 4; i++) {
        s32 qi = pa[i]; /* (re-read as the game does: b may be a) */
        u64 t = m * (u64)(s64)qi;
        last = (u32)((s32)((u32)(t >> 32) + 4096u) >> 13);
        pb[i] = (s32)last;
    }
    c->r[0] = last;
}

void HLE_QuatNormalize(Cpu *c) {
    NATIVE_CHECK(4, "01FFCF7C quaternion normalise", c, quat_normalize, F_01FFCF7C)
    quat_normalize(c);
}

/* --- 0214D464 MI_ReadUncompLZ8 (streaming LZ77 decompression of what the card delivers): the
 * context (+0 destination, +4 bytes left, +11 flag byte, +12 flag bits left, +13 pending length byte,
 * +14 pending flag) carried from one chunk to the next exactly as the game keeps it; returns the
 * bytes left. Loads (course and kart models) spend most of their time here. */
#define LZ_BODY(RD, WR)                                                                               \
    for (;;) {                                                                                    \
        if (rem <= 0) break;                                                                      \
        if (nbits == 0) goto next_flags;                                                          \
    bit:                                                                                          \
        if (left == 0) break;                                                                     \
        if (!(flags & 0x80)) {                                                                    \
            u32 b = RD(src);                                                                      \
            src++, rem--, left--;                                                                 \
            WR(dst, b);                                                                           \
            dst++;                                                                                \
        } else {                                                                                  \
            if (half == 0) lenb = RD(src), src++, half = 1, left--;                               \
            if (left == 0) break;                                                                 \
            u32 disp = (((lenb & 15) << 8) | RD(src)) + 1;                                        \
            src++, half = 0, left--;                                                              \
            s32 n = 3 + (s32)(lenb >> 4);                                                         \
            do {                                                                                  \
                u32 b = RD(dst - disp);                                                           \
                rem--;                                                                            \
                WR(dst, b);                                                                       \
                dst++;                                                                            \
            } while (--n > 0);                                                                    \
            lenb = 0;                                                                             \
        }                                                                                         \
        if (rem == 0) break;                                                                      \
        flags <<= 1;                                                                              \
        if (--nbits != 0) goto bit;                                                               \
    next_flags:                                                                                   \
        if (left == 0) break;                                                                     \
        flags = RD(src), src++, nbits = 8, left--;                                                \
    }

#define LZ_RDG(a) rd8(a)
#define LZ_WRG(a, v) wr8(a, v)
#define LZ_RDH(a) (*((const u8 *)RAM_BIAS + (a)))
#define LZ_WRH(a, v) (*((u8 *)RAM_BIAS + (a)) = (u8)(v))

typedef struct {
    u32 src, left, dst, flags, nbits, lenb, half;
    s32 rem;
} LzState;

#define LZ_FUNC(NAME, RD, WR)                                                                         \
    static void NAME(LzState *z) {                                                                \
        u32 src = z->src, left = z->left, dst = z->dst, flags = z->flags, nbits = z->nbits;       \
        u32 lenb = z->lenb, half = z->half;                                                       \
        s32 rem = z->rem;                                                                         \
        LZ_BODY(RD, WR)                                                                           \
        z->src = src, z->left = left, z->dst = dst, z->flags = flags, z->nbits = nbits;           \
        z->lenb = lenb, z->half = half, z->rem = rem;                                             \
    }
LZ_FUNC(lz_fast, LZ_RDH, LZ_WRH)
LZ_FUNC(lz_slow, LZ_RDG, LZ_WRG)

static void lz8_stream(Cpu *c) {
    u32 ctx = c->r[0];
    LzState z = {c->r[1], c->r[2], rd32(ctx), rd8(ctx + 11), rd8(ctx + 12), rd8(ctx + 13), rd8(ctx + 14),
                 (s32)rd32(ctx + 4)};
    /* both buffers in main RAM (the usual case): straight through the bias */
    int fast = z.dst - 0x02001000u < 0x003FF000u && z.rem >= 0 && z.dst + (u32)z.rem + 18 <= 0x02400000u &&
               z.src - 0x02000000u < 0x00400000u && z.src + z.left <= 0x02400000u;
    if (fast) lz_fast(&z);
    else lz_slow(&z);
    wr32(ctx, z.dst);
    wr32(ctx + 4, (u32)z.rem);
    wr8(ctx + 11, z.flags), wr8(ctx + 12, z.nbits), wr8(ctx + 13, z.lenb), wr8(ctx + 14, z.half);
    c->r[0] = (u32)z.rem;
}

void HLE_Lz8Stream(Cpu *c) {
    NATIVE_CHECK(5, "0214D464 LZ77 stream", c, lz8_stream, F_0214D464)
    lz8_stream(c);
}

/* --- 021463A4: the card read loop (CPU transfers, 512-byte pages): for each page the command is
 * issued (02146730), the transfer started, the data port read word by word until the card goes idle
 * (straight into the destination when it is page-aligned, else into the context's page buffer and
 * copied by 021467D0). The card state is at 0x0217FA20 (+28 offset, +32 destination, +36 bytes left).
 * The data port and status reads stay I/O accesses: only the loop around them is native. */
static void card_read_cpu(Cpu *c) {
    const u32 ctx = c->r[0], st = 0x0217FA20u, page = ctx + 32, sp = c->r[13], lr = c->r[14], ret = c->ret;
    for (;;) {
        u32 off = rd32(st + 28), pg = off & ~511u, dst;
        if (pg == off && !((dst = rd32(st + 32)) & 3) && rd32(st + 36) >= 512) {
        } else {
            dst = page;
            wr32(ctx + 8, pg);
        }
        F_02146730(c, sp, (pg >> 8) | 0xB7000000u, pg << 24, 0, 0);
        wr32(0x040001A4u, rd32(ctx + 4));
        u32 n = 0, ctl;
        do {
            ctl = rd32(0x040001A4u);
            if (ctl & 0x00800000u) {
                u32 v = rd32(0x04100010u);
                if (n < 512) wr32(dst + n * 4, v), n++;
            }
        } while (ctl & 0x80000000u);
        if (dst == rd32(st + 32)) {
            wr32(st + 28, rd32(st + 28) + 512);
            wr32(st + 32, rd32(st + 32) + 512);
            u32 left = rd32(st + 36) - 512;
            wr32(st + 36, left);
            if (left) continue;
            break;
        }
        c->r[0] = ctx, c->r[13] = sp, c->r[14] = c->ret = 0x02146484u;
        F_021467D0(c);
        if (c->r[0]) continue;
        break;
    }
    c->r[0] = 0, c->r[13] = sp, c->r[14] = lr, c->ret = ret;
}

void HLE_CardReadCpu(Cpu *c) {
    NATIVE_CHECK(6, "021463A4 card read loop", c, card_read_cpu, F_021463A4)
    card_read_cpu(c);
}

/* --- 0214D1FC MI_CpuCopy8(src, dst, n): bytes, forward (the game's version moves halfwords and
 * words where the alignment allows; for buffers that do not overlap the result is the same) */
static void cpu_copy8(Cpu *c) {
    u32 s = c->r[0], d = c->r[1], n = c->r[2];
    if (!n) return;
    if (s - 0x02000000u < 0x00400000u && s + n <= 0x02400000u && d - 0x02000000u < 0x00400000u && d + n <= 0x02400000u &&
        (d + n <= s || s + n <= d)) {
        memcpy((u8 *)RAM_BIAS + d, (const u8 *)RAM_BIAS + s, n);
        return;
    }
    for (u32 i = 0; i < n; i++) wr8(d + i, rd8(s + i));
}

void HLE_CpuCopy8(Cpu *c) {
    NATIVE_CHECK_VOID(7, "0214D1FC MI_CpuCopy8", c, cpu_copy8, F_0214D1FC)
    cpu_copy8(c);
}

/* --- 01FFCEBC: quaternion product (x, y, z, w fx32; 32-bit products as the game's MUL/MLA), via a
 * stack copy so out may be a or b */
static __attribute__((noinline, cold)) void quat_mul_slow(Cpu *c) {
    u32 a = c->r[0], b = c->r[1], o = c->r[2];
    u32 a0 = rd32(a), a1 = rd32(a + 4), a2 = rd32(a + 8), a3 = rd32(a + 12);
    u32 b0 = rd32(b), b1 = rd32(b + 4), b2 = rd32(b + 8), b3 = rd32(b + 12);
    u32 r0 = (u32)((s32)(a3 * b0 + a0 * b3 + a1 * b2 - a2 * b1) >> 12);
    u32 r1 = (u32)((s32)(a3 * b1 + a1 * b3 + a2 * b0 - a0 * b2) >> 12);
    u32 r2 = (u32)((s32)(a3 * b2 + a2 * b3 + a0 * b1 - a1 * b0) >> 12);
    u32 r3 = (u32)((s32)(a3 * b3 - (a2 * b2 + a0 * b0 + a1 * b1)) >> 12);
    wr32(o, r0), wr32(o + 4, r1), wr32(o + 8, r2), wr32(o + 12, r3);
    c->r[0] = r0, c->r[1] = r1, c->r[2] = r2, c->r[3] = r3;
}
static void quat_mul(Cpu *c) {
    u32 a = c->r[0], b = c->r[1], o = c->r[2];
    if (UNLIKELY(!(NOK(a, 16) && NOK(b, 16) && NOK(o, 16)))) {
        quat_mul_slow(c);
        return;
    }
    const u32 *pa = (const u32 *)NP(a), *pb = (const u32 *)NP(b);
    u32 *po = (u32 *)NP(o);
    u32 a0 = pa[0], a1 = pa[1], a2 = pa[2], a3 = pa[3];
    u32 b0 = pb[0], b1 = pb[1], b2 = pb[2], b3 = pb[3];
    u32 r0 = (u32)((s32)(a3 * b0 + a0 * b3 + a1 * b2 - a2 * b1) >> 12);
    u32 r1 = (u32)((s32)(a3 * b1 + a1 * b3 + a2 * b0 - a0 * b2) >> 12);
    u32 r2 = (u32)((s32)(a3 * b2 + a2 * b3 + a0 * b1 - a1 * b0) >> 12);
    u32 r3 = (u32)((s32)(a3 * b3 - (a2 * b2 + a0 * b0 + a1 * b1)) >> 12);
    po[0] = r0, po[1] = r1, po[2] = r2, po[3] = r3;
    c->r[0] = r0, c->r[1] = r1, c->r[2] = r2, c->r[3] = r3;
}

void HLE_QuatMul(Cpu *c) {
    NATIVE_CHECK(9, "01FFCEBC quaternion product", c, quat_mul, F_01FFCEBC)
    quat_mul(c);
}

/* --- 021483A0: cross product a x b, each component's 64-bit difference rounded (+0x800) >> 12 */
static __attribute__((noinline, cold)) void vec_cross_slow(Cpu *c) {
    u32 a = c->r[0], b = c->r[1], o = c->r[2];
    s64 a0 = (s32)rd32(a), a1 = (s32)rd32(a + 4), a2 = (s32)rd32(a + 8);
    s64 b0 = (s32)rd32(b), b1 = (s32)rd32(b + 4), b2 = (s32)rd32(b + 8);
    u32 x = (u32)((u64)(a1 * b2 - a2 * b1 + 0x800) >> 12), y = (u32)((u64)(a2 * b0 - a0 * b2 + 0x800) >> 12),
        z = (u32)((u64)(a0 * b1 - a1 * b0 + 0x800) >> 12);
    wr32(o, x), wr32(o + 4, y), wr32(o + 8, z);
}
static void vec_cross(Cpu *c) {
    u32 a = c->r[0], b = c->r[1], o = c->r[2];
    if (UNLIKELY(!(NOK(a, 12) && NOK(b, 12) && NOK(o, 12)))) {
        vec_cross_slow(c);
        return;
    }
    const s32 *pa = NP(a), *pb = NP(b);
    u32 *po = (u32 *)NP(o);
    s64 a0 = pa[0], a1 = pa[1], a2 = pa[2];
    s64 b0 = pb[0], b1 = pb[1], b2 = pb[2];
    u32 x = (u32)((u64)(a1 * b2 - a2 * b1 + 0x800) >> 12), y = (u32)((u64)(a2 * b0 - a0 * b2 + 0x800) >> 12),
        z = (u32)((u64)(a0 * b1 - a1 * b0 + 0x800) >> 12);
    po[0] = x, po[1] = y, po[2] = z;
}

void HLE_VecCross(Cpu *c) {
    NATIVE_CHECK_VOID(10, "021483A0 cross product", c, vec_cross, F_021483A0)
    vec_cross(c);
}

/* --- 02039860 VEC_Normalize: as the quaternion one, three components through the DS divider and
 * square root registers; returns (sqrt + 1) >> 1 */
static __attribute__((noinline, cold)) s32 vec_norm_slow(u32 a, u32 b, u32 *last) { /* -> the square root; *last the third component */
    s32 v0 = (s32)rd32(a), v1 = (s32)rd32(a + 4), v2 = (s32)rd32(a + 8);
    u64 l2 = (u64)((s64)v1 * v1 + (s64)v0 * v0 + (s64)v2 * v2);
    wr16(0x04000280u, 2);
    wr32(0x04000290u, 0), wr32(0x04000294u, 0x01000000u);
    wr32(0x04000298u, (u32)l2), wr32(0x0400029Cu, (u32)(l2 >> 32));
    wr16(0x040002B0u, 1);
    u64 p = l2 << 2;
    wr32(0x040002B8u, (u32)p), wr32(0x040002BCu, (u32)(p >> 32));
    while (rd16(0x040002B0u) & 0x8000) {
    }
    s32 s = (s32)rd32(0x040002B4u);
    while (rd16(0x04000280u) & 0x8000) {
    }
    u64 d = (u64)rd32(0x040002A0u) | (u64)rd32(0x040002A4u) << 32;
    u64 m = d * (u64)(s64)s;
    for (int i = 0; i < 3; i++) {
        s32 vi = (s32)rd32(a + 4 * i); /* (re-read: b may be a) */
        u64 t = m * (u64)(s64)vi;
        *last = (u32)((s32)((u32)(t >> 32) + 4096u) >> 13);
        wr32(b + 4 * i, *last);
    }
    return s;
}
static s32 vec_norm(u32 a, u32 b, u32 *last) { /* -> the square root; *last the third component */
    if (UNLIKELY(!(NOK(a, 12) && NOK(b, 12)))) return vec_norm_slow(a, b, last);
    const s32 *pa = NP(a);
    s32 *pb = NP(b);
    s32 v0 = pa[0], v1 = pa[1], v2 = pa[2];
    u64 l2 = (u64)((s64)v1 * v1 + (s64)v0 * v0 + (s64)v2 * v2);
    wr16(0x04000280u, 2);
    wr32(0x04000290u, 0), wr32(0x04000294u, 0x01000000u);
    wr32(0x04000298u, (u32)l2), wr32(0x0400029Cu, (u32)(l2 >> 32));
    wr16(0x040002B0u, 1);
    u64 p = l2 << 2;
    wr32(0x040002B8u, (u32)p), wr32(0x040002BCu, (u32)(p >> 32));
    while (rd16(0x040002B0u) & 0x8000) {
    }
    s32 s = (s32)rd32(0x040002B4u);
    while (rd16(0x04000280u) & 0x8000) {
    }
    u64 d = (u64)rd32(0x040002A0u) | (u64)rd32(0x040002A4u) << 32;
    u64 m = d * (u64)(s64)s;
    for (int i = 0; i < 3; i++) {
        s32 vi = pa[i]; /* (re-read: b may be a) */
        u64 t = m * (u64)(s64)vi;
        *last = (u32)((s32)((u32)(t >> 32) + 4096u) >> 13);
        pb[i] = (s32)*last;
    }
    return s;
}
static void vec_normalize(Cpu *c) {
    u32 last;
    c->r[0] = (u32)((s32)(vec_norm(c->r[0], c->r[1], &last) + 1) >> 1);
}

void HLE_VecNormalize(Cpu *c) {
    NATIVE_CHECK(11, "02039860 VEC_Normalize", c, vec_normalize, F_02039860)
    vec_normalize(c);
}

/* --- 02023D84: a font glyph's pixels into character tiles (the menus' and results' text, drawn while
 * the race loads). A bit reader (020247FC: pointer, bits left, current byte) takes each source pixel
 * of `sbpp` bits; nonzero ones, plus the colour offset, replace the tile row's 4- or 8-bit pixel.
 * Args at r0: +0 tile rows, +4 glyph bits, +8 x, +C y, +10 width, +14 height, +18 bits per glyph
 * row, +1C source bits per pixel, +20 tile bits per pixel (4 or 8), +24 colour offset. */
typedef struct { u32 p; s32 left; u32 cur; } GlyphBits;
static inline u32 arm_lsl(u32 v, u32 s) { s &= 0xFF; return s >= 32 ? 0 : v << s; }
static inline u32 arm_lsr(u32 v, u32 s) { s &= 0xFF; return s >= 32 ? 0 : v >> s; }
static inline u32 arm_asr(u32 v, u32 s) { s &= 0xFF; return (u32)((s32)v >> (s >= 32 ? 31 : s)); }
static u32 glyph_bits(GlyphBits *b, u32 n) {
    s32 left = b->left;
    u32 v;
    if (left >= (s32)n) {
        u32 d = (u32)left - n;
        v = arm_lsr(b->cur, d);
        b->left = (s8)d;
    } else {
        u32 d = n - (u32)left;
        u32 hi = arm_lsl(b->cur, d);
        b->cur = rd8(b->p), b->p++, b->left = 8;
        v = glyph_bits(b, d) | hi;
    }
    return v & arm_asr(0xFF, 8 - n);
}

static void glyph_tiles(Cpu *c) {
    u32 a = c->r[0];
    s32 x = (s32)rd32(a + 8), y = (s32)rd32(a + 0xC);
    s32 xs = x >= 0 ? x : 0, ys = y >= 0 ? y : 0;
    s32 xe = x + (s32)rd32(a + 0x10), ye = y + (s32)rd32(a + 0x14);
    if (xe >= 8) xe = 8;
    if (ye >= 8) ye = 8;
    u32 dbpp = rd32(a + 0x20), sbpp = rd32(a + 0x1C), stride = rd32(a + 0x18), src = rd32(a + 4);
    u32 skipy = (u32)-(y > 0 ? 0 : y), skipx = (u32)-(x > 0 ? 0 : x);
    u32 xend = (u32)xe * dbpp, xbeg = (u32)xs * dbpp;
    u32 bit = skipy * stride + sbpp * skipx;
    u32 dst = rd32(a), col = rd32(a + 0x24);
    if (dbpp == 4) {
        for (u32 row = dst + ((u32)ys << 2), end = dst + ((u32)ye << 2); row < end; row += 4, bit += stride) {
            u32 w = rd32(row);
            GlyphBits b = {src + (bit >> 3), 0, 0};
            glyph_bits(&b, (u32)((s32)bit % 8));
            for (u32 s = xbeg; s < xend; s += 4) {
                u32 v = glyph_bits(&b, sbpp);
                if (v) w = (w & ~arm_lsl(0xF, s)) | arm_lsl(col + v, s);
            }
            wr32(row, w);
        }
    } else {
        for (u32 row = dst + ((u32)ys << 3), end = dst + ((u32)ye << 3); row < end; row += 8, bit += stride) {
            u32 lo = rd32(row), hi = rd32(row + 4);
            GlyphBits b = {src + (bit >> 3), 0, 0};
            glyph_bits(&b, (u32)((s32)bit % 8));
            for (u32 s = xbeg; s < xend; s += 8) {
                u32 v = glyph_bits(&b, sbpp);
                if (!v) continue;
                if (s < 32) lo = (lo & ~arm_lsl(0xFF, s)) | arm_lsl(col + v, s);
                else hi = (hi & ~arm_lsl(0xFF, s - 32)) | arm_lsl(col + v, s - 32);
            }
            wr32(row, lo), wr32(row + 4, hi);
        }
    }
}

void HLE_GlyphTiles(Cpu *c) {
    NATIVE_CHECK_VOID(13, "02023D84 glyph into tiles", c, glyph_tiles, F_02023D84)
    glyph_tiles(c);
}


/* --- 02004B98 FS_ReadFile core (file, dst, len, async) -> bytes read or -1 -------------------------
 * A synchronous read of a file in the ROM archive (its read callback, archive +0x48, is 02005064: an
 * asynchronous card read) costs the game an FS command, the card library's page loop and two thread
 * switches per call; the race's loaders read 1 KB at a time (the reload after the intro: ~1100 calls,
 * a third of its 4.7 M instructions). Here the bytes come from the image straight into the
 * destination and the file moves on as the command leaves it: the request at +0x30 (destination),
 * +0x34 (length asked), +0x38 (length clamped to the file's end, +0x28), the position at +0x2C.
 * Asynchronous reads and other archives take the game's path. FSFile: +0x08 archive, +0x10 its last
 * command (0 READFILE). The card library's own state (0x0217FA20: the last transfer, its page buffer,
 * the card thread's saved context) stays as the last real card read left it: the next one sets what
 * it needs, and nothing reads it in between. */
static void fs_read_file(Cpu *c) {
    u32 file = c->r[0], dst = c->r[1], len = c->r[2], async = c->r[3];
    u32 arc = rd32(file + 8);
    s32 n = (s32)len;
    u32 pos = rd32(file + 0x2C), end = rd32(file + 0x28);
    if (n > (s32)(end - pos)) n = (s32)(end - pos);
    if (n < 0) n = 0;
    if (async || (arc >> 22) != 8 || rd32(arc + 0x48) != 0x02005064u || dst - 0x02000000u >= 0x00400000u ||
        dst + (u32)n > 0x02400000u) {
        F_02004B98(c);
        return;
    }
    wr32(file + 0x10, 0); /* the file's last command: READFILE */
    wr32(file + 0x30, dst), wr32(file + 0x34, len), wr32(file + 0x38, (u32)n);
    if (n && !plat_rom_read(pos, (u8 *)RAM_BIAS + dst, (u32)n)) {
        F_02004B98(c); /* (the image could not be read: the game's path reports it its own way) */
        return;
    }
    wr32(file + 0x2C, pos + (u32)n);
    c->r[0] = (u32)n;
}

void HLE_FsReadFile(Cpu *c) {
    NATIVE_CHECK(14, "02004B98 FS_ReadFile", c, fs_read_file, F_02004B98)
    fs_read_file(c);
}

/* --- 02003670 FINDPATH (the default one): a path, from the directory at file +0x20, to a file id or a
 * directory position. The game walks the archive's name table with a SEEKDIR and a READDIR command
 * per entry, each through the command dispatcher (02003024) and a 1-2 byte table read (02003AD8 ->
 * the archive's table reader): ~4000 instructions per lookup, 315 lookups in the reload after the
 * race's intro. Here the table is read straight from memory when the archive keeps it there (table
 * reader 02004760: archive +0x28 base) and the file is synchronous (+0x0C bit 4) with SEEKDIR and
 * READDIR not overridden by the archive (+0x58 bits 2, 3); anything else takes the game's path.
 * File: +0x08 archive, +0x14 result, +0x20 directory position {archive, own id u16, index u16,
 * table position}, +0x2C parent id, +0x30 command argument, +0x3C path, +0x40 wants a directory,
 * +0x44 output. Archive: +0x1C busy bits (0x200 a synchronous command), +0x34 the name table's
 * offset (8-byte directory entries: sub-table offset, first file id, parent). */
static u32 fp_base;
static u32 fp_tb(u32 pos) { return rd8(fp_base + pos); }

static void fp_done(u32 f, u32 arc, u32 result) { /* a nested synchronous command's end in the dispatcher */
    wr32(arc + 0x1C, rd32(arc + 0x1C) & ~0x200u);
    wr32(f + 0x14, result);
}

static void fp_seekdir(u32 f, u32 arc) { /* 0200399C: to the directory at the argument (+0x30) */
    u32 own = rd16(f + 0x34), e = rd32(arc + 0x34) + own * 8;
    u32 sub = fp_tb(e) | fp_tb(e + 1) << 8 | fp_tb(e + 2) << 16 | fp_tb(e + 3) << 24;
    u32 first = fp_tb(e + 4) | fp_tb(e + 5) << 8, parent = fp_tb(e + 6) | fp_tb(e + 7) << 8;
    wr32(f + 0x20, rd32(f + 0x30)), wr32(f + 0x24, rd32(f + 0x34)), wr32(f + 0x28, rd32(f + 0x38));
    if (!rd16(f + 0x36) && !rd32(f + 0x38)) wr16(f + 0x26, first), wr32(f + 0x28, rd32(arc + 0x34) + sub);
    wr32(f + 0x2C, parent & 0xFFF);
    fp_done(f, arc, 0);
}

/* 0200388C: the next entry into ent (guest address): +0 archive, +4 id, +8 position, +0xC directory,
 * +0x10 name length, +0x14 name; 1 at the table's end */
static int fp_readdir(u32 f, u32 arc, u32 ent) {
    u32 pos = rd32(f + 0x28), b = fp_tb(pos++);
    wr32(ent + 0x10, b & 0x7F), wr32(ent + 0xC, (b >> 7) & 1);
    u32 len = b & 0x7F;
    if (!len) return fp_done(f, arc, 1), 1;
    if (rd32(f + 0x34)) pos += len;
    else {
        for (u32 i = 0; i < len; i++) wr8(ent + 0x14 + i, (u8)fp_tb(pos + i));
        wr8(ent + 0x14 + len, 0);
        pos += len;
    }
    if (b & 0x80) {
        u32 id = fp_tb(pos) | fp_tb(pos + 1) << 8;
        pos += 2;
        wr32(ent, rd32(f + 8)), wr16(ent + 4, (u16)(id & 0xFFF)), wr16(ent + 6, 0), wr32(ent + 8, 0);
    } else {
        wr32(ent, rd32(f + 8)), wr32(ent + 4, rd16(f + 0x26));
        wr16(f + 0x26, (u16)(rd16(f + 0x26) + 1));
    }
    wr32(f + 0x28, pos);
    fp_done(f, arc, 0);
    return 0;
}

static int fp_lower(int ch) { return (u32)(ch - 0x41) <= 0x19 ? ch + 0x20 : ch; }

static void fs_find_path(Cpu *c) {
    u32 f = c->r[0], arc = rd32(f + 8);
    if ((arc >> 22) != 8 || rd32(arc + 0x50) != 0x02004760u || (rd32(arc + 0x58) & 0xC) || !(rd32(f + 0x0C) & 4)) {
        F_02003670(c);
        return;
    }
    fp_base = rd32(arc + 0x28);
    u32 want_dir = rd32(f + 0x40), p = rd32(f + 0x3C), out = rd32(f + 0x44);
    u32 ent = c->r[13] - 36 - 0x9C + 8; /* the game's entry buffer in its frame (left in +0x30) */
    u32 r = 1;
    wr32(arc + 0x1C, rd32(arc + 0x1C) | 0x200);
    fp_seekdir(f, arc);
    while (rd8(p)) {
        u32 n = 0, ch;
        while ((ch = rd8(p + n)) && ch != '/' && ch != '\\') n++;
        int dir = ch != 0 || want_dir;
        if (!n || n > 0x7F) goto done; /* (".." longer than 127: same as the game, checked after the dots) */
        if (rd8(p) == '.' && n == 1) {
            p += 1;
        } else if (rd8(p) == '.' && n == 2 && rd8(p + 1) == '.') {
            if (rd16(f + 0x24)) { /* 02003AA4: to the parent */
                u32 parent = rd32(f + 0x2C);
                wr32(f + 0x0C, rd32(f + 0x0C) | 4);
                wr32(f + 0x30, rd32(f + 8)), wr32(f + 0x38, 0), wr16(f + 0x36, 0), wr16(f + 0x34, (u16)parent);
                wr32(arc + 0x1C, rd32(arc + 0x1C) | 0x200);
                fp_seekdir(f, arc);
            }
            p += 2;
        } else {
            wr32(f + 0x30, ent), wr32(f + 0x34, 0);
            for (;;) {
                wr32(arc + 0x1C, rd32(arc + 0x1C) | 0x200);
                if (fp_readdir(f, arc, ent)) goto done;
                if (rd32(ent + 0xC) != (u32)dir || rd32(ent + 0x10) != n) continue;
                u32 i = 0;
                while (i < n && fp_lower(rd8(p + i)) == fp_lower(rd8(ent + 0x14 + i))) i++;
                if (i < n) continue;
                break;
            }
            if (dir) {
                wr32(f + 0x30, rd32(ent)), wr32(f + 0x34, rd32(ent + 4)), wr32(f + 0x38, rd32(ent + 8));
                p += n;
                wr32(arc + 0x1C, rd32(arc + 0x1C) | 0x200);
                fp_seekdir(f, arc);
            } else {
                if (want_dir) goto done;
                wr32(out, rd32(ent)), wr32(out + 4, rd32(ent + 4));
                r = 0;
                goto done;
            }
        }
        if (rd8(p)) p++; /* the separator */
    }
    if (want_dir) wr32(out, rd32(f + 0x20)), wr32(out + 4, rd32(f + 0x24)), wr32(out + 8, rd32(f + 0x28)), r = 0;
done:
    c->r[0] = r;
}

void HLE_FsFindPath(Cpu *c) {
    NATIVE_CHECK(15, "02003670 FINDPATH", c, fs_find_path, F_02003670)
    fs_find_path(c);
}

/* --- Natives on the native calling convention (hle.json "Name="): the game's callers pass r0-r3 and
 * take r1:r0 back as they do with the game's version, which stays compiled and runs whenever a
 * pointer is outside main RAM and DTCM. The kart's small math, run for every kart every frame. */
static inline u32 bits12(s64 p) { return (u32)((u64)p >> 12); } /* bits 12..43 of a 64-bit product */

/* 01FFCE48 (a, b, out, t): out = a + t (b - a) per component (x, y, z, w; 32-bit products >> 12) */
static u64 blend4(Cpu *c, u32 sp, u32 a, u32 b, u32 o, u32 t) {
    if (!(NOK(a, 16) && NOK(b, 16) && NOK(o, 16))) return F_01FFCE48(c, sp, a, b, o, t);
    s32 *pa = NP(a), *pb = NP(b), *po = NP(o), v = 0;
    for (int i = 0; i < 4; i++) {
        s32 x = pa[i];
        v = x + ((s32)(t * (u32)(pb[i] - x)) >> 12);
        po[i] = v;
    }
    return (u64)b << 32 | (u32)v;
}
static u64 NAT_Blend4_(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {
    NATIVE_CHECK_N(18, "01FFCE48 quaternion blend", blend4, F_01FFCE48)
    return blend4(c, sp, r0, r1, r2, r3);
}
u64 NAT_Blend4(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) { /* (the profiler books the native's time and misses to the function it replaces) */
    PROF_ENTER(0x01FFCE48u);
    u64 r_ = NAT_Blend4_(c, sp, r0, r1, r2, r3);
    PROF_LEAVE;
    return r_;
}

/* 01FFD190 (axis, angle, out): out = (axis * sin (each rounded, >> 12), cos), sin and cos from the
 * game's table at 0215D4B4 (s16 pairs, 4096 steps); returns cos, r1 the third component */
static u64 axis_angle(Cpu *c, u32 sp, u32 a, u32 ang, u32 o, u32 r3) {
    if (!(NOK(a, 12) && NOK(o, 16))) return F_01FFD190(c, sp, a, ang, o, r3);
    u32 i = ((ang << 15) >> 16) >> 4;
    const s16 *lut = (const s16 *)(RAM_BIAS + 0x0215D4B4u);
    s64 sn = lut[2 * i];
    s32 *pa = NP(a), *po = NP(o);
    po[0] = bits12(pa[0] * sn + 0x800);
    po[1] = bits12(pa[1] * sn + 0x800);
    u32 z = bits12(pa[2] * sn + 0x800);
    po[2] = z;
    s32 cs = lut[2 * i + 1];
    po[3] = cs;
    return (u64)z << 32 | (u32)cs;
}
static u64 NAT_AxisAngle_(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {
    NATIVE_CHECK_N(19, "01FFD190 axis-angle quaternion", axis_angle, F_01FFD190)
    return axis_angle(c, sp, r0, r1, r2, r3);
}
u64 NAT_AxisAngle(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) { /* (the profiler books the native's time and misses to the function it replaces) */
    PROF_ENTER(0x01FFD190u);
    u64 r_ = NAT_AxisAngle_(c, sp, r0, r1, r2, r3);
    PROF_LEAVE;
    return r_;
}

/* 01FFCD84 (out, q): the 3x4 matrix of quaternion q (x, y, z, w; 32-bit products >> 11), translation 0 */
static u64 quat_matrix(Cpu *c, u32 sp, u32 o, u32 q, u32 r2, u32 r3) {
    if (!(NOK(q, 16) && NOK(o, 48))) return F_01FFCD84(c, sp, o, q, r2, r3);
    s32 *pq = NP(q), *m = NP(o);
    u32 x = pq[0], y = pq[1], z = pq[2], w = pq[3];
#define H(a, b) ((s32)((a) * (b)) >> 11)
    s32 xx = H(x, x), yy = H(y, y), zz = H(z, z), xy = H(x, y), xz = H(x, z), yz = H(y, z), wx = H(w, x), wy = H(w, y),
        wz = H(w, z);
#undef H
    m[0] = 0x1000 - (yy + zz), m[1] = xy + wz, m[2] = xz - wy;
    m[3] = xy - wz, m[4] = 0x1000 - (zz + xx), m[5] = yz + wx;
    m[6] = xz + wy, m[7] = yz - wx, m[8] = 0x1000 - (xx + yy);
    m[9] = m[10] = m[11] = 0;
    return o;
}
static u64 NAT_QuatMatrix_(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {
    NATIVE_CHECK_N(20, "01FFCD84 quaternion matrix", quat_matrix, F_01FFCD84)
    return quat_matrix(c, sp, r0, r1, r2, r3);
}
u64 NAT_QuatMatrix(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) { /* (the profiler books the native's time and misses to the function it replaces) */
    PROF_ENTER(0x01FFCD84u);
    u64 r_ = NAT_QuatMatrix_(c, sp, r0, r1, r2, r3);
    PROF_LEAVE;
    return r_;
}

/* 02146F98 MTX_RotAxis33(out, axis, s, c): rotation by (sin, cos) about a unit axis, 3x3; the
 * (1 - c) terms keep bits 24..55 of their 64-bit products, the s terms bits 12..43 */
static u64 rot_axis33(Cpu *c, u32 sp, u32 o, u32 a, u32 sn, u32 cs) {
    if (!(NOK(a, 12) && NOK(o, 36))) return F_02146F98(c, sp, o, a, sn, cs);
    s32 *pa = NP(a), *m = NP(o);
    s64 x = pa[0], y = pa[1], z = pa[2], k = (s32)(0x1000u - cs), s = (s32)sn;
    u64 tx = (u64)(k * x), ty = (u64)(k * y);
#define B24(p) ((u32)((u64)(p) >> 24))
    m[0] = B24((u64)k * (u64)(x * x)) + cs;
    m[4] = B24((u64)k * (u64)(y * y)) + cs;
    m[8] = B24((u64)k * (u64)(z * z)) + cs;
    u32 xy = B24((u64)y * tx), xz = B24((u64)z * tx), yz = B24((u64)z * ty);
#undef B24
    u32 sx = bits12(s * x), sy = bits12(s * y), sz = bits12(s * z);
    m[1] = xy + sz, m[3] = xy - sz;
    m[2] = xz - sy, m[6] = xz + sy;
    u32 r1 = yz - sx;
    m[5] = yz + sx, m[7] = r1;
    return (u64)r1 << 32 | o;
}
static u64 NAT_RotAxis33_(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {
    NATIVE_CHECK_N(21, "02146F98 MTX_RotAxis33", rot_axis33, F_02146F98)
    return rot_axis33(c, sp, r0, r1, r2, r3);
}
u64 NAT_RotAxis33(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) { /* (the profiler books the native's time and misses to the function it replaces) */
    PROF_ENTER(0x02146F98u);
    u64 r_ = NAT_RotAxis33_(c, sp, r0, r1, r2, r3);
    PROF_LEAVE;
    return r_;
}

/* 01FFD0E8 (out, a, b): the quaternion turning unit vector a onto b: (a x b, 1/2 s) / s with
 * s = sqrt(2 (1 + a.b)) by the DS square root and FX_Div (the divider); 0 and the identity (0215 5194)
 * when s <= 0, else 1 */
static u64 shortest_arc(Cpu *c, u32 sp, u32 o, u32 a, u32 b, u32 r3) {
    if (!(NOK(a, 12) && NOK(b, 12) && NOK(o, 16))) return F_01FFD0E8(c, sp, o, a, b, r3);
    s32 *pa = NP(a), *pb = NP(b), *po = NP(o);
    s64 a0 = pa[0], a1 = pa[1], a2 = pa[2], b0 = pb[0], b1 = pb[1], b2 = pb[2];
    u32 x[3] = {bits12(a1 * b2 - a2 * b1 + 0x800), bits12(a2 * b0 - a0 * b2 + 0x800), bits12(a0 * b1 - a1 * b0 + 0x800)};
    u32 dot = (u32)(((u64)(a1 * b1 + a0 * b0 + a2 * b2) + 0x800) >> 12);
    u32 q = (dot + 0x1000) << 1, s = 0;
    if ((s32)q > 0) { /* 02147E8C: 64-bit square root of q << 32, rounded to fx32 */
        wr16(0x040002B0u, 1);
        wr32(0x040002B8u, 0), wr32(0x040002BCu, q);
        while (rd16(0x040002B0u) & 0x8000) {
        }
        s = (rd32(0x040002B4u) + 0x200) >> 10;
    }
    const s32 *id = NP(0x02155194u);
    u32 r1 = (u32)id[1];
    po[0] = id[0], po[1] = id[1], po[2] = id[2], po[3] = id[3];
    if ((s32)s <= 0) return (u64)r1 << 32;
    for (int i = 0; i < 3; i++) {
        u32 r0 = x[i], q1 = s, q2, q3, q12;
        HLEI_FX_Div(&r0, &q1, &q2, &q3, &q12);
        po[i] = r0, r1 = q1;
    }
    po[3] = (u32)((s32)s >> 1);
    return (u64)r1 << 32 | 1u;
}
static u64 NAT_ShortestArc_(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {
    NATIVE_CHECK_N(23, "01FFD0E8 shortest-arc quaternion", shortest_arc, F_01FFD0E8)
    return shortest_arc(c, sp, r0, r1, r2, r3);
}
u64 NAT_ShortestArc(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) { /* (the profiler books the native's time and misses to the function it replaces) */
    PROF_ENTER(0x01FFD0E8u);
    u64 r_ = NAT_ShortestArc_(c, sp, r0, r1, r2, r3);
    PROF_LEAVE;
    return r_;
}

/* 020AE7C4 (a, b, c, out): a and b as two decimal digits, c as three (the game's DivS32: quotient
 * toward zero, remainder with the dividend's sign); r1:r0 = c % 10 : c / 10 */
static u64 digits7(Cpu *c, u32 sp, u32 a, u32 b, u32 v, u32 o) {
    if (!NOK(o, 28)) return F_020AE7C4(c, sp, a, b, v, o);
    s32 *p = NP(o), x = (s32)a, y = (s32)b, z = (s32)v;
    p[0] = x / 10, p[1] = x % 10, p[2] = y / 10, p[3] = y % 10, p[4] = z / 100;
    p[5] = (s32)((u32)z - (u32)p[4] * 100u) / 10;
    p[6] = z % 10;
    return (u64)(u32)(z % 10) << 32 | (u32)(z / 10);
}
static u64 NAT_Digits7_(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {
    NATIVE_CHECK_N(24, "020AE7C4 HUD digits", digits7, F_020AE7C4)
    return digits7(c, sp, r0, r1, r2, r3);
}
u64 NAT_Digits7(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) { /* (the profiler books the native's time and misses to the function it replaces) */
    PROF_ENTER(0x020AE7C4u);
    u64 r_ = NAT_Digits7_(c, sp, r0, r1, r2, r3);
    PROF_LEAVE;
    return r_;
}

/* 0214818C VEC_Normalize (the SDK's; 02039860's twin): r1:r0 = out : its third component */
static u64 vec_normalize2(Cpu *c, u32 sp, u32 a, u32 b, u32 r2, u32 r3) {
    (void)c, (void)sp, (void)r2, (void)r3;
    u32 last;
    vec_norm(a, b, &last);
    return (u64)b << 32 | last;
}
static u64 NAT_VecNormalize2_(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {
    NATIVE_CHECK_N(29, "0214818C VEC_Normalize", vec_normalize2, F_0214818C)
    return vec_normalize2(c, sp, r0, r1, r2, r3);
}
u64 NAT_VecNormalize2(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) { /* (the profiler books the native's time and misses to the function it replaces) */
    PROF_ENTER(0x0214818Cu);
    u64 r_ = NAT_VecNormalize2_(c, sp, r0, r1, r2, r3);
    PROF_LEAVE;
    return r_;
}

/* 0213327C unsigned divide (the runtime library's): r1:r0 = remainder : quotient; a zero divisor
 * goes to the game's loop */
static u64 udiv32(Cpu *c, u32 sp, u32 n, u32 d, u32 r2, u32 r3) {
    if (!d) return F_0213327C(c, sp, n, d, r2, r3);
    return (u64)(n % d) << 32 | n / d;
}
static u64 NAT_UDiv32_(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {
    NATIVE_CHECK_N(30, "0213327C unsigned divide", udiv32, F_0213327C)
    return udiv32(c, sp, r0, r1, r2, r3);
}
u64 NAT_UDiv32(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) { /* (the profiler books the native's time and misses to the function it replaces) */
    PROF_ENTER(0x0213327Cu);
    u64 r_ = NAT_UDiv32_(c, sp, r0, r1, r2, r3);
    PROF_LEAVE;
    return r_;
}

/* 02013C78 (out, pivots, bases, idx): an NSBCA rotation as a 3x3 (bit 15 of idx): a pivot entry (6
 * bytes: the pivot index and sign flags, then two values) through the game's table at 02152C30 (4
 * bytes per pivot: where the values and their negations go), else a basis entry (5 halfwords >> 3, their
 * low bits the sixth value, 13-bit signed); r1:r0 = the last byte read : 0, or the sixth value : 1 */
static u64 anim_rot(Cpu *c, u32 sp, u32 o, u32 piv, u32 bas, u32 idx) {
    u32 i = idx & 0x7FFF;
    if (idx & 0x8000) {
        u32 e = piv + i * 6;
        if (!(NOK(o, 36) && !(e & 1) && (e - 0x02000000u) < 0x3FFFFAu)) return F_02013C78(c, sp, o, piv, bas, idx);
        const s16 *h = (const s16 *)(RAM_BIAS + e);
        u32 pi = (u32)h[0] & 0xF;
        const u8 *t = (const u8 *)(RAM_BIAS + 0x02152C30u + pi * 4);
        if (pi > 8 || t[0] > 8 || t[1] > 8 || t[2] > 8 || t[3] > 8) return F_02013C78(c, sp, o, piv, bas, idx);
        s32 *m = NP(o), a = h[1], b = h[2];
        for (int k = 8; k >= 0; k--) m[k] = 0;
        m[pi] = (h[0] & 0x10) ? -0x1000 : 0x1000;
        m[t[0]] = a, m[t[1]] = b;
        m[t[2]] = (h[0] & 0x20) ? -b : b;
        m[t[3]] = (h[0] & 0x40) ? -a : a;
        return (u64)t[3] << 32;
    }
    u32 e = bas + i * 10;
    if (!(NOK(o, 24) && !(e & 1) && (e - 0x02000000u) < 0x3FFFF6u)) return F_02013C78(c, sp, o, piv, bas, idx);
    const s16 *h = (const s16 *)(RAM_BIAS + e);
    s32 *m = NP(o);
    m[4] = h[4] >> 3, m[0] = h[0] >> 3, m[1] = h[1] >> 3, m[2] = h[2] >> 3, m[3] = h[3] >> 3;
    u32 v = (u32)(h[4] & 7) << 12 | (u32)(h[0] & 7) << 9 | (u32)(h[1] & 7) << 6 | (u32)(h[2] & 7) << 3 | (u32)(h[3] & 7);
    s32 w = (s32)(v << 19) >> 19;
    m[5] = w;
    return (u64)(u32)w << 32 | 1u;
}
static u64 NAT_AnimRot_(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) {
    NATIVE_CHECK_N(32, "02013C78 NSBCA rotation", anim_rot, F_02013C78)
    return anim_rot(c, sp, r0, r1, r2, r3);
}
u64 NAT_AnimRot(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3) { /* (the profiler books the native's time and misses to the function it replaces) */
    PROF_ENTER(0x02013C78u);
    u64 r_ = NAT_AnimRot_(c, sp, r0, r1, r2, r3);
    PROF_LEAVE;
    return r_;
}

