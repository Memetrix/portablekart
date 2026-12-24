/* The race HUD's sprite lettering (LAP, places, START, GOAL, the course's name) upscaled 2x by EPX
 * on its palette indices, so the GE's 1.4x stretch filters a smooth edge instead of doubling every
 * other pixel. Kept per cached sprite (tag: the sprite cache's key and pixel hash). Switch file
 * mkds_no_up turns it off (before/after); it is read at boot. */
#include <pspkernel.h>
#include <stdio.h>
#include "rt.h"
#include "hud_up.h"

/* one copy per sprite cache slot (obj_ge.c CACHE_SLOTS): a shared slot could be rewritten by a
 * second sprite before the GE has drawn the first from it */
#define UP_SLOTS 96
#define UP_BYTES 16384 /* a 32x32 sprite at 2x in 32-bit colour, or a 64x64 one at 2x in indices */
static u8 (*up_mem)[UP_BYTES]; /* (taken by hud_up_alloc; none on a PSP-1000: the sprites stay as they are) */
static u32 up_key[UP_SLOTS], up_hash[UP_SLOTS], up_clut[UP_SLOTS];
static u8 up_fmt[UP_SLOTS];
static u8 *x4, *x2;
/* larger sprites (up to 64x64: the start and finish signs, big icons): a small pool of 2x 32-bit
 * copies, least recently used first, never one already drawn from this frame */
#define BIG_SLOTS 16
#define BIG_BYTES (128 * 128 * 4)
static u8 (*big_mem)[BIG_BYTES];
static u32 big_key[BIG_SLOTS], big_hash[BIG_SLOTS], big_clut[BIG_SLOTS], big_used[BIG_SLOTS], big_bw[BIG_SLOTS];
static int on = -1, look = 1; /* look (switch mkds_up_look): 0 soft, 1 crisp edges (the default: the user's pick), 2 bolder */

const char *plat_game_dir(void);
void hud_up_init(void) {
    if (on >= 0) return;
    char path[300];
    snprintf(path, sizeof path, "%s/mkds_no_up", plat_game_dir());
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    on = fd < 0;
    if (fd >= 0) sceIoClose(fd);
    snprintf(path, sizeof path, "%s/mkds_up_look", plat_game_dir());
    fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd >= 0) {
        char t[4] = {0};
        sceIoRead(fd, t, 3);
        sceIoClose(fd);
        look = t[0] - '0';
        if (look < 0 || look > 2) look = 1;
    }
}

static u32 edge_alpha(u32 al);
static void epx2(const u8 *src, int bw, int h, u8 *dst) {
    int dw = bw * 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < bw; x++) {
            u8 p = src[y * bw + x];
            u8 a = y ? src[(y - 1) * bw + x] : p, d = y + 1 < h ? src[(y + 1) * bw + x] : p;
            u8 c = x ? src[y * bw + x - 1] : p, b = x + 1 < bw ? src[y * bw + x + 1] : p;
            u8 e0 = p, e1 = p, e2 = p, e3 = p;
            if (c == a && c != d && a != b) e0 = a;
            if (a == b && a != c && b != d) e1 = b;
            if (d == c && d != b && c != a) e2 = c;
            if (b == d && b != a && d != c) e3 = d;
            u8 *o = dst + (y * 2) * dw + x * 2;
            o[0] = e0, o[1] = e1, o[dw] = e2, o[dw + 1] = e3;
        }
}

/* EPX twice (4x), then each 2x2 block of the 4x picture averaged through the palette into one
 * 32-bit texel of a 2x texture: smooth, anti-aliased curves at the PSP's stretch */
static void up4(const u8 *tex, int bw, int h, const u32 *clut, u32 *o) {
    epx2(tex, bw, h, x2);
    epx2(x2, bw * 2, h * 2, x4);
    int w4 = bw * 4;
    for (int y = 0; y < h * 2; y++)
        for (int x = 0; x < bw * 2; x++) {
            u32 r = 0, g = 0, b = 0, a = 0;
            for (int k = 0; k < 4; k++) {
                u32 c = clut[x4[(y * 2 + (k >> 1)) * w4 + x * 2 + (k & 1)]];
                u32 ca = c >> 24;
                a += ca, r += (c & 0xFF) * ca, g += ((c >> 8) & 0xFF) * ca, b += ((c >> 16) & 0xFF) * ca;
            }
            u32 al = edge_alpha(a / 4);
            o[y * bw * 2 + x] = a && al ? al << 24 | (b / a) << 16 | (g / a) << 8 | (r / a) : 0;
        }
}


/* the same for direct-colour sprites (1555, bit 15 opaque): EPX on the colours themselves */
static u16 *x4c, *x2c; /* (the same scratch memory as x4r, x2r: one copy is made at a time) */
static void epx2c(const u16 *src, int bw, int h, u16 *dst) {
    int dw = bw * 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < bw; x++) {
            u16 p = src[y * bw + x];
            u16 a = y ? src[(y - 1) * bw + x] : p, d = y + 1 < h ? src[(y + 1) * bw + x] : p;
            u16 c = x ? src[y * bw + x - 1] : p, b = x + 1 < bw ? src[y * bw + x + 1] : p;
            u16 e0 = p, e1 = p, e2 = p, e3 = p;
            if (c == a && c != d && a != b) e0 = a;
            if (a == b && a != c && b != d) e1 = b;
            if (d == c && d != b && c != a) e2 = c;
            if (b == d && b != a && d != c) e3 = d;
            u16 *o = dst + (y * 2) * dw + x * 2;
            o[0] = e0, o[1] = e1, o[dw] = e2, o[dw + 1] = e3;
        }
}

static u32 edge_alpha(u32 al) {
    if (look == 1) return al < 64 ? 0 : al > 192 ? 255 : (al - 64) * 2; /* crisp: a steeper edge */
    if (look == 2) return al * 3 / 2 > 255 ? 255 : al * 3 / 2; /* bolder: the edge reaches out */
    return al;
}

static void up4c(const u16 *tex, int bw, int h, u32 *o) {
    epx2c(tex, bw, h, x2c);
    epx2c(x2c, bw * 2, h * 2, x4c);
    int w4 = bw * 4;
    for (int y = 0; y < h * 2; y++)
        for (int x = 0; x < bw * 2; x++) {
            u32 r = 0, g = 0, b = 0, n = 0;
            for (int k = 0; k < 4; k++) {
                u16 c = x4c[(y * 2 + (k >> 1)) * w4 + x * 2 + (k & 1)];
                if (!(c & 0x8000)) continue;
                n++, r += c & 31, g += (c >> 5) & 31, b += (c >> 10) & 31;
            }
            u32 al = edge_alpha(n * 255 / 4);
            o[y * bw * 2 + x] = n && al ? al << 24 | (b * 255 / (31 * n)) << 16 | (g * 255 / (31 * n)) << 8 | (r * 255 / (31 * n)) : 0;
        }
}

static const u8 *big_copy(const u8 *tex, int bw, int h, u32 key, u32 hash, u32 ch, const u32 *clut, int direct);
u32 hud_up_clut_hash(const u32 *clut) {
    u32 ch = 0; /* the colours it uses decide the texture too */
    for (int i = 0; i < 256; i += 7) ch = ch * 31 + clut[i];
    return ch;
}
const u8 *hud_up_texture(const u8 *tex, int bw, int h, int slot, u32 key, u32 hash, const u32 *clut, int *rgba) {
    return hud_up_texture_ch(tex, bw, h, slot, key, hash, clut, hud_up_clut_hash(clut), rgba);
}
/* the same with the palette's hash already taken (once a frame: the race HUD's cheaper path) */
const u8 *hud_up_texture_ch(const u8 *tex, int bw, int h, int slot, u32 key, u32 hash, const u32 *clut, u32 ch, int *rgba) {
    if (on != 1 || bw > 64 || h > 64) return 0;
    *rgba = 1;
    if (bw <= 32 && h <= 32) { /* one copy per sprite cache slot */
        if (slot < 0 || slot >= UP_SLOTS) return 0;
        int ui = slot;
        if (up_key[ui] != key || up_hash[ui] != hash || up_clut[ui] != ch || up_fmt[ui] != 1) {
            up4(tex, bw, h, clut, (u32 *)up_mem[ui]);
            sceKernelDcacheWritebackRange(up_mem[ui], (u32)bw * h * 16);
            up_key[ui] = key, up_hash[ui] = hash, up_clut[ui] = ch, up_fmt[ui] = 1;
        }
        return up_mem[ui];
    }
    return big_copy(tex, bw, h, key, hash, ch, clut, 0);
}

/* a 2x copy in the big pool; direct: tex is 1555 colour (no palette) */
static const u8 *big_copy(const u8 *tex, int bw, int h, u32 key, u32 hash, u32 ch, const u32 *clut, int direct) {
    int hit = -1, free_ = -1;
    u32 oldest = 0xFFFFFFFFu;
    for (int i = 0; i < BIG_SLOTS; i++) {
        if (big_key[i] == key && big_hash[i] == hash && big_clut[i] == ch && big_bw[i] == (u32)bw) hit = i;
        if (big_used[i] != g_frame && big_used[i] < oldest) oldest = big_used[i], free_ = i;
    }
    if (hit < 0) {
        if (free_ < 0) return 0; /* every copy is drawn from this frame: the original this once */
        hit = free_;
        if (direct) up4c((const u16 *)tex, bw, h, (u32 *)big_mem[hit]);
        else up4(tex, bw, h, clut, (u32 *)big_mem[hit]);
        sceKernelDcacheWritebackRange(big_mem[hit], (u32)bw * h * 16);
        big_key[hit] = key, big_hash[hit] = hash, big_clut[hit] = ch, big_bw[hit] = (u32)bw;
    }
    big_used[hit] = g_frame;
    return big_mem[hit];
}

/* a direct-colour sprite (bitmap OBJ, or 8-bit with an extended palette already resolved to 1555):
 * not in the sprite cache, so its pixels are its tag */
const u8 *hud_up_direct(const u8 *tex, int bw, int h) {
    if (on != 1 || bw > 64 || h > 64) return 0;
    const u32 *q = (const u32 *)tex;
    u32 hx = 0, hs = 0;
    for (int i = 0; i < bw * h / 2; i++) hx = ((hx << 5) | (hx >> 27)) ^ q[i], hs += q[i];
    return big_copy(tex, bw, h, 0xD1000000u | (u32)bw << 8 | (u32)h, hx ^ (hs * 2654435761u), 0, 0, 1);
}

/* the same for the UI's own 32-bit copies of the game's art: EPX on the colours (all transparent
 * texels count as one) */
static u32 *x4r, *x2r;
void hud_up_alloc(void) {
    hud_up_init();
    if (g_low_mem) on = 0;
    if (on != 1) return;
    up_mem = big_alloc(UP_SLOTS * UP_BYTES), big_mem = big_alloc(BIG_SLOTS * BIG_BYTES);
    x4r = big_alloc(256 * 256 * 4), x2r = big_alloc(128 * 128 * 4);
    x4 = (u8 *)x4r, x2 = (u8 *)x2r, x4c = (u16 *)x4r, x2c = (u16 *)x2r;
}
static void epx2r(const u32 *src, int bw, int h, u32 *dst) {
    int dw = bw * 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < bw; x++) {
            u32 p = src[y * bw + x];
            u32 a = y ? src[(y - 1) * bw + x] : p, d = y + 1 < h ? src[(y + 1) * bw + x] : p;
            u32 c = x ? src[y * bw + x - 1] : p, b = x + 1 < bw ? src[y * bw + x + 1] : p;
            u32 e0 = p, e1 = p, e2 = p, e3 = p;
            if (c == a && c != d && a != b) e0 = a;
            if (a == b && a != c && b != d) e1 = b;
            if (d == c && d != b && c != a) e2 = c;
            if (b == d && b != a && d != c) e3 = d;
            u32 *o = dst + (y * 2) * dw + x * 2;
            o[0] = e0, o[1] = e1, o[dw] = e2, o[dw + 1] = e3;
        }
}

int hud_up_rgba(const u32 *src, int w, int h, u32 *dst) {
    hud_up_init();
    if (on != 1 || w > 64 || h > 64) return 0;
    static u32 __attribute__((aligned(16))) in[64 * 64];
    for (int i = 0; i < w * h; i++) in[i] = src[i] >> 24 ? src[i] : 0;
    epx2r(in, w, h, x2r);
    epx2r(x2r, w * 2, h * 2, x4r);
    int w4 = w * 4;
    for (int y = 0; y < h * 2; y++)
        for (int x = 0; x < w * 2; x++) {
            u32 r = 0, g = 0, b = 0, a = 0;
            for (int k = 0; k < 4; k++) {
                u32 c = x4r[(y * 2 + (k >> 1)) * w4 + x * 2 + (k & 1)];
                u32 ca = c >> 24;
                a += ca, r += (c & 0xFF) * ca, g += ((c >> 8) & 0xFF) * ca, b += ((c >> 16) & 0xFF) * ca;
            }
            u32 al = edge_alpha(a / 4);
            dst[y * w * 2 + x] = a && al ? al << 24 | (b / a) << 16 | (g / a) << 8 | (r / a) : 0;
        }
    sceKernelDcacheWritebackRange(dst, (u32)w * h * 16);
    return 1;
}
