/* DS 2D engines (main = top screen, sub = bottom), rendered in software into 256x192 RGB555.
 *
 * Covers what MKDS uses: text BGs (4/8 bpp, extended palettes), affine and extended-affine BGs
 * (256-colour and direct-colour bitmaps, 16-bit maps), OBJ (normal/affine, 4/8 bpp, bitmap, 1D/2D
 * mapping), the 3D layer on BG0, priorities, alpha blending, brightness and master brightness.
 * Windows and mosaic are not implemented yet.
 *
 * VRAM is read through 16 KB page tables built from the bank registers each frame. A line is
 * composed back to front: the layers are drawn in priority order straight into it, keeping the top
 * two layers of each pixel for blending.
 */
#include <string.h>
#include "rt.h"
#include "gpu2d.h"

/* aligned for the GE, which reads them as textures on the PSP */
u16 g_screen[2][192][256] __attribute__((aligned(64)));   /* 0 = top screen, 1 = bottom; bit 15 unused (host) / opaque (overlay) */
u16 g_screen_back[192][256] __attribute__((aligned(64))); /* overlay mode: the main engine's layers behind the 3D layer, backdrop included */
int g_2d_back_flat;          /* g_screen_back holds only the backdrop colour */
int g_2d_overlay;            /* PSP: main engine split around the 3D layer, which the GE draws */
int g_2d_obj_only;           /* PSP: the main engine shows just 3D and sprites; the GE draws the sprites */
int g_2d_ge;                 /* PSP: the GE draws the BG layers too (bg_ge.c); only the race test runs here */
extern u16 g_3d_line[192][256];  /* from the 3D renderer: RGB555, bit 15 = drawn */
extern u8 g_3d_alpha[192][256];   /* 0..31 */

static u8 zero_page[0x4000] __attribute__((aligned(16)));

typedef struct {
    u32 io;          /* register block offset in g_io: 0x000 main, 0x1000 sub */
    Gpu2dVram v;
    u16 *pal;        /* standard palettes: 256 BG + 256 OBJ */
    u16 *oam;
    int main;
} Engine;

static inline u8 *bgp(const Engine *e, u32 a) { return e->v.bg[(a >> 14) & e->v.bg_mask] + (a & 0x3FFF); }
static inline u8 *objp(const Engine *e, u32 a) { return e->v.obj[(a >> 14) & e->v.obj_mask] + (a & 0x3FFF); }

static void map(u8 **pages, u32 npages, u32 base, u8 *mem, u32 size) {
    for (u32 o = 0; o < size; o += 0x4000)
        if (((base + o) >> 14) < npages) pages[(base + o) >> 14] = mem + o;
}

/* the engines' views of VRAM from the banks' VRAMCNT; unmapped pages read as zero */
void gpu2d_map_vram(Gpu2dVram *m, Gpu2dVram *s) {
    for (int i = 0; i < 32; i++) m->bg[i] = s->bg[i] = zero_page;
    for (int i = 0; i < 16; i++) m->obj[i] = s->obj[i] = zero_page;
    for (int i = 0; i < 4; i++) m->bg_ext[i] = s->bg_ext[i] = (u16 *)zero_page;
    m->obj_ext = s->obj_ext = (u16 *)zero_page;
    m->bg_mask = 31, m->obj_mask = 15;
    s->bg_mask = 7, s->obj_mask = 7;
    for (int b = 0; b < 9; b++) {
        u8 cnt = g_io[0x240 + b + (b >= 7 ? 1 : 0)];
        if (!(cnt & 0x80)) continue;
        u32 mst = cnt & 7, ofs = (cnt >> 3) & 3;
        u8 *mem = g_vram + g_vram_bank_off[b];
        u32 size = g_vram_bank_size[b];
        if (b <= 3) {
            if (mst == 1) map(m->bg, 32, 0x20000 * ofs, mem, size);
            else if (mst == 2 && b <= 1) map(m->obj, 16, 0x20000 * (ofs & 1), mem, size);
            else if (mst == 4 && b == 2) map(s->bg, 8, 0, mem, size);
            else if (mst == 4 && b == 3) map(s->obj, 8, 0, mem, size);
        } else if (b == 4) {
            if (mst == 1) map(m->bg, 32, 0, mem, size);
            else if (mst == 2) map(m->obj, 16, 0, mem, size);
            else if (mst == 4)
                for (int k = 0; k < 4; k++) m->bg_ext[k] = (u16 *)(mem + 0x2000 * k);
        } else if (b <= 6) {
            u32 o = 0x4000 * (ofs & 1) + 0x10000 * (ofs >> 1);
            if (mst == 1) map(m->bg, 32, o, mem, size);
            else if (mst == 2) map(m->obj, 16, o, mem, size);
            else if (mst == 4) {
                m->bg_ext[(ofs & 1) * 2] = (u16 *)mem;
                m->bg_ext[(ofs & 1) * 2 + 1] = (u16 *)(mem + 0x2000);
            } else if (mst == 5)
                m->obj_ext = (u16 *)mem;
        } else if (b == 7) {
            if (mst == 1) map(s->bg, 8, 0, mem, size);
            else if (mst == 2)
                for (int k = 0; k < 4; k++) s->bg_ext[k] = (u16 *)(mem + 0x2000 * k);
        } else {
            if (mst == 1) map(s->bg, 8, 0x8000, mem, size);
            else if (mst == 2) map(s->obj, 8, 0, mem, size);
            else if (mst == 3) s->obj_ext = (u16 *)mem;
        }
    }
}

#define IO16E(e, a) IO16((e)->io + (a))
#define IO32E(e, a) IO32((e)->io + (a))

/* The line being composed. c1 is the top layer's colour: the output line itself unless blending
 * needs more (track2), then also the layer under it and both layer ids (0-3 BG, 4 OBJ, 5 backdrop).
 * obit is or-ed into every colour drawn: the overlay's "opaque" bit. */
static u16 *c1;
static u16 line_c1[256] __attribute__((aligned(4))), c2[256] __attribute__((aligned(4)));
static u8 l1[256], l2[256];
static int track2;
static u16 obit;

/* drawing functions copy track2 and c1 into locals first (LINE_LOCALS), so they stay in registers */
#define LINE_LOCALS const int t2_ = track2; u16 *const c1_ = c1; const u16 ob_ = obit
#define PUT(x, col, layer)                                                                                             \
    do {                                                                                                               \
        int px_ = (x);                                                                                                 \
        if (t2_) {                                                                                                     \
            c2[px_] = c1_[px_];                                                                                        \
            l2[px_] = l1[px_];                                                                                         \
            l1[px_] = (u8)(layer);                                                                                     \
        }                                                                                                              \
        c1_[px_] = (col);                                                                                              \
    } while (0)

static void fill16(u16 *p, u16 v) {
    u32 w = v | (u32)v << 16, *q = (u32 *)p;
    for (int i = 0; i < 128; i++) q[i] = w;
}

/* the line's sprites, resolved among themselves first: colour (bit 15 = drawn), priority, mode 1 */
static u16 line_obj[256];
static u8 line_obj_prio[256];
static u8 line_obj_alpha[256];
static int line_obj_x0, line_obj_x1, line_obj_semi; /* columns drawn; a semi-transparent pixel is among them */

/* sprites that can show this frame, in OAM order */
static u8 vis_obj[128];
static int nvis_obj;

static void draw_text(const Engine *e, int n, int y) {
    LINE_LOCALS;
    u16 cnt = IO16E(e, 0x08 + 2 * n);
    u32 dispcnt = IO32E(e, 0);
    u32 hofs = IO16E(e, 0x10 + 4 * n) & 0x1FF, vofs = IO16E(e, 0x12 + 4 * n) & 0x1FF;
    u32 cbase = ((cnt >> 2) & 15) * 0x4000, sbase = ((cnt >> 8) & 31) * 0x800;
    if (e->main) {
        cbase += ((dispcnt >> 24) & 7) * 0x10000;
        sbase += ((dispcnt >> 27) & 7) * 0x10000;
    }
    int bpp8 = cnt & 0x80;
    int size = cnt >> 14;
    u32 wmask = (size & 1) ? 511 : 255, hmask = (size & 2) ? 511 : 255;
    const u16 *ext = 0;
    if (bpp8 && (dispcnt & (1u << 30))) ext = e->v.bg_ext[(n < 2 && (cnt & 0x2000)) ? n + 2 : n];
    u32 yy = (y + vofs) & hmask, ty = yy & 7;
    u32 row_base = sbase + ((yy & 256) ? (size == 3 ? 0x1000 : 0x800) : 0) + ((yy & 255) >> 3) * 64;
    u32 xx = (hofs & ~7u) & wmask;
    for (int x = -(int)(hofs & 7); x < 256; x += 8, xx = (xx + 8) & wmask) {
        u16 ent = *(u16 *)bgp(e, row_base + ((xx & 256) ? 0x800 : 0) + ((xx & 255) >> 3) * 2);
        u32 py = (ent & 0x800) ? 7 - ty : ty;
        int flip = (ent & 0x400) ? 7 : 0;
        int k0 = x < 0 ? -x : 0, k1 = x > 248 ? 256 - x : 8;
        if (bpp8) {
            const u8 *row = bgp(e, cbase + (ent & 0x3FF) * 64 + py * 8);
            if (!(((const u32 *)row)[0] | ((const u32 *)row)[1])) continue; /* transparent tile row */
            const u16 *pal = ext ? ext + (ent >> 12) * 256 : e->pal;
            for (int k = k0; k < k1; k++) {
                u32 c = row[k ^ flip];
                if (c) PUT(x + k, (pal[c] & 0x7FFF) | ob_, n);
            }
        } else {
            const u8 *row = bgp(e, cbase + (ent & 0x3FF) * 32 + py * 4);
            if (!*(const u32 *)row) continue; /* transparent tile row */
            const u16 *pal = e->pal + (ent >> 12) * 16;
            for (int k = k0; k < k1; k++) {
                u32 kk = k ^ flip, c = (row[kk >> 1] >> ((kk & 1) * 4)) & 15;
                if (c) PUT(x + k, (pal[c] & 0x7FFF) | ob_, n);
            }
        }
    }
}

static void draw_affine(const Engine *e, int n, int y, int ext) {
    LINE_LOCALS;
    u16 cnt = IO16E(e, 0x08 + 2 * n);
    u32 dispcnt = IO32E(e, 0);
    u32 r = 0x20 + 0x10 * (n - 2);
    s32 pa = (s16)IO16E(e, r), pc = (s16)IO16E(e, r + 4);
    s32 pb = (s16)IO16E(e, r + 2), pd = (s16)IO16E(e, r + 6);
    s32 x0 = ((s32)(IO32E(e, r + 8) << 4)) >> 4, y0 = ((s32)(IO32E(e, r + 12) << 4)) >> 4;
    s32 sx = x0 + pb * y, sy = y0 + pd * y;
    int size = cnt >> 14;
    int wrap = cnt & 0x2000;
    u32 cbase = ((cnt >> 2) & 15) * 0x4000, sbase = ((cnt >> 8) & 31) * 0x800;
    if (e->main) {
        cbase += ((dispcnt >> 24) & 7) * 0x10000;
        sbase += ((dispcnt >> 27) & 7) * 0x10000;
    }
    int bitmap = ext && (cnt & 0x80);
    u32 w, h;
    if (bitmap) {
        static const u32 bw[4] = {128, 256, 512, 512}, bh[4] = {128, 256, 256, 512};
        w = bw[size];
        h = bh[size];
        sbase = ((cnt >> 8) & 31) * 0x4000;
    } else {
        w = h = 128u << size;
    }
    int direct = bitmap && (cnt & 4);
    const u16 *extpal = (dispcnt & (1u << 30)) ? e->v.bg_ext[n] : 0;
    for (int x = 0; x < 256; x++, sx += pa, sy += pc) {
        s32 tx = sx >> 8, ty = sy >> 8;
        if (wrap) {
            tx &= w - 1;
            ty &= h - 1;
        } else if (tx < 0 || ty < 0 || (u32)tx >= w || (u32)ty >= h) {
            continue;
        }
        if (bitmap) {
            if (direct) {
                u16 c = *(u16 *)bgp(e, sbase + (ty * w + tx) * 2);
                if (c & 0x8000) PUT(x, (c & 0x7FFF) | ob_, n);
            } else {
                u8 c = *bgp(e, sbase + ty * w + tx);
                if (c) PUT(x, (e->pal[c] & 0x7FFF) | ob_, n);
            }
        } else if (ext) {
            u16 ent = *(u16 *)bgp(e, sbase + ((ty >> 3) * (w >> 3) + (tx >> 3)) * 2);
            u32 px = tx & 7, py = ty & 7;
            if (ent & 0x400) px = 7 - px;
            if (ent & 0x800) py = 7 - py;
            u8 c = *bgp(e, cbase + (ent & 0x3FF) * 64 + py * 8 + px);
            if (c) PUT(x, ((extpal ? extpal[(ent >> 12) * 256 + c] : e->pal[c]) & 0x7FFF) | ob_, n);
        } else {
            u8 tile = *bgp(e, sbase + (ty >> 3) * (w >> 3) + (tx >> 3));
            u8 c = *bgp(e, cbase + tile * 64 + (ty & 7) * 8 + (tx & 7));
            if (c) PUT(x, (e->pal[c] & 0x7FFF) | ob_, n);
        }
    }
}

static const u8 obj_w[4][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}, {8, 8, 8, 8}};
static const u8 obj_h[4][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}, {8, 8, 8, 8}};

static void find_objs(const Engine *e) {
    nvis_obj = 0;
    for (int i = 127; i >= 0; i--) {
        u16 a0 = e->oam[i * 4], a1 = e->oam[i * 4 + 1];
        if (!(a0 & 0x100) && (a0 & 0x200)) continue; /* hidden */
        if (((a0 >> 10) & 3) == 2) continue;          /* window OBJ: windows not implemented */
        if ((a0 >> 14) == 3) continue;                /* prohibited shape */
        (void)a1;
        vis_obj[nvis_obj++] = (u8)i;
    }
}

/* the line's sprites into line_obj; returns a mask of the priorities drawn (0: none, buffers stale) */
static int render_obj(const Engine *e, int y) {
    int prios = 0, init = 0;
    u32 dispcnt = IO32E(e, 0);
    int map1d = dispcnt & 0x10;
    u32 bound = map1d ? 32u << ((dispcnt >> 20) & 3) : 32;
    int extpal = dispcnt & (1u << 31);
    line_obj_x0 = 256, line_obj_x1 = 0, line_obj_semi = 0;
    for (int v = 0; v < nvis_obj; v++) {
        int i = vis_obj[v];
        u16 a0 = e->oam[i * 4], a1 = e->oam[i * 4 + 1], a2 = e->oam[i * 4 + 2];
        int affine = a0 & 0x100;
        int mode = (a0 >> 10) & 3;
        int shape = a0 >> 14, size = a1 >> 14;
        int w = obj_w[shape][size], h = obj_h[shape][size];
        int dbl = affine && (a0 & 0x200);
        int bw = dbl ? 2 * w : w, bh = dbl ? 2 * h : h;
        int oy = a0 & 0xFF;
        int ly = (y - oy) & 0xFF;
        if (ly >= bh) continue;
        if (!init) {
            memset(line_obj, 0, sizeof line_obj);
            memset(line_obj_prio, 4, sizeof line_obj_prio);
            memset(line_obj_alpha, 0, sizeof line_obj_alpha);
            init = 1;
        }
        int ox = a1 & 0x1FF;
        if (ox >= 256) ox -= 512;
        int prio = (a2 >> 10) & 3;
        int bpp8 = a0 & 0x2000;
        u32 tile = a2 & 0x3FF;
        int palno = a2 >> 12;
        s32 pa = 256, pb = 0, pc = 0, pd = 256;
        if (affine) {
            int g = (a1 >> 9) & 31;
            pa = (s16)e->oam[g * 16 + 3];
            pb = (s16)e->oam[g * 16 + 7];
            pc = (s16)e->oam[g * 16 + 11];
            pd = (s16)e->oam[g * 16 + 15];
        }
        for (int lx = 0; lx < bw; lx++) {
            int sx = ox + lx;
            if (sx < 0 || sx >= 256) continue;
            int tx, ty;
            if (affine) {
                s32 cx = lx - bw / 2, cy = ly - bh / 2;
                tx = ((pa * cx + pb * cy) >> 8) + w / 2;
                ty = ((pc * cx + pd * cy) >> 8) + h / 2;
                if (tx < 0 || ty < 0 || tx >= w || ty >= h) continue;
            } else {
                tx = (a1 & 0x1000) ? w - 1 - lx : lx;
                ty = (a1 & 0x2000) ? h - 1 - ly : ly;
            }
            u16 col;
            if (mode == 3) { /* bitmap OBJ */
                u32 addr;
                if (dispcnt & 0x40) addr = tile * (128u << ((dispcnt >> 22) & 1)) + (ty * w + tx) * 2; /* bitmap 1D: bit 6 */
                else { /* 2D: a bitmap 128 dots wide (DISPCNT bit 5: 256), tiles of 8x8 dots (GBATEK) */
                    u32 mx = (dispcnt & 0x20) ? 0x1F : 0xF;
                    addr = (tile & mx) * 0x10 + (tile & ~mx) * 0x80 + (u32)ty * ((dispcnt & 0x20) ? 512 : 256) + (u32)tx * 2;
                }
                u16 c = *(u16 *)objp(e, addr);
                if (!(c & 0x8000)) continue;
                col = c;
            } else {
                u32 t;
                if (map1d) t = tile * bound + ((ty >> 3) * (w >> 3) + (tx >> 3)) * (bpp8 ? 64 : 32);
                else t = (tile + (ty >> 3) * 32 + (tx >> 3) * (bpp8 ? 2 : 1)) * 32;
                u32 c;
                if (bpp8) {
                    c = *objp(e, t + (ty & 7) * 8 + (tx & 7));
                    if (!c) continue;
                    col = extpal ? e->v.obj_ext[palno * 256 + c] : e->pal[256 + c];
                } else {
                    u8 b = *objp(e, t + (ty & 7) * 4 + ((tx & 7) >> 1));
                    c = (tx & 1) ? b >> 4 : b & 15;
                    if (!c) continue;
                    col = e->pal[256 + palno * 16 + c];
                }
            }
            if (prio <= line_obj_prio[sx]) {
                line_obj[sx] = (col & 0x7FFF) | 0x8000;
                line_obj_prio[sx] = (u8)prio;
                line_obj_alpha[sx] = mode == 1;
                prios |= 1 << prio;
                if (sx < line_obj_x0) line_obj_x0 = sx;
                if (sx >= line_obj_x1) line_obj_x1 = sx + 1;
                line_obj_semi |= mode == 1;
            }
        }
    }
    return prios;
}

static u16 blend(u16 a, u16 b, int ea, int eb) {
    int r = ((a & 31) * ea + (b & 31) * eb) >> 4;
    int g = (((a >> 5) & 31) * ea + ((b >> 5) & 31) * eb) >> 4;
    int bl = (((a >> 10) & 31) * ea + ((b >> 10) & 31) * eb) >> 4;
    if (r > 31) r = 31;
    if (g > 31) g = 31;
    if (bl > 31) bl = 31;
    return (u16)(r | (g << 5) | (bl << 10));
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

/* overlay: the main engine's layers in front of the 3D layer go to g_screen[0] (bit 15 = opaque),
 * the ones behind it with the backdrop to g_screen_back (opaque); no blending */
static void render_engine(const Engine *e, int overlay) {
    u32 dispcnt = IO32E(e, 0);
    int dmode = (dispcnt >> 16) & 3;
    int scr = e->main ? 0 : 1;
    if (dmode == 0 || (dmode == 2 && e->main)) {
        /* display off (white), or VRAM display: an LCDC bank as a framebuffer */
        const u16 *fb = dmode == 2 ? (const u16 *)(g_vram + g_vram_bank_off[(dispcnt >> 18) & 3]) : 0;
        u16 *out = overlay ? &g_screen_back[0][0] : &g_screen[scr][0][0];
        u16 opaque = overlay ? 0x8000 : 0;
        for (int i = 0; i < 192 * 256; i++) out[i] = (fb ? fb[i] & 0x7FFF : 0x7FFF) | opaque;
        if (overlay) {
            memset(g_screen[0], 0, sizeof g_screen[0]);
            g_2d_back_flat = 0;
        }
        return;
    }
    int is3d = e->main && (dispcnt & 8);
    u16 bldcnt = IO16E(e, 0x50), bldalpha = IO16E(e, 0x52);
    int bldy = IO16E(e, 0x54) & 31;
    int eva = bldalpha & 31, evb = (bldalpha >> 8) & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (bldy > 16) bldy = 16;
    int bldmode = (bldcnt >> 6) & 3;
    /* BG layers back to front: priority 3 first, BG3 before BG0 within a priority */
    int order[4], order_prio[4], nl = 0, type[4];
    for (int pr = 3; pr >= 0; pr--)
        for (int n = 3; n >= 0; n--)
            if ((dispcnt & (0x100 << n)) && (IO16E(e, 0x08 + 2 * n) & 3) == pr) order[nl] = n, order_prio[nl++] = pr;
    for (int n = 0; n < 4; n++) type[n] = gpu2d_layer_type(!e->main, n); /* 0 text, 1 affine, 2 extended */
    int objon = dispcnt & 0x1000;
    if (objon) find_objs(e);
    u16 backdrop = e->pal[0] & 0x7FFF, bd_opaque = backdrop | 0x8000;
    int back_flat = 1;
    obit = overlay ? 0x8000 : 0;
    for (int y = 0; y < 192; y++) {
        int obj_prios = objon && nvis_obj ? render_obj(e, y) : 0;
        u16 *out = g_screen[scr][y];
        /* blending looks at the layer under the top one: alpha blending, semi-transparent sprites
         * and the 3D layer's alpha (brightness needs only the top layer's id) */
        track2 = !overlay && (bldmode != 0 || (((obj_prios && line_obj_semi) || is3d) && (bldcnt & 0x3F00)));
        if (track2) {
            c1 = line_c1;
            fill16(c1, backdrop);
            fill16(c2, backdrop);
            memset(l1, 5, sizeof l1);
            memset(l2, 5, sizeof l2);
        } else {
            c1 = out;
            fill16(c1, overlay ? 0 : backdrop);
        }
        LINE_LOCALS;
        int k = 0, split = 0;
        for (int pr = 3; pr >= 0; pr--) {
            for (; k < nl && order_prio[k] == pr; k++) {
                int n = order[k];
                if (n == 0 && is3d) {
                    if (overlay) {
                        /* everything so far is behind the 3D layer */
                        u16 *back = g_screen_back[y];
                        for (int x = 0; x < 256; x++) {
                            u16 v = c1[x];
                            if (v) back_flat = 0;
                            back[x] = v ? v : bd_opaque;
                        }
                        fill16(c1, 0);
                        split = 1;
                    } else {
                        for (int x = 0; x < 256; x++)
                            if (g_3d_line[y][x] & 0x8000) PUT(x, g_3d_line[y][x] & 0x7FFF, 0);
                    }
                    continue;
                }
                if (type[n] == 0) draw_text(e, n, y);
                else draw_affine(e, n, y, type[n] == 2);
            }
            if (obj_prios & (1 << pr))
                for (int x = line_obj_x0; x < line_obj_x1; x++)
                    if ((line_obj[x] & 0x8000) && line_obj_prio[x] == pr) PUT(x, (line_obj[x] & 0x7FFF) | ob_, 4);
        }
        if (overlay) {
            if (!split) /* no 3D layer: everything is in front, the backdrop alone behind */
                fill16(g_screen_back[y], bd_opaque);
            continue;
        }
        if (!track2) continue;
        for (int x = 0; x < 256; x++) {
            int a = l1[x], b = l2[x];
            u16 o = c1[x];
            int first = (bldcnt >> a) & 1, second = (bldcnt >> (8 + b)) & 1;
            if (a == 4 && line_obj_alpha[x] && second) o = blend(c1[x], c2[x], eva, evb);
            else if (a == 0 && is3d && second) {
                int al = g_3d_alpha[y][x];
                if (al < 31) o = blend(c1[x], c2[x], al + 1 > 16 ? 16 : (al + 1) / 2, 16 - ((al + 1) / 2));
            } else if (first) {
                if (bldmode == 1 && second) o = blend(c1[x], c2[x], eva, evb);
                else if (bldmode == 2) o = bright(c1[x], 1, bldy);
                else if (bldmode == 3) o = bright(c1[x], 0, bldy);
            }
            out[x] = o;
        }
    }
    if (overlay) g_2d_back_flat = back_flat;
}

static void master_brightness(const Engine *e, int scr) {
    u16 mb = IO16E(e, 0x6C);
    int mmode = mb >> 14, f = mb & 31;
    if (f > 16) f = 16;
    if (mmode == 1 || mmode == 2)
        for (int y = 0; y < 192; y++)
            for (int x = 0; x < 256; x++) g_screen[scr][y][x] = bright(g_screen[scr][y][x], mmode == 1, f);
}

/* Display capture: the main engine's picture (or the 3D layer alone) into a VRAM bank. MKDS uses
 * it for two-screen 3D: one screen shows the live render, the other last frame's capture. The
 * hardware writes only into a bank mapped to the LCDC: after the course intro the game leaves the
 * capture pointed at bank C, which then holds the race map's tiles as sub-engine BG. */
static void capture(void) {
    u32 cnt = IO32(0x064);
    if (!(cnt & 0x80000000u)) return;
    IO32(0x064) = cnt & ~0x80000000u;
    int bank = (cnt >> 16) & 3;
    if ((g_io[0x240 + bank] & 0x87) != 0x80) return;
    static const int cw[4] = {128, 256, 256, 256}, ch[4] = {128, 64, 128, 192};
    int size = (cnt >> 20) & 3, w = cw[size], h = ch[size];
    u32 ofs = ((cnt >> 18) & 3) * 0x8000;
    u16 *dst = (u16 *)(g_vram + g_vram_bank_off[bank]);
    int src3d = (cnt >> 24) & 1;
    int srcsel = (cnt >> 29) & 3;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            u16 c;
            if (src3d) c = (g_3d_line[y][x] & 0x8000) ? g_3d_line[y][x] : 0;
            else c = g_screen[0][y][x] | 0x8000;
            if (srcsel != 0) c = c; /* source B (VRAM / main memory FIFO) and blending: not needed yet */
            dst[((ofs >> 1) + y * w + x) & 0xFFFF] = c;
        }
}

static void engines(Engine *m, Engine *s) {
    memset(m, 0, sizeof *m);
    memset(s, 0, sizeof *s);
    m->io = 0x000, m->pal = (u16 *)g_pal, m->oam = (u16 *)g_oam, m->main = 1;
    s->io = 0x1000, s->pal = (u16 *)(g_pal + 0x400), s->oam = (u16 *)(g_oam + 0x400), s->main = 0;
    gpu2d_map_vram(&m->v, &s->v);
}

int gpu2d_layer_type(int sub, int n) {
    u32 dispcnt = IO32(sub ? 0x1000 : 0);
    int bgmode = dispcnt & 7, t;
    if (n < 2) t = 0;
    else if (n == 2) t = (bgmode == 0 || bgmode == 1 || bgmode == 3) ? 0 : (bgmode == 2 || bgmode == 4) ? 1 : 2;
    else t = bgmode == 0 ? 0 : (bgmode <= 2) ? 1 : 2;
    if (bgmode == 6 && n == 2) t = 2;
    return t;
}

/* one BG layer alone into dst (256x192, bit 15 = opaque): the PSP's fallback for affine layers */
void gpu2d_layer_soft(int sub, int n, u16 *dst) {
    Engine m, s;
    engines(&m, &s);
    const Engine *e = sub ? &s : &m;
    int t = gpu2d_layer_type(sub, n);
    track2 = 0;
    obit = 0x8000;
    for (int y = 0; y < 192; y++) {
        c1 = dst + y * 256;
        fill16(c1, 0);
        if (t == 0) draw_text(e, n, y);
        else draw_affine(e, n, y, t == 2);
    }
}

void gpu2d_render(void) {
    if (g_2d_overlay == 2) return;
    Engine m, s;
    if (g_2d_overlay) {
        /* PSP: the race shows the main engine's 3D and sprites only (the GE draws both); menus show
         * both screens, the main engine split around the 3D layer */
        u32 dc = IO32(0);
        g_2d_obj_only = (dc & 8) && !(dc & 0xE00); /* BG0 is the 3D layer, BG1-3 off */
        if (g_2d_obj_only || g_2d_ge) return;
        engines(&m, &s);
        render_engine(&m, 1);
        render_engine(&s, 0);
        master_brightness(&s, 1);
        return;
    }
    engines(&m, &s);
    /* POWCNT1 bit 15 swaps the screens: when clear, the main engine drives the bottom screen */
    /* the sub engine scans out last frame's capture while this frame's main picture is captured */
    render_engine(&m, 0);
    render_engine(&s, 0);
    capture();
    master_brightness(&m, 0);
    master_brightness(&s, 1);
    if (!(IO16(0x304) & 0x8000)) {
        static u16 tmp[192][256];
        memcpy(tmp, g_screen[0], sizeof tmp);
        memcpy(g_screen[0], g_screen[1], sizeof tmp);
        memcpy(g_screen[1], tmp, sizeof tmp);
    }
}
