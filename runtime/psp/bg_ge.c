/* A 2D engine's picture on the GE (menus): the backdrop, the BG layers back to front with the
 * sprites of each priority and the 3D layer in their places.
 *
 * A text BG is one sprite per visible 8x8 tile. The tiles are copied into an atlas in GE texture
 * format (4 bpp stays T4, 8 bpp T8; DS and GE agree on the nibble order) and the palette becomes the
 * CLUT: for 4 bpp all 16 banks are loaded once and each sprite group picks its bank with the CLUT
 * offset, extended palettes are loaded per bank. Affine layers are rendered by the software 2D
 * engine and drawn as a texture. Blending: BLDCNT alpha with fixed GE factors, brightness through
 * the CLUT; windows and mosaic are not implemented (as in software). */
#include <pspgu.h>
#include <pspkernel.h>
#include <malloc.h>
#include <string.h>
#include "rt.h"
#include "gpu2d.h"
#include "obj_ge.h"
#include "bg_ge.h"
#include "gecheck.h"
#include "ui.h"

/* tile atlases: 512x128 texels, tile t at ((t & 63) * 8, (t >> 6) * 8) */
#define ATLAS_BYTES (512 * 128)
#define ATLASES 4
typedef struct {
    u32 key;          /* char base << 1 | 8 bpp */
    u8 done[1024];    /* tile converted this frame */
    u8 empty[1024];   /* tile without an opaque texel (valid when done) */
    int g0, g1;       /* 64-tile row groups converted and not yet written back */
} Atlas;
static u8 (*atlas_mem)[ATLASES][ATLAS_BYTES]; /* two */
static Atlas atlas[2][ATLASES];
static int natlas[2];

/* CLUTs for the frame: the BG palette with every 16th entry transparent (4 bpp) or entry 0 (8 bpp),
 * and a pool for extended-palette banks and brightness-adjusted copies */
static u32 __attribute__((aligned(64))) clut4[2][256], clut8[2][256];
#define POOL 48
static u32 __attribute__((aligned(64))) pool[POOL][256];
static struct {
    const u16 *src;
    int bright; /* 0 none, else BLDCNT brightness mode << 8 | factor */
    int c0t;    /* colour 0 of each 16 transparent */
} pool_key[POOL];
static int npool;

static u16 *soft_buf[4]; /* affine layers rendered in software */
static int nsoft;

static Gpu2dVram vram[2];

/* sprite vertices for the frame, written through the cache (the GE list itself is uncached memory,
 * slow to fill) and written back per layer */
#define VERTS (8 * 34 * 26 * 2 + 64)

typedef struct {
    s16 u, v;
    float x, y, z;
} SV;
static SV *verts;
void bg_ge_alloc(void) { atlas_mem = big_alloc(2 * ATLASES * ATLAS_BYTES), verts = big_alloc(VERTS * sizeof *verts); }
static int nverts_used;

static u32 c8888(u16 c, u32 a) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | a << 24;
}

static u16 bright(u16 c, int up, int ey) {
    int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    if (up) {
        r += ((31 - r) * ey) >> 4;
        g += ((31 - g) * ey) >> 4;
        b += ((31 - b) * ey) >> 4;
    } else {
        r -= (r * ey) >> 4;
        g -= (g * ey) >> 4;
        b -= (b * ey) >> 4;
    }
    return (u16)(r | (g << 5) | (b << 10));
}

/* a 256-colour CLUT from DS colours, brightness applied, cached for the frame (NULL when full) */
static const u32 *clut_from(const u16 *src, int c0t, int bmode) {
    for (int i = 0; i < npool; i++)
        if (pool_key[i].src == src && pool_key[i].bright == bmode && pool_key[i].c0t == c0t) return pool[i];
    if (npool == POOL) return 0;
    u32 *o = pool[npool];
    pool_key[npool].src = src, pool_key[npool].bright = bmode, pool_key[npool].c0t = c0t;
    npool++;
    for (int i = 0; i < 256; i++) {
        u16 c = src[i] & 0x7FFF;
        if (bmode) c = bright(c, (bmode >> 8) == 2, bmode & 31);
        o[i] = c8888(c, (c0t ? (i & 15) == 0 : i == 0) ? 0 : 255);
    }
    sceKernelDcacheWritebackRange(o, 1024);
    return o;
}

static void bg_up_trim(void);
void bg_ge_begin(void) {
    bg_up_trim();
    gpu2d_map_vram(&vram[0], &vram[1]);
    natlas[0] = natlas[1] = 0;
    npool = 0;
    nsoft = 0;
    nverts_used = 0;
    for (int e = 0; e < 2; e++) {
        const u16 *pal = (const u16 *)(g_pal + (e ? 0x400 : 0));
        for (int i = 0; i < 256; i++) {
            u32 c = c8888(pal[i], 255);
            clut4[e][i] = (i & 15) ? c : 0;
            clut8[e][i] = i ? c : 0;
        }
        sceKernelDcacheWritebackRange(clut4[e], 1024);
        sceKernelDcacheWritebackRange(clut8[e], 1024);
        obj_ge_begin(e, &vram[e]);
    }
}

static inline u8 *bgp(const Gpu2dVram *v, u32 a) { return v->bg[(a >> 14) & v->bg_mask] + (a & 0x3FFF); }

/* the tiles at a char base in GE layout; a tile is converted the first time a layer uses it in a
 * frame (atlas_tile), the atlas itself only once per frame and char base */
static int get_atlas(int sub, u32 cbase, int bpp8) {
    u32 key = cbase << 1 | (bpp8 ? 1 : 0);
    for (int i = 0; i < natlas[sub]; i++)
        if (atlas[sub][i].key == key) return i;
    if (natlas[sub] == ATLASES) return -1;
    int i = natlas[sub]++;
    Atlas *a = &atlas[sub][i];
    a->key = key;
    memset(a->done, 0, sizeof a->done);
    a->g0 = 16, a->g1 = -1;
    return i;
}

/* converts tile t into the atlas if this frame has not yet; returns whether it has no opaque texel */
static int atlas_tile(int sub, int ai, int t) {
    Atlas *a = &atlas[sub][ai];
    if (a->done[t]) return a->empty[t];
    a->done[t] = 1;
    u32 cbase = a->key >> 1;
    u8 *dst = atlas_mem[sub][ai];
    const Gpu2dVram *v = &vram[sub];
    u32 *o, any = 0;
    if (a->key & 1) {
        const u32 *s = (const u32 *)bgp(v, cbase + t * 64);
        o = (u32 *)(dst + (t >> 6) * 8 * 512 + (t & 63) * 8);
        for (int r = 0; r < 8; r++, s += 2, o += 128) {
            o[0] = s[0], o[1] = s[1];
            any |= s[0] | s[1];
        }
    } else {
        const u32 *s = (const u32 *)bgp(v, cbase + t * 32);
        o = (u32 *)(dst + (t >> 6) * 8 * 256 + (t & 63) * 4);
        for (int r = 0; r < 8; r++, s++, o += 64) {
            o[0] = s[0];
            any |= s[0];
        }
    }
    a->empty[t] = !any;
    int g = t >> 6; /* the 8 atlas rows this tile wrote, for the write-back */
    if (g < a->g0) a->g0 = g;
    if (g > a->g1) a->g1 = g;
    return !any;
}

/* the atlas rows converted since the last call, out of the data cache for the GE */
static void atlas_flush(int sub, int ai) {
    Atlas *a = &atlas[sub][ai];
    if (a->g1 < a->g0) return;
    u32 row = (a->key & 1) ? 512 : 256;
    sceKernelDcacheWritebackRange(atlas_mem[sub][ai] + a->g0 * 8 * row, (u32)(a->g1 - a->g0 + 1) * 8 * row);
    a->g0 = 16, a->g1 = -1;
}

/* BLDCNT effect on layer `l` (0-3 BG, 4 OBJ, 5 backdrop) as a first target: blending or brightness */
static int bld_mode(u32 io, int l) {
    u16 bldcnt = IO16(io + 0x50);
    if (!((bldcnt >> l) & 1)) return 0;
    return (bldcnt >> 6) & 3;
}

static int bld_bright(u32 io, int l) {
    int m = bld_mode(io, l);
    if (m < 2) return 0;
    int y = IO16(io + 0x54) & 31;
    if (y > 16) y = 16;
    return y ? (m << 8 | y) : 0;
}

/* alpha blending of a first-target layer with what is under it (as if it were a second target) */
static int blend_on(u32 io, int l) {
    if (bld_mode(io, l) != 1) return 0;
    u16 bldalpha = IO16(io + 0x52);
    int eva = bldalpha & 31, evb = (bldalpha >> 8) & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    u32 fa = (u32)(eva * 255 / 16), fb = (u32)(evb * 255 / 16);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, fa | fa << 8 | fa << 16, fb | fb << 8 | fb << 16);
    return 1;
}

/* --- A text layer drawn 1.2x or larger (the title's logo, the name keyboard, the fly-over's course
 * name) as a smooth 2x copy: its non-empty tiles' box composed in software (palette, flips, brightness)
 * into 5551, EPX on the colours (the DS's own 15-bit colours are kept exactly), drawn linear. Per layer
 * one copy, rebuilt only where its tiles changed (8x8 blocks, a 1-texel border for EPX's neighbours);
 * freed the first frame the layer is not drawn scaled. ---------------------------------------------- */
typedef struct {
    u16 ent;
    s16 x, y;
} BgEnt;
typedef struct {
    int x0, y0, w, h, tw; /* the box in DS pixels; tw: the 2x copy's row width (a multiple of 8) */
    u16 *src, *dst;       /* 1x composition and its 2x copy */
    u32 hash;             /* of what it was composed from (map entries, tiles, palette, brightness) */
    int streak;           /* frames in a row it had to be composed again */
    u32 used;             /* bg_ge frame last drawn */
} BgUp;
static BgUp bg_up[2][4];
static u32 bg_up_off[2][4]; /* a layer that changes every frame (animated, scrolling): left on the tiles until then */
u32 g_bg_up_bytes; /* held by the copies (logged with the other race UI pieces) */

static void bg_up_free(BgUp *u);
/* the 2x copies of layers not drawn scaled for two frames are given back (bg_ge_begin) */
static void bg_up_trim(void) {
    for (int e = 0; e < 2; e++)
        for (int n = 0; n < 4; n++)
            if (bg_up[e][n].src && g_frame - bg_up[e][n].used > 2) bg_up_free(&bg_up[e][n]);
}

static void bg_up_free(BgUp *u) {
    if (u->src) g_bg_up_bytes -= (u32)(u->w * u->h * 2 + u->tw * u->h * 2 * 2);
    free(u->src), free(u->dst);
    memset(u, 0, sizeof *u);
}

/* EPX of the 1x composition's rows/cols [bx0, bx1) x [by0, by1) into the 2x copy */
static void bg_up_epx(BgUp *u, int bx0, int by0, int bx1, int by1) {
    int w = u->w, h = u->h, dw = u->tw;
    const u16 *s = u->src;
    for (int y = by0; y < by1; y++)
        for (int x = bx0; x < bx1; x++) {
            u16 p = s[y * w + x];
            u16 a = y ? s[(y - 1) * w + x] : p, d = y + 1 < h ? s[(y + 1) * w + x] : p;
            u16 c = x ? s[y * w + x - 1] : p, b = x + 1 < w ? s[y * w + x + 1] : p;
            u16 e0 = p, e1 = p, e2 = p, e3 = p;
            if (c == a && c != d && a != b) e0 = a;
            if (a == b && a != c && b != d) e1 = b;
            if (d == c && d != b && c != a) e2 = c;
            if (b == d && b != a && d != c) e3 = d;
            u16 *o = u->dst + (y * 2) * dw + x * 2;
            o[0] = e0, o[1] = e1, o[dw] = e2, o[dw + 1] = e3;
        }
}

static int draw_text_up(int sub, int n, const Place *pl, const BgEnt *ents, int ne, int bpp8, const u16 *ext, u32 cbase) {
    const Gpu2dVram *v = &vram[sub];
    u32 io = sub ? 0x1000 : 0;
    int x0 = 9999, y0 = 9999, x1 = -9999, y1 = -9999;
    for (int i = 0; i < ne; i++) {
        if (ents[i].x < x0) x0 = ents[i].x;
        if (ents[i].y < y0) y0 = ents[i].y;
        if (ents[i].x + 8 > x1) x1 = ents[i].x + 8;
        if (ents[i].y + 8 > y1) y1 = ents[i].y + 8;
    }
    int w = x1 - x0, h = y1 - y0, tw = (w * 2 + 7) & ~7;
    /* the size it may hold: in a race (its heap is tight: the course name's banner) 64 KB, else 256 KB */
    u32 cap = (ui_scene() == 2 ? 64u : 256u) << 10;
    if (w <= 0 || h <= 0 || tw > 512 || h * 2 > 512 || (u32)tw * h * 2 * 2 > cap) return 0;
    if (g_frame < bg_up_off[sub][n]) return 0;
    BgUp *u = &bg_up[sub][n];
    u64 t0 = sceKernelGetSystemTimeWide();
    int fresh = !u->src || u->x0 != x0 || u->y0 != y0 || u->w != w || u->h != h;
    if (fresh) {
        bg_up_free(u);
        u->src = malloc((size_t)w * h * 2), u->dst = memalign(64, (size_t)tw * h * 2 * 2);
        if (!u->src || !u->dst) {
            bg_up_free(u);
            return 0;
        }
        u->x0 = x0, u->y0 = y0, u->w = w, u->h = h, u->tw = tw;
        memset(u->src, 0, (size_t)w * h * 2);
        memset(u->dst, 0, (size_t)tw * h * 2 * 2);
        g_bg_up_bytes += (u32)(w * h * 2 + tw * h * 2 * 2);
    }
    u->used = g_frame;
    /* nothing changed since (the usual frame): the copy as it is, no composing */
    int bmode0 = bld_bright(io, n);
    const u16 *pal0 = (const u16 *)(g_pal + (sub ? 0x400 : 0));
    u32 hh = 2166136261u ^ (u32)bmode0 ^ (u32)ne << 20;
    for (int i = 0; i < ne; i++) {
        hh = (hh ^ ((u32)ents[i].ent | (u32)(u16)ents[i].x << 16)) * 16777619u;
        hh = (hh ^ (u32)(u16)ents[i].y) * 16777619u;
        const u32 *td = (const u32 *)bgp(v, cbase + (u32)(ents[i].ent & 0x3FF) * (bpp8 ? 64 : 32));
        for (int q = 0; q < (bpp8 ? 16 : 8); q++) hh = (hh ^ td[q]) * 16777619u;
    }
    const u32 *pw = (const u32 *)(ext ? ext : pal0);
    for (int q = 0; q < (ext ? 2048 : 128); q++) hh = (hh ^ pw[q]) * 16777619u;
    if (!fresh && hh == u->hash) {
        u->streak = 0;
        goto draw;
    }
    if (!fresh && ++u->streak >= 3) { /* changing every frame: not worth a copy (it would cost every frame) */
        bg_up_off[sub][n] = g_frame + 300;
        bg_up_free(u);
        return 0;
    }
    u->hash = hh;
    /* compose; a block whose texels changed is marked (with its neighbours, for EPX's border) */
    int bmode = bld_bright(io, n);
    const u16 *pal = (const u16 *)(g_pal + (sub ? 0x400 : 0));
    static u8 dirty[32 * 32];
    int bxn = (w + 7) / 8, byn = (h + 7) / 8, any = fresh;
    memset(dirty, fresh, sizeof dirty);
    if (fresh) any = 1;
    static u16 tile[64];
    static u8 covered[32 * 32];
    memset(covered, 0, sizeof covered);
    for (int i = 0; i < ne; i++) {
        u16 ent = ents[i].ent;
        int t = ent & 0x3FF, k = (!bpp8 || ext) ? ent >> 12 : 0;
        const u8 *td = bgp(v, cbase + (u32)t * (bpp8 ? 64 : 32));
        for (int ty = 0; ty < 8; ty++)
            for (int tx = 0; tx < 8; tx++) {
                int sx = (ent & 0x400) ? 7 - tx : tx, sy = (ent & 0x800) ? 7 - ty : ty;
                int idx = bpp8 ? td[sy * 8 + sx] : (td[sy * 4 + sx / 2] >> ((sx & 1) * 4)) & 15;
                u16 c = 0;
                if (idx) {
                    u16 col = bpp8 ? (ext ? ext[k * 256 + idx] : pal[idx]) : pal[k * 16 + idx];
                    col &= 0x7FFF;
                    if (bmode) col = bright(col, (bmode >> 8) == 2, bmode & 31);
                    c = col | 0x8000;
                }
                tile[ty * 8 + tx] = c;
            }
        int ox = ents[i].x - x0, oy = ents[i].y - y0, changed = 0;
        if (ox / 8 < 32 && oy / 8 < 32) covered[(oy / 8) * 32 + ox / 8] = 1;
        for (int ty = 0; ty < 8; ty++) {
            u16 *row = u->src + (oy + ty) * w + ox;
            if (memcmp(row, tile + ty * 8, 16)) memcpy(row, tile + ty * 8, 16), changed = 1;
        }
        if (changed && !fresh) {
            int bx = ox / 8, by = oy / 8;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++)
                    if (bx + dx >= 0 && bx + dx < bxn && by + dy >= 0 && by + dy < byn && bx + dx < 32 && by + dy < 32)
                        dirty[(by + dy) * 32 + bx + dx] = 1;
            any = 1;
        }
    }
    /* a block no tile covers now (a letter rubbed out) is cleared where it still held texels */
    for (int by = 0; !fresh && by < byn && by < 32; by++)
        for (int bx = 0; bx < bxn && bx < 32; bx++) {
            if (covered[by * 32 + bx]) continue;
            int held = 0;
            for (int ty = 0; ty < 8 && by * 8 + ty < h; ty++) {
                u16 *row = u->src + (by * 8 + ty) * w + bx * 8;
                int n8 = bx * 8 + 8 > w ? w - bx * 8 : 8;
                for (int tx = 0; tx < n8; tx++) held |= row[tx];
                memset(row, 0, (size_t)n8 * 2);
            }
            if (!held) continue;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++)
                    if (bx + dx >= 0 && bx + dx < bxn && by + dy >= 0 && by + dy < byn && bx + dx < 32 && by + dy < 32)
                        dirty[(by + dy) * 32 + bx + dx] = 1;
            any = 1;
        }
    if (any) {
        int nb = 0;
        if (fresh) bg_up_epx(u, 0, 0, w, h), nb = bxn * byn;
        else
            for (int by = 0; by < byn && by < 32; by++)
                for (int bx = 0; bx < bxn && bx < 32; bx++)
                    if (dirty[by * 32 + bx]) {
                        int ex = bx * 8 + 8 > w ? w : bx * 8 + 8, ey = by * 8 + 8 > h ? h : by * 8 + 8;
                        bg_up_epx(u, bx * 8, by * 8, ex, ey), nb++;
                    }
        sceKernelDcacheWritebackRange(u->dst, (u32)tw * h * 2 * 2);
        u32 us = (u32)(sceKernelGetSystemTimeWide() - t0);
        if (fresh || us > 2000)
            plat_log("bg up: %s layer %d %dx%d at %.2fx, %d blocks in %u us, %u KB held by the copies\n", sub ? "sub" : "main", n, w, h,
                     pl->sy, nb, us, g_bg_up_bytes >> 10);
    }
draw:;
    int blended = blend_on(io, n);
    sceGuTexMode(GU_PSM_5551, 0, 0, 0);
    { /* the GE takes the declared size as a power of two (rounded down): declare the next one up; the
       * stride and the texel UVs stay as they are */
        int pw = 1, ph = 1;
        while (pw < tw) pw <<= 1;
        while (ph < h * 2) ph <<= 1;
        sceGuTexImage(0, pw, ph, tw, u->dst);
    }
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    int strips = (w + 31) / 32;
    SV *vb = sceGuGetMemory((u32)strips * 2 * sizeof(SV));
    for (int i = 0; i < strips; i++) {
        int a = i * 32, b = a + 32 > w ? w : a + 32;
        vb[2 * i] = (SV){(s16)(a * 2), 0, pl->x + (x0 + a) * pl->sx, pl->y + y0 * pl->sy, 0};
        vb[2 * i + 1] = (SV){(s16)(b * 2), (s16)(h * 2), pl->x + (x0 + b) * pl->sx, pl->y + (y0 + h) * pl->sy, 0};
    }
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2 * strips, 0, vb);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    if (blended) sceGuDisable(GU_BLEND);
    return 1;
}

static void draw_text(int sub, int n, const Place *pl) {
    u32 io = sub ? 0x1000 : 0;
    const Gpu2dVram *v = &vram[sub];
    u16 cnt = IO16(io + 0x08 + 2 * n);
    u32 dispcnt = IO32(io);
    u32 hofs = IO16(io + 0x10 + 4 * n) & 0x1FF, vofs = IO16(io + 0x12 + 4 * n) & 0x1FF;
    u32 cbase = ((cnt >> 2) & 15) * 0x4000, sbase = ((cnt >> 8) & 31) * 0x800;
    if (!sub) {
        cbase += ((dispcnt >> 24) & 7) * 0x10000;
        sbase += ((dispcnt >> 27) & 7) * 0x10000;
    }
    cbase &= v->bg_mask << 14 | 0x3FFF;
    int bpp8 = cnt & 0x80, size = cnt >> 14;
    u32 wmask = (size & 1) ? 511 : 255, hmask = (size & 2) ? 511 : 255;
    const u16 *ext = 0;
    if (bpp8 && (dispcnt & (1u << 30))) ext = v->bg_ext[(n < 2 && (cnt & 0x2000)) ? n + 2 : n];
    int ai = get_atlas(sub, cbase, bpp8);
    if (ai < 0) return;
    /* visible map entries with something to draw, counted per palette bank */
    static BgEnt ents[34 * 26];
    int ne = 0, per[16] = {0};
    for (int row = 0; row < 26; row++) {
        int y = -(int)(vofs & 7) + row * 8;
        if (y >= 192) break;
        u32 yy = ((vofs & ~7u) + row * 8) & hmask;
        u32 row_base = sbase + ((yy & 256) ? (size == 3 ? 0x1000 : 0x800) : 0) + ((yy & 255) >> 3) * 64;
        for (int col = 0; col < 33; col++) {
            int x = -(int)(hofs & 7) + col * 8;
            if (x >= 256) break;
            u32 xx = ((hofs & ~7u) + col * 8) & wmask;
            u16 ent = *(u16 *)bgp(v, row_base + ((xx & 256) ? 0x800 : 0) + ((xx & 255) >> 3) * 2);
            if (atlas_tile(sub, ai, ent & 0x3FF)) continue;
            ents[ne].ent = ent, ents[ne].x = (s16)x, ents[ne].y = (s16)y;
            ne++;
            per[(!bpp8 || ext) ? ent >> 12 : 0]++;
        }
    }
    atlas_flush(sub, ai);
    GECHECK(for (int i = 0; i < ne; i++) gecheck_bgtile(sub, bpp8, ents[i].ent & 0x3FF, atlas_mem[sub][ai],
                                                         bgp(v, cbase + (u32)(ents[i].ent & 0x3FF) * (bpp8 ? 64 : 32))));
    if (!ne) return;
    if (pl->sx >= 1.2f && pl->sy >= 1.2f && draw_text_up(sub, n, pl, ents, ne, bpp8, ext, cbase)) return;
    int start[16], fill[16];
    for (int k = 0, acc = 0; k < 16; k++) start[k] = fill[k] = acc, acc += per[k];
    if (nverts_used + ne * 2 > VERTS) return;
    SV *vb = verts + nverts_used;
    nverts_used += (ne * 2 + 3) & ~3; /* next layer on a cache line */
    for (int i = 0; i < ne; i++) {
        u16 ent = ents[i].ent;
        int t = ent & 0x3FF, k = (!bpp8 || ext) ? ent >> 12 : 0;
        s16 u0 = (s16)((t & 63) * 8), v0 = (s16)((t >> 6) * 8), u1 = u0 + 8, v1 = v0 + 8;
        if (ent & 0x400) { s16 tmp = u0; u0 = u1; u1 = tmp; }
        if (ent & 0x800) { s16 tmp = v0; v0 = v1; v1 = tmp; }
        float x0 = pl->x + ents[i].x * pl->sx, y0 = pl->y + ents[i].y * pl->sy;
        SV *o = vb + 2 * fill[k]++;
        o[0] = (SV){u0, v0, x0, y0, 0};
        o[1] = (SV){u1, v1, x0 + 8 * pl->sx, y0 + 8 * pl->sy, 0};
    }
    sceKernelDcacheWritebackRange(vb, ne * 2 * sizeof(SV));
    int bmode = bld_bright(io, n);
    int blended = blend_on(io, n);
    sceGuTexMode(bpp8 ? GU_PSM_T8 : GU_PSM_T4, 0, 0, 0);
    sceGuTexImage(0, 512, 128, 512, atlas_mem[sub][ai]);
    const u16 *pal = (const u16 *)(g_pal + (sub ? 0x400 : 0));
    if (!bpp8) {
        const u32 *cl = bmode ? clut_from(pal, 1, bmode) : clut4[sub];
        if (!cl) cl = clut4[sub];
        sceGuClutLoad(32, cl);
    } else if (!ext) {
        const u32 *cl = bmode ? clut_from(pal, 0, bmode) : clut8[sub];
        if (!cl) cl = clut8[sub];
        sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
        sceGuClutLoad(32, cl);
    }
    for (int k = 0; k < 16; k++) {
        if (!per[k]) continue;
        if (!bpp8) {
            sceGuClutMode(GU_PSM_8888, 0, 0x0F, k); /* the bank: CLUT entries k*16.. */
        } else if (ext) {
            const u32 *cl = clut_from(ext + k * 256, 0, bmode);
            if (!cl) continue;
            sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
            sceGuClutLoad(32, cl);
        }
        sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2 * per[k], 0,
                       vb + 2 * start[k]);
    }
    if (blended) sceGuDisable(GU_BLEND);
}

/* an affine layer: the software 2D engine renders it, the GE draws it as a texture */
static void draw_soft(int sub, int n, const Place *pl) {
    if (nsoft == 4) return;
    if (!soft_buf[nsoft]) soft_buf[nsoft] = memalign(64, 256 * 192 * 2);
    u16 *buf = soft_buf[nsoft++];
    if (!buf) return;
    gpu2d_layer_soft(sub, n, buf);
    sceKernelDcacheWritebackRange(buf, 256 * 192 * 2);
    u32 io = sub ? 0x1000 : 0;
    int blended = blend_on(io, n);
    sceGuTexMode(GU_PSM_5551, 0, 0, 0);
    sceGuTexImage(0, 256, 256, 256, buf);
    SV *v = sceGuGetMemory(2 * sizeof(SV));
    v[0] = (SV){0, 0, pl->x, pl->y, 0};
    v[1] = (SV){256, 192, pl->x + 256 * pl->sx, pl->y + 192 * pl->sy, 0};
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
    if (blended) sceGuDisable(GU_BLEND);
}

static void fill(const Place *p, u32 color) {
    typedef struct {
        u32 c;
        float x, y, z;
    } CV;
    sceGuDisable(GU_TEXTURE_2D);
    CV *b = sceGuGetMemory(2 * sizeof(CV));
    b[0] = (CV){color, p->x, p->y, 0};
    b[1] = (CV){color, p->x + 256 * p->sx, p->y + 192 * p->sy, 0};
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, b);
}

void bg_ge_draw(int sub, const Place *pl, void (*draw3d)(const Place *)) {
    u32 io = sub ? 0x1000 : 0;
    u32 dispcnt = IO32(io);
    int dmode = (dispcnt >> 16) & 3;
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_BLEND);
    if (dmode == 0) { /* display off: white */
        fill(pl, 0xFFFFFFFF);
        return;
    }
    if (dmode == 2 && !sub) { /* VRAM display: an LCDC bank as the picture */
        sceGuEnable(GU_TEXTURE_2D);
        sceGuTexMode(GU_PSM_5551, 0, 0, 0);
        sceGuTexImage(0, 256, 256, 256, g_vram + g_vram_bank_off[(dispcnt >> 18) & 3]);
        sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGB);
        sceGuTexFilter(GU_NEAREST, GU_NEAREST);
        SV *v = sceGuGetMemory(2 * sizeof(SV));
        v[0] = (SV){0, 0, pl->x, pl->y, 0};
        v[1] = (SV){256, 192, pl->x + 256 * pl->sx, pl->y + 192 * pl->sy, 0};
        sceGuDrawArray(GU_SPRITES, GU_TEXTURE_16BIT | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
        return;
    }
    /* backdrop */
    u16 bd = *(const u16 *)(g_pal + (sub ? 0x400 : 0)) & 0x7FFF;
    int bb = bld_bright(io, 5);
    if (bb) bd = bright(bd, (bb >> 8) == 2, bb & 31);
    fill(pl, c8888(bd, 255));
    /* layers back to front: priority 3 first, BG3 before BG0 within a priority, sprites last */
    sceGuEnable(GU_TEXTURE_2D);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    int is3d = !sub && (dispcnt & 8);
    for (int pr = 3; pr >= 0; pr--) {
        for (int n = 3; n >= 0; n--) {
            if (!(dispcnt & (0x100 << n)) || (IO16(io + 0x08 + 2 * n) & 3) != pr) continue;
            if (n == 0 && is3d) {
                if (draw3d) {
                    sceGuDisable(GU_ALPHA_TEST);
                    draw3d(pl);
                    sceGuDisable(GU_DEPTH_TEST);
                    sceGuDisable(GU_BLEND);
                    sceGuEnable(GU_TEXTURE_2D);
                    sceGuEnable(GU_ALPHA_TEST);
                    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
                    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
                    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
                    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
                }
                continue;
            }
            if (gpu2d_layer_type(sub, n) == 0) draw_text(sub, n, pl);
            else draw_soft(sub, n, pl);
        }
        if (dispcnt & 0x1000) {
            obj_ge_draw_prio(sub, pr, pl->x, pl->y, pl->sx, pl->sy);
            sceGuEnable(GU_TEXTURE_2D);
            sceGuEnable(GU_ALPHA_TEST);
            sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
            sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
        }
    }
    sceGuDisable(GU_ALPHA_TEST);
}
