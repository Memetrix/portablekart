/* GX polygon lists on the PSP GE.
 *
 * Vertices come in clip space from gx.c, already clipped to the view volume on the CPU. The GE gets
 * (x, y, w) and a projection that rebuilds the clip position, with depth an affine function of w,
 * so the GE does the perspective divide and perspective-correct texturing, and depth is what the DS
 * W-buffer would compare. DS textures are converted once into GE formats (paletted ones stay
 * paletted) and cached until the game remaps a texture or palette bank. */
#include <pspgu.h>
#include <pspgum.h>
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "gx.h"
#include "r3d_ge.h"
#include "assets.h"
#include "gecheck.h"

typedef struct {
    float u, v;
    u32 color;
    float x, y, z;
} GeV;

#define VTYPE (GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_3D)

/* the software compositor's view of the 3D layer: empty here, the GE draws it under the overlay */
u16 g_3d_line[192][256];
u8 g_3d_alpha[192][256];

/* --- texture cache ------------------------------------------------------------------------------ */

typedef struct TexEntry {
    u32 param, pltt, gen;
    int w, h;              /* GE size (after mirror bake) */
    int uw, uh;            /* the size texcoords are scaled to: the DS texture's (after mirror bake), also
                            * for a replacement of another size */
    const void *tag;       /* the native walk's material (an NrMat) it was looked up for, or NULL */
    int bw;                /* row stride in texels: at least 16 bytes, as the GE fetches */
    int psm;               /* GU_PSM_* */
    int swz;               /* stored swizzled (16-byte x 8-row blocks: the GE's texture cache reads them whole) */
    int vram;              /* data lives in VRAM (vram_place), not on the heap */
    void *data;
    u32 *clut;             /* 8888 CLUT, NULL for direct formats */
    int clut_n;
    int nmip;              /* smaller copies after the texture itself (tex_palettize), 0: none */
    int smooth;            /* a smooth 2x copy (the race's 3D lettering): drawn with the linear filter */
    u32 used;              /* frame last used */
    u32 bytes;
    struct TexEntry *next;
} TexEntry;

#define TEX_BUCKETS 512
static TexEntry *tex_hash[TEX_BUCKETS];
static u32 tex_gen = 1;          /* bumped when texture/palette VRAM is remapped */
static u32 frame_no;
static u32 tex_bytes;
static u32 tex_swept = 1;           /* the generation whose stale entries are all freed */
static u32 tex_live_n, tex_live_us; /* conversions on live menu frames this frame (logged at its end) */
static u32 tex_freed_n, tex_freed_heap; /* stale entries freed (for the per-second line) */

void r3d_ge_vram_changed(void) { tex_gen++; }
u32 r3d_ge_tex_generation(void) { return tex_gen; }

/* Texture storage (the GE reads textures from RAM; the first hardware runs showed it taking ~28 ms a
 * frame): 4x4-compressed and direct-colour textures as 5551, exact for the DS's 15-bit colours and
 * 1-bit alpha, half the bytes of 8888; every texture swizzled. mkds_tex_32 / mkds_tex_noswz undo. */
int g_tex_32, g_tex_noswz;
int g_tex_nopal, g_tex_nomip, g_tex_lod; /* A/B (mkds_tex_nopal, mkds_tex_nomip): 4x4 textures left as 5551; no smaller copies; mkds_tex_lod: that copy only */

static void swizzle(u8 *out, const u8 *in, u32 wbytes, u32 h) {
    u32 *dst = (u32 *)out;
    for (u32 by = 0; by < h / 8; by++)
        for (u32 bx = 0; bx < wbytes / 16; bx++) {
            const u8 *src = in + by * 8 * wbytes + bx * 16;
            for (int j = 0; j < 8; j++, src += wbytes) {
                const u32 *s = (const u32 *)src;
                *dst++ = s[0], *dst++ = s[1], *dst++ = s[2], *dst++ = s[3];
            }
        }
}

/* Converted textures go to VRAM, which the GE reads far faster than RAM: what is left after the three
 * frame buffers and the depth buffer (0x110000-0x200000, 960 KB; a race uses ~850 KB-1 MB of textures).
 * A bump allocator, started over when the game remaps texture VRAM (tex_gen); a texture that does
 * not fit stays in RAM. mkds_tex_ram keeps them all in RAM (A/B). */
#define VRAM_TEX_START 0x110000u /* after the three frame buffers and the depth buffer (psp/main.c) */
#define VRAM_TEX_END 0x200000u
int g_tex_ram;
static u32 vram_top = VRAM_TEX_START, vram_gen;
u32 g_r3d_vram_peak, g_r3d_vram_spill; /* texture bytes placed in VRAM at most, and bytes that did not fit since the last report */

static void tex_to_vram(TexEntry *e, u32 bytes) {
    GECHECK(gecheck_tex(e->param, e->pltt, e->psm, e->w, e->h, e->bw, e->data, e->clut, e->swz));
    if (g_tex_ram) return;
    if (vram_gen != tex_gen) vram_gen = tex_gen, vram_top = VRAM_TEX_START;
    u32 a = (vram_top + 63) & ~63u;
    if (a + bytes > VRAM_TEX_END) {
        g_r3d_vram_spill += bytes;
        return;
    }
    vram_top = a + bytes;
    if (vram_top - VRAM_TEX_START > g_r3d_vram_peak) g_r3d_vram_peak = vram_top - VRAM_TEX_START;
    memcpy((void *)(0x44000000u + a), e->data, bytes); /* uncached: straight to VRAM */
    free(e->data);
    e->data = (void *)(0x04000000u + a);
    e->vram = 1;
}

/* swizzle e->data in place through a scratch copy (sizes are powers of two: whole blocks) */
static void tex_swizzle(TexEntry *e, int bpp) {
    u32 wbytes = (u32)e->bw * bpp / 8, n = wbytes * (u32)e->h;
    if (g_tex_noswz || (wbytes & 15) || (e->h & 7)) return;
    static u8 *scratch;
    static u32 scratch_n;
    if (n > scratch_n) {
        free(scratch);
        scratch = memalign(64, n);
        scratch_n = scratch ? n : 0;
        if (!scratch) return;
    }
    memcpy(scratch, e->data, n);
    swizzle(e->data, scratch, wbytes, (u32)e->h);
    e->swz = 1;
}

static u32 c555_to_8888(u16 c, u32 a) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | a << 24;
}

/* what an entry holds on the heap: its RAM copy (not one in VRAM), its CLUT and itself */
static u32 tex_heap_bytes(const TexEntry *e) { return (e->vram ? 0 : e->bytes) + (e->clut ? 1024u : 0) + (u32)sizeof *e; }

static void tex_free(TexEntry *e) {
    tex_bytes -= e->bytes;
    if (!e->vram) free(e->data);
    free(e->clut);
    free(e);
}

/* texel index or colour of the DS texture at (s, t), for the generic converters */
static u16 fetch_pal(u32 pal, int i) {
    u16 *p = gx_pal_slot(pal + i * 2);
    return p ? *p : 0;
}

#ifndef TEX_SLOW_US
#define TEX_SLOW_US 20000 /* conversions slower than this are logged */
#endif
static u32 tex_converted; /* textures converted since the start */
static u32 conv_n, conv_frame;     /* conversions since the last report; the frame of conv_cur */
static u64 conv_us, conv_cur, conv_worst; /* their time, this frame's, the worst frame's */

static inline void put_texel(void *d, int bw, int t32, int x, int y, u32 c) {
    if (t32) ((u32 *)d)[y * bw + x] = c;
    else ((u16 *)d)[y * bw + x] = (u16)(((c >> 3) & 31) | ((c >> 11) & 31) << 5 | ((c >> 19) & 31) << 10 | (c >> 31) << 15);
}

/* the four colours of a 4x4-compressed block: its palette base and mode from the index word (texture
 * slot 1, half the block's offset in slot 0 or 2), colours 2 and 3 given, blended or transparent */
static void block_colours(u32 pal, u16 info, u32 col[4]) {
    u32 pb = pal + (info & 0x3FFF) * 4;
    int mode = info >> 14;
    u16 c0 = fetch_pal(pb, 0), c1 = fetch_pal(pb, 1);
    int r0 = c0 & 31, g0 = (c0 >> 5) & 31, b0 = (c0 >> 10) & 31;
    int r1 = c1 & 31, g1 = (c1 >> 5) & 31, b1 = (c1 >> 10) & 31;
    col[0] = c555_to_8888(c0, 255);
    col[1] = c555_to_8888(c1, 255);
    if (mode == 1) col[2] = c555_to_8888((u16)((r0 + r1) / 2 | ((g0 + g1) / 2) << 5 | ((b0 + b1) / 2) << 10), 255);
    else if (mode == 3) col[2] = c555_to_8888((u16)((r0 * 5 + r1 * 3) / 8 | ((g0 * 5 + g1 * 3) / 8) << 5 | ((b0 * 5 + b1 * 3) / 8) << 10), 255);
    else col[2] = c555_to_8888(fetch_pal(pb, 2), 255);
    if (mode == 2) col[3] = c555_to_8888(fetch_pal(pb, 3), 255);
    else if (mode == 3) col[3] = c555_to_8888((u16)((r0 * 3 + r1 * 5) / 8 | ((g0 * 3 + g1 * 5) / 8) << 5 | ((b0 * 3 + b1 * 5) / 8) << 10), 255);
    else col[3] = c555_to_8888(0, 0);
}

/* The DS texture (w x h texels) into the top left of d: 4x4-compressed a block at a time (its colours
 * once, not per texel), direct colour a row at a time */
static void tex_direct(u32 *d, int bw, int t32, int fmt, u32 addr, int w, int h, u32 pal) {
    if (fmt == 5) {
        for (int by = 0; by < h; by += 4)
            for (int bx = 0; bx < w; bx += 4) {
                u32 baddr = addr + (u32)((by >> 2) * (w >> 2) + (bx >> 2)) * 4;
                const u8 *s = gx_tex_slot(baddr);
                const u8 *pi = gx_tex_slot(0x20000 + (baddr & 0x1FFFF) / 2 + (baddr >= 0x40000 ? 0x10000 : 0));
                u32 col[4] = {0, 0, 0, 0};
                if (s && pi) block_colours(pal, (u16)(pi[0] | pi[1] << 8), col);
                for (int j = 0; j < 4; j++) {
                    int bits = s && pi ? s[j] : 0;
                    for (int i = 0; i < 4; i++) put_texel(d, bw, t32, bx + i, by + j, s && pi ? col[(bits >> (i * 2)) & 3] : 0);
                }
            }
        return;
    }
    for (int y = 0; y < h; y++) {
        u32 ra = addr + (u32)(y * w) * 2;
        const u8 *row = (ra >> 17) == ((ra + (u32)w * 2 - 1) >> 17) ? gx_tex_slot(ra) : 0;
        for (int x = 0; x < w; x++) {
            const u8 *s = row ? row + x * 2 : gx_tex_slot(ra + (u32)x * 2);
            u16 v = s ? (u16)(s[0] | s[1] << 8) : 0;
            put_texel(d, bw, t32, x, y, c555_to_8888(v, (v & 0x8000) ? 255 : 0));
        }
    }
}

/* mirrored repeat: the right half (x >= w) and the bottom half (y >= h) as the top left reflected */
static void tex_mirror(u32 *d, int bw, int bpp, int w, int h, int gw, int gh) {
    u8 *p = (u8 *)d;
    for (int y = 0; y < h; y++)
        for (int x = w; x < gw; x++) memcpy(p + (y * bw + x) * bpp, p + (y * bw + 2 * w - 1 - x) * bpp, bpp);
    for (int y = h; y < gh; y++) memcpy(p + y * bw * bpp, p + (2 * h - 1 - y) * bw * bpp, (size_t)gw * bpp);
}

/* A 4x4-compressed texture just converted to 5551 (still plain, on the heap) as T4 or T8 when it has at most
 * 16 or 256 colours: the same colours in a quarter or half of the bytes, for the GE's 8 KB texture cache.
 * COLOR CIRCUIT's road (CTGP Nitro, 256 x 256, two colours) missed it ~50-100 thousand times a frame and took the
 * GE to 17-24 ms. Large opaque ones of at most 8 colours (that road, repeated or clamped) also get smaller copies, averaged,
 * drawn where the texture shrinks (tex_bind). Small textures fit the cache as they are. */
static u32 palettized_n, mipped_n;
static void tex_palettize(TexEntry *e) {
    int w = e->w, h = e->h, n = 0, opaque = 1;
    if (g_tex_nopal || e->psm != GU_PSM_5551 || e->bw != w || w * h < 64 * 64) return;
    const u16 *src = e->data;
    static u16 key[1024], idx[1024]; /* colour -> index, open addressing; idx is index + 1 */
    u16 pal[256];
    memset(idx, 0, sizeof idx);
    u8 *out = memalign(64, (size_t)w * h);
    if (!out) return;
    u32 last = ~0u, li = 0;
    for (int i = 0; i < w * h; i++) {
        u32 c = src[i];
        if (c != last) {
            u32 k = (c * 40503u >> 6) & 1023;
            while (idx[k] && key[k] != c) k = (k + 1) & 1023;
            if (!idx[k]) {
                if (n == 256) { /* too many colours: stays 5551 */
                    free(out);
                    return;
                }
                key[k] = (u16)c, pal[n] = (u16)c, idx[k] = (u16)++n;
                if (!(c & 0x8000)) opaque = 0;
            }
            last = c, li = idx[k] - 1u;
        }
        out[i] = (u8)li;
    }
    int t4 = n <= 16, nmip = 0;
    if (n <= 8 && opaque && w * h >= 256 * 256 && !g_tex_nomip && !g_tex_noswz && !g_tex_ram)
        while (nmip < 4 && (w >> (nmip + 1)) >= 32 && (h >> (nmip + 1)) >= 8) nmip++;
    u32 *clut = memalign(64, 256 * 4), bytes = 0;
    for (int l = 0; l <= nmip; l++) bytes += (u32)(w >> l) * (h >> l) / (t4 ? 2 : 1);
    u8 *d = memalign(64, bytes);
    if (!clut || !d) {
        free(clut), free(d), free(out);
        return;
    }
    u8 *o = d;
    for (int l = 0; l <= nmip; l++) {
        int lw = w >> l, lh = h >> l;
        if (l) /* the level above halved: the average of four texels, a new colour while the 16 last, else the nearest */
            for (int y = 0; y < lh; y++)
                for (int x = 0; x < lw; x++) {
                    const u8 *q = out + y * 2 * (lw * 2) + x * 2;
                    int i0 = q[0], i1 = q[1], i2 = q[lw * 2], i3 = q[lw * 2 + 1], at = i0;
                    if (i0 != i1 || i0 != i2 || i0 != i3) {
                        int c[3], best = 1 << 30;
                        for (int k = 0; k < 3; k++)
                            c[k] = (((pal[i0] >> (k * 5)) & 31) + ((pal[i1] >> (k * 5)) & 31) + ((pal[i2] >> (k * 5)) & 31) + ((pal[i3] >> (k * 5)) & 31) + 2) / 4;
                        for (int j = 0; j < n; j++) {
                            int dr = (pal[j] & 31) - c[0], dg = ((pal[j] >> 5) & 31) - c[1], db = ((pal[j] >> 10) & 31) - c[2];
                            int dd = dr * dr + dg * dg + db * db;
                            if (dd < best) best = dd, at = j;
                        }
                        if (best > 12 && n < 16) pal[n] = (u16)(c[0] | c[1] << 5 | c[2] << 10 | 0x8000), at = n++;
                    }
                    out[y * lw + x] = (u8)at; /* (in place: the texels still to be read lie past it) */
                }
        if (t4)
            for (int i = 0; i < lw * lh; i += 2) o[i >> 1] = (u8)(out[i] | out[i + 1] << 4);
        else memcpy(o, out, (size_t)lw * lh);
        o += lw * lh / (t4 ? 2 : 1);
    }
    free(out);
    for (int i = 0; i < 256; i++) clut[i] = i < n ? c555_to_8888(pal[i] & 0x7FFF, pal[i] & 0x8000 ? 255 : 0) : 0;
    sceKernelDcacheWritebackRange(clut, 256 * 4);
    free(e->data);
    e->data = d;
    e->clut = clut;
    e->clut_n = t4 ? 16 : (n + 7) & ~7;
    e->psm = t4 ? GU_PSM_T4 : GU_PSM_T8;
    e->nmip = nmip;
    palettized_n++, mipped_n += nmip > 0;
}

/* the smaller copies swizzled like the texture itself */
static void tex_swizzle_mips(TexEntry *e, int bpp) {
    TexEntry l = *e;
    for (int i = 1; i <= e->nmip; i++) {
        l.data = (u8 *)l.data + l.bw * l.h * bpp / 8;
        l.w >>= 1, l.bw >>= 1, l.h >>= 1;
        tex_swizzle(&l, bpp);
    }
}

static TexEntry *tex_convert(u32 param, u32 pltt) {
    u32 addr = (param & 0xFFFF) << 3;
    int w = 8 << ((param >> 20) & 7), h = 8 << ((param >> 23) & 7);
    int fmt = (param >> 26) & 7;
    int c0t = (param >> 29) & 1;
    int mir_s = (param & (1 << 16)) && (param & (1 << 18));
    int mir_t = (param & (1 << 17)) && (param & (1 << 19));
    if (w > 512 || h > 512) return 0;
    int gw = mir_s ? w * 2 : w, gh = mir_t ? h * 2 : h;
    if (gw > 512) gw = 512, mir_s = 0;
    if (gh > 512) gh = 512, mir_t = 0;
    TexEntry *e = calloc(1, sizeof *e);
    if (!e) return 0;
    e->param = param;
    e->pltt = pltt;
    e->gen = tex_gen;
    e->w = e->uw = gw;
    e->h = e->uh = gh;
    u32 pal = pltt << (fmt == 2 ? 3 : 4);
    if (fmt == 3 || fmt == 4 || fmt == 1 || fmt == 6 || fmt == 2) {
        /* paletted: T8 (T4 for 16 colours) with an 8888 CLUT */
        int t4 = fmt == 3;
        int bw = gw < (t4 ? 32 : 16) ? (t4 ? 32 : 16) : gw;
        e->bw = bw;
        e->psm = t4 ? GU_PSM_T4 : GU_PSM_T8;
        e->clut_n = t4 ? 16 : 256;
        e->clut = memalign(64, 256 * 4);
        e->data = memalign(64, bw * gh * (t4 ? 4 : 8) / 8);
        if (!e->clut || !e->data) {
            plat_log("ge: out of memory for a texture %dx%d\n", gw, gh);
            free(e->clut);
            free(e->data);
            free(e);
            return 0;
        }
        if (fmt == 1) { /* A3I5: index = colour 0..31 | alpha 0..7 << 5 */
            for (int i = 0; i < 256; i++) {
                int a3 = i >> 5;
                u32 a = ((a3 << 2) + (a3 >> 1)) * 255 / 31;
                e->clut[i] = c555_to_8888(fetch_pal(pal, i & 31), a);
            }
        } else if (fmt == 6) { /* A5I3 */
            for (int i = 0; i < 256; i++) e->clut[i] = c555_to_8888(fetch_pal(pal, i & 7), (i >> 3) * 255 / 31);
        } else {
            int n = fmt == 2 ? 4 : fmt == 3 ? 16 : 256;
            for (int i = 0; i < 256; i++) e->clut[i] = i < n ? c555_to_8888(fetch_pal(pal, i), (c0t && i == 0) ? 0 : 255) : 0;
        }
        int bpp = t4 ? 4 : 8;
        u8 *d = e->data;
        memset(d, 0, bw * gh * bpp / 8);
        int sbits = fmt == 2 ? 2 : fmt == 3 ? 4 : 8; /* source bits per texel */
        for (int y = 0; y < gh; y++) {
            int ty = y >= h ? 2 * h - 1 - y : y;
            /* the row's texels through one slot lookup (rows never cross a slot, the check is for safety) */
            u32 ra = addr + (u32)(ty * w) * sbits / 8, rn = (u32)w * sbits / 8;
            const u8 *row = (ra >> 17) == ((ra + rn - 1) >> 17) ? gx_tex_slot(ra) : 0;
            for (int x = 0; x < gw; x++) {
                int tx = x >= w ? 2 * w - 1 - x : x;
                u32 off = (u32)(ty * w + tx);
                int idx = 0;
                const u8 *s;
                switch (fmt) {
                case 2: s = row ? row + tx / 4 : gx_tex_slot(addr + off / 4); idx = s ? (*s >> ((off & 3) * 2)) & 3 : 0; break;
                case 3: s = row ? row + tx / 2 : gx_tex_slot(addr + off / 2); idx = s ? (*s >> ((off & 1) * 4)) & 15 : 0; break;
                default: s = row ? row + tx : gx_tex_slot(addr + off); idx = s ? *s : 0; break;
                }
                if (t4) {
                    u32 o = (u32)(y * bw + x);
                    if (o & 1) d[o >> 1] = (u8)((d[o >> 1] & 0x0F) | (idx << 4));
                    else d[o >> 1] = (u8)((d[o >> 1] & 0xF0) | idx);
                } else {
                    d[y * bw + x] = (u8)idx;
                }
            }
        }
        tex_swizzle(e, bpp);
        sceKernelDcacheWritebackRange(e->clut, 256 * 4);
        sceKernelDcacheWritebackRange(e->data, bw * gh * bpp / 8);
        tex_to_vram(e, bw * gh * bpp / 8);
        e->bytes = bw * gh * bpp / 8 + 1024;
        tex_bytes += e->bytes;
        return e;
    }
    /* 4x4 compressed and direct colour: 5551 (8888 with mkds_tex_32) */
    int t32 = g_tex_32;
    e->psm = t32 ? GU_PSM_8888 : GU_PSM_5551;
    e->bw = t32 || gw >= 8 ? gw : 8; /* 16 bytes at least */
    e->data = memalign(64, e->bw * gh * (t32 ? 4 : 2));
    if (e->data) memset(e->data, 0, e->bw * gh * (t32 ? 4 : 2));
    if (!e->data) {
        plat_log("ge: out of memory for a texture %dx%d\n", gw, gh);
        free(e);
        return 0;
    }
    u32 *d = e->data;
    tex_direct(d, e->bw, t32, fmt, addr, w, h, pal);
    tex_mirror(d, e->bw, t32 ? 4 : 2, w, h, gw, gh);
    if (fmt == 5) tex_palettize(e);
    int bits = t32 ? 32 : e->psm == GU_PSM_T4 ? 4 : e->psm == GU_PSM_T8 ? 8 : 16;
    u32 bytes = 0;
    for (int l = 0; l <= e->nmip; l++) bytes += (u32)(e->bw >> l) * (gh >> l) * bits / 8;
    tex_swizzle(e, bits);
    tex_swizzle_mips(e, bits);
    sceKernelDcacheWritebackRange(e->data, bytes);
    tex_to_vram(e, bytes);
    e->bytes = bytes;
    tex_bytes += e->bytes;
    return e;
}

/* --- the player's pack: textures replaced by name ------------------------------------------------- *
 * <game dir>/pack/<model>/<texture>.tex: "PTX1", u16 width, u16 height (powers of two, at most 512),
 * then width*height ABGR8888 texels, top row first (tools/pack/tex.py makes them from PNG). It is
 * drawn in place of the game's texture at its own size: texcoords are scaled to the original. */
const char *plat_game_dir(void);
u32 g_pack_hits;

/* The player's pack, listed once at boot: the "model/texture" names that have a file, so a texture
 * without a replacement costs no file access during the game (on the PSP Go one can wait ~30 s behind
 * a slow write). */
#define PACK_BUCKETS 256
typedef struct PackName {
    struct PackName *next;
    char name[36];
} PackName;
static PackName *pack_names[PACK_BUCKETS];
static int pack_count;

static u32 pack_hash(const char *s) {
    u32 h = 2166136261u;
    for (; *s; s++) h = (h ^ (u8)(*s | 0x20)) * 16777619u; /* (FAT names: any case) */
    return h % PACK_BUCKETS;
}

void r3d_pack_scan(void) {
    char dir[300];
    snprintf(dir, sizeof dir, "%s/pack", plat_game_dir());
    SceUID d = sceIoDopen(dir);
    if (d < 0) return;
    SceIoDirent de;
    for (memset(&de, 0, sizeof de); sceIoDread(d, &de) > 0; memset(&de, 0, sizeof de)) {
        if (de.d_name[0] == '.' || !FIO_S_ISDIR(de.d_stat.st_mode)) continue;
        char sub[300];
        snprintf(sub, sizeof sub, "%s/%s", dir, de.d_name);
        SceUID d2 = sceIoDopen(sub);
        if (d2 < 0) continue;
        SceIoDirent fe;
        for (memset(&fe, 0, sizeof fe); sceIoDread(d2, &fe) > 0; memset(&fe, 0, sizeof fe)) {
            size_t n = strlen(fe.d_name);
            if (n <= 4 || strcasecmp(fe.d_name + n - 4, ".tex") || strlen(de.d_name) + n > 34) continue;
            PackName *p = malloc(sizeof *p);
            if (!p) break;
            snprintf(p->name, sizeof p->name, "%s/%.*s", de.d_name, (int)(n - 4), fe.d_name);
            u32 b = pack_hash(p->name);
            p->next = pack_names[b];
            pack_names[b] = p;
            pack_count++;
        }
        sceIoDclose(d2);
    }
    sceIoDclose(d);
    plat_log("pack: %d replacement textures in %s\n", pack_count, dir);
}

static int pack_has(const char *model, const char *tex) {
    if (!pack_count) return 0;
    char key[40];
    snprintf(key, sizeof key, "%s/%s", model, tex);
    for (const PackName *p = pack_names[pack_hash(key)]; p; p = p->next)
        if (!strcasecmp(p->name, key)) return 1;
    return 0;
}

static void pack_load(TexEntry *e, const NrMat *m, const char *name) {
    if (!pack_has(m->model->name, name)) return;
    char path[300];
    snprintf(path, sizeof path, "%s/pack/%s/%s.tex", plat_game_dir(), m->model->name, name);
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return;
    u32 hdr[2];
    if (sceIoRead(fd, hdr, 8) != 8 || hdr[0] != 0x31585450u) { /* "PTX1" */
        sceIoClose(fd);
        return;
    }
    int w = hdr[1] & 0xFFFF, h = hdr[1] >> 16;
    if (w < 8 || h < 8 || w > 512 || h > 512 || (w & (w - 1)) || (h & (h - 1))) {
        sceIoClose(fd);
        return;
    }
    /* the DS texture's flips, baked like the converted one when the result still fits */
    u32 prm = e->param;
    int ms = (prm & (1 << 16)) && (prm & (1 << 18)) && e->uw > (8 << ((prm >> 20) & 7)) && w <= 256;
    int mt = (prm & (1 << 17)) && (prm & (1 << 19)) && e->uh > (8 << ((prm >> 23) & 7)) && h <= 256;
    int gw = ms ? w * 2 : w, gh = mt ? h * 2 : h;
    u32 *src = malloc((size_t)w * h * 4), *dst = memalign(64, (size_t)gw * gh * 4);
    if (!src || !dst || sceIoRead(fd, src, w * h * 4) != w * h * 4) {
        sceIoClose(fd);
        free(src);
        free(dst);
        return;
    }
    sceIoClose(fd);
    for (int y = 0; y < gh; y++) {
        int sy = y >= h ? 2 * h - 1 - y : y;
        for (int x = 0; x < gw; x++) dst[y * gw + x] = src[sy * w + (x >= w ? 2 * w - 1 - x : x)];
    }
    free(src);
    if (!e->vram) free(e->data);
    free(e->clut);
    tex_bytes -= e->bytes;
    e->clut = 0;
    e->clut_n = 0;
    e->nmip = 0;
    e->vram = 0;
    e->swz = 0;
    e->data = dst;
    e->w = e->bw = gw;
    e->h = gh;
    e->psm = GU_PSM_8888;
    tex_swizzle(e, 32);
    sceKernelDcacheWritebackRange(e->data, gw * gh * 4);
    tex_to_vram(e, gw * gh * 4);
    e->bytes = gw * gh * 4;
    tex_bytes += e->bytes;
    g_pack_hits++;
    plat_log("pack: %s/%s %dx%d in place of %dx%d\n", m->model->name, name, gw, gh, e->uw, e->uh);
}

static TexEntry *tex_get_(u32 param, u32 pltt, const void *tag);

/* The race's 3D lettering (the 3-2-1 and START of the countdown, GOAL, the lap banners) is drawn at
 * several times its texels' size: it gets a 2x copy by EPX (edges kept clean, not doubled into steps)
 * in 4444, drawn linear; held only while it shows. */
static int smooth_model(const void *tag) {
    static const char *const names[] = {"count", "start", "goal", "lap_count", "lap_final"};
    const NrMat *m = tag;
    if (!m || !m->model) return 0;
    for (int i = 0; i < (int)(sizeof names / sizeof names[0]); i++)
        if (!strcmp(m->model->name, names[i])) return 1;
    return 0;
}

static void epx2_rgba(const u32 *src, int w, int h, u32 *dst) {
    int dw = w * 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            u32 p = src[y * w + x];
            u32 a = y ? src[(y - 1) * w + x] : p, d = y + 1 < h ? src[(y + 1) * w + x] : p;
            u32 c = x ? src[y * w + x - 1] : p, b = x + 1 < w ? src[y * w + x + 1] : p;
            u32 e0 = p, e1 = p, e2 = p, e3 = p;
            if (c == a && c != d && a != b) e0 = a;
            if (a == b && a != c && b != d) e1 = b;
            if (d == c && d != b && c != a) e2 = c;
            if (b == d && b != a && d != c) e3 = d;
            u32 *o = dst + (y * 2) * dw + x * 2;
            o[0] = e0, o[1] = e1, o[dw] = e2, o[dw + 1] = e3;
        }
}

/* e converted unswizzled on the heap (tex_get_): replaced by its smooth 2x copy in 8888 */
static void tex_smooth(TexEntry *e) {
    int w = e->w, h = e->h;
    if (w * 2 > 512 || h * 2 > 512 || w * h * 8 > (64 << 10)) return; /* at most 64 KB (FINAL LAP's 128x128 stays as it is: the race's heap) */
    u32 *src = malloc((size_t)w * h * 4), *x2 = malloc((size_t)w * h * 16);
    u32 *dst = memalign(64, (size_t)w * h * 8);
    if (!src || !x2 || !dst) {
        free(src), free(x2), free(dst);
        return;
    }
    const u8 *d8 = e->data;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            u32 c;
            if (e->psm == GU_PSM_T4) c = e->clut[(d8[(y * e->bw + x) >> 1] >> ((x & 1) * 4)) & 15];
            else if (e->psm == GU_PSM_T8) c = e->clut[d8[y * e->bw + x]];
            else if (e->psm == GU_PSM_8888) c = ((const u32 *)e->data)[y * e->bw + x];
            else { /* 5551 */
                u16 v = ((const u16 *)e->data)[y * e->bw + x];
                u32 r = v & 31, g = (v >> 5) & 31, b = (v >> 10) & 31;
                c = (v & 0x8000 ? 0xFF000000u : 0) | (b << 3 | b >> 2) << 16 | (g << 3 | g >> 2) << 8 | (r << 3 | r >> 2);
            }
            src[y * w + x] = c >> 24 ? c : 0;
        }
    epx2_rgba(src, w, h, x2); /* one EPX pass: the linear filter does the rest (a pass more and the average cost ~5x, a hitch on the Go when a banner first shows) */
    for (int i = 0; i < w * h * 4; i++) {
        u32 c = x2[i];
        ((u16 *)dst)[i] = (u16)((c >> 28) << 12 | ((c >> 20) & 15) << 8 | ((c >> 12) & 15) << 4 | ((c >> 4) & 15));
    }
    free(src), free(x2);
    free(e->data), free(e->clut);
    tex_bytes -= e->bytes;
    e->clut = 0, e->clut_n = 0, e->nmip = 0, e->vram = 0, e->swz = 0;
    e->data = dst;
    e->w = e->bw = w * 2;
    e->h = h * 2;
    e->psm = GU_PSM_4444;
    e->smooth = 1;
    tex_swizzle(e, 16);
    sceKernelDcacheWritebackRange(e->data, (u32)e->w * e->h * 2);
    e->bytes = (u32)e->w * e->h * 2;
    tex_bytes += e->bytes;
}

static TexEntry *tex_get(u32 param, u32 pltt, const void *tag) {
    PROF_SCOPE(PROF_R3D_TEX);
    TexEntry *t = tex_get_(param, pltt, tag);
    PROF_END();
    return t;
}

/* two materials draw the same texture: the same pointer, or the same model, material, texture and
 * palette names (the race reloads the course and karts after the intro, at new addresses) */
static int same_tag(const void *a, const void *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    const NrMat *x = a, *y = b;
    return !strcmp(x->name, y->name) && !strcmp(x->tex, y->tex) && !strcmp(x->pltt, y->pltt) &&
           !strcmp(x->model->name, y->model->name);
}

static TexEntry *tex_get_(u32 param, u32 pltt, const void *tag) {
    u32 key = param & 0x1FFFFFFF; /* address, size, format, colour-0 flag, wrap/flip */
    int fmt = (param >> 26) & 7;
    if (fmt == 7) pltt = 0;
    u32 hsh = (key * 2654435761u ^ pltt * 40503u) & (TEX_BUCKETS - 1);
    /* the material tag only picks the player's pack replacement: without a pack, one entry per texture
     * serves every material and the CPU path (one material's lookup no longer converts it again) */
    for (TexEntry *e = tex_hash[hsh]; e; e = e->next)
        if ((e->param & 0x1FFFFFFF) == key && e->pltt == pltt && e->gen == tex_gen && (!pack_count || same_tag(e->tag, tag))) {
            e->used = frame_no;
            return e;
        }
    /* drop stale entries of this bucket */
    TexEntry **pp = &tex_hash[hsh];
    while (*pp) {
        if ((*pp)->gen != tex_gen) {
            TexEntry *dead = *pp;
            *pp = dead->next;
            tex_free(dead);
        } else {
            pp = &(*pp)->next;
        }
    }
    u64 t0 = sceKernelGetSystemTimeWide();
    int smooth = smooth_model(tag);
    int noswz = g_tex_noswz, ram = g_tex_ram;
    if (smooth) g_tex_noswz = g_tex_ram = 1; /* converted plain on the heap, then smoothed */
    TexEntry *e = tex_convert(param, pltt);
    g_tex_noswz = noswz, g_tex_ram = ram;
    if (!e) return 0;
    if (smooth) {
        u64 ts = sceKernelGetSystemTimeWide();
        tex_smooth(e);
        plat_log("tex smooth: %s/%s %dx%d, %u KB (in the texture cache), %.2f ms at frame %u\n", ((const NrMat *)tag)->model->name,
                 ((const NrMat *)tag)->tex, e->w, e->h, (unsigned)(e->bytes >> 10), (sceKernelGetSystemTimeWide() - ts) / 1000.0, frame_no);
    }
    tex_converted++;
    e->tag = tag;
    if (tag && pack_count) { /* (the name search can scan a model's texture block: only for a pack) */
        const char *name = nr_tex_name((const NrMat *)tag, param);
        if (name) pack_load(e, (const NrMat *)tag, name);
    }
    u64 dt = sceKernelGetSystemTimeWide() - t0;
    if (dt > TEX_SLOW_US)
        plat_log("tex: %dx%d format %d (%s/%s) converted in %.1f ms\n", 8 << ((param >> 20) & 7), 8 << ((param >> 23) & 7), fmt,
                 tag ? ((const NrMat *)tag)->model->name : "-", tag ? ((const NrMat *)tag)->tex : "-", dt / 1000.0);
    if (conv_frame != frame_no) conv_frame = frame_no, conv_cur = 0;
    conv_n++, conv_us += dt, conv_cur += dt;
    int sc = gx_scene();
    if ((sc == 0 || sc == 1) && gx_screen_live()) {
        if (tex_live_n < 4) /* (which ones: the first few) */
            plat_log("tex: live menu frame %u: %dx%d format %d (%s/%s) %u us\n", frame_no, 8 << ((param >> 20) & 7), 8 << ((param >> 23) & 7), fmt,
                     tag ? ((const NrMat *)tag)->model->name : "-", tag ? ((const NrMat *)tag)->tex : "-", (u32)dt);
        tex_live_n++, tex_live_us += (u32)dt;
    }
    if (conv_cur > conv_worst) conv_worst = conv_cur;
    e->used = frame_no;
    e->next = tex_hash[hsh];
    tex_hash[hsh] = e;
    return e;
}

/* --- precompile ("shader compilation"): once the race scene's models are loaded and bound, every
 * textured material of every model file in main RAM (course, karts, drivers, objects) is converted to
 * the GE's format before it is first seen, a slice per frame (budget_us of each frame's time) so the
 * intro's fly-over keeps its pace instead of stopping for the whole batch. Each pass walks the files
 * found at the start (re-checked, the race may reload them); converted ones are cache hits. -------- */

static u32 pre_files[128];
static int pre_nfiles, pre_n, pre_mats, pre_fmt, pre_frames;
static u64 pre_t0, pre_end, pre_busy;

static int pre_mat(const NrModel *m, u32 md, int mat) {
    u32 param = rd32(md + 0x14), pltt = rd16(md + 0x1C);
    pre_mats++;
    if (!((param >> 26) & 7)) return 1;
    pre_fmt++;
    if (sceKernelGetSystemTimeWide() >= pre_end) return 0; /* this frame's slice is used up */
    u32 before = tex_converted;
    if (tex_get(param, pltt, &m->mats[mat]) && tex_converted != before) pre_n++;
    return 1;
}

void r3d_ge_precompile_start(void) {
    pre_t0 = sceKernelGetSystemTimeWide();
    pre_nfiles = nr_find_models(pre_files, 128);
    pre_n = pre_frames = 0, pre_busy = sceKernelGetSystemTimeWide() - pre_t0;
}

/* one frame's slice; returns 0 when every material is converted (or nothing is left to do) */
int r3d_ge_precompile_step(u32 budget_us) {
    if (!pre_nfiles) return 0;
    u64 t = sceKernelGetSystemTimeWide();
    pre_end = t + budget_us, pre_mats = pre_fmt = 0, pre_frames++;
    int models = nr_each_model_in(pre_files, pre_nfiles, pre_mat);
    pre_busy += sceKernelGetSystemTimeWide() - t;
    if (models < 0) return 1;
    struct mallinfo mi = mallinfo();
    plat_log("precompile: %u textures as palettes so far, %u with smaller copies\n", palettized_n, mipped_n);
    plat_log("precompile: %d textures (%d textured materials of %d) of %d models in %d frames, %.0f ms of work "
             "(%.0f ms since the start); heap %d KB used of %d KB\n", pre_n, pre_fmt, pre_mats, models, pre_frames,
             pre_busy / 1000.0, (sceKernelGetSystemTimeWide() - pre_t0) / 1000.0, mi.uordblks >> 10, mi.arena >> 10);
    pre_nfiles = 0;
    return 0;
}

/* --- drawing ---------------------------------------------------------------------------------------- */

static const GxFrame *pending;
static int drew_last;
u32 g_r3d_tris, g_r3d_batches;

void r3d_render(const GxFrame *f) { pending = f; }

static void set_proj(float n, float fa) {
    /* clip = (X, Y, a*Z + b, Z) for a vertex (X, Y, Z) = (x_clip, y_clip, w_clip) */
    float a = (fa + n) / (fa - n), b = -2.0f * n * fa / (fa - n);
    ScePspFMatrix4 m;
    memset(&m, 0, sizeof m);
    m.x.x = 1;
    m.y.y = 1;
    m.z.z = a;
    m.z.w = 1;
    m.w.z = b;
    sceGuSetMatrix(GU_PROJECTION, &m);
}

int g_r3d_log;
static u32 cur_state_key;
static TexEntry *cur_tex;

/* DS fog (DISP3DCNT bit 7) as the GE's linear fog: the density table (0x04000360, 32 steps of
 * 0x400 >> FOG_SHIFT from FOG_OFFSET, in units of w >> 9) fitted by a line from where it passes 4 of
 * 127 to where it reaches 123, for the polygons with their fog bit (attribute bit 15). The GE fogs
 * by the vertex's eye-space z: the batches' eye space is the DS one in world units (w = -z, w / 4096),
 * the CPU path's vertices carry w itself as z (positive), hence the mirrored range. Alpha-only fog
 * (bit 6) and the alpha blend are left out. */
static int fog_on, fog_path; /* fog_path: 0 off, 1 batches, 2 CPU path, as the GE is set now */
static float fog_near_w, fog_far_w; /* raw w (20.12) */
static u32 fog_rgb;

static int fog_density(const GxFrame *f, u32 d) { /* the DS's density at fog depth d (w >> 9) */
    u32 step = 0x400u >> ((f->disp3dcnt >> 8) & 15);
    if (!step) step = 1;
    if (d < f->fog_offset) return f->fog_table[0] & 0x7F;
    u32 i = (d - f->fog_offset) / step, r = (d - f->fog_offset) % step;
    if (i >= 31) return f->fog_table[31] & 0x7F;
    return (int)(((f->fog_table[i] & 0x7F) * (step - r) + (f->fog_table[i + 1] & 0x7F) * r) / step);
}

static void fog_frame(const GxFrame *f) {
    fog_on = (f->disp3dcnt & 0x80) && !(f->disp3dcnt & 0x40);
    fog_path = -1;
    if (!fog_on) return;
    u32 step = 0x400u >> ((f->disp3dcnt >> 8) & 15);
    if (!step) step = 1;
    u32 lo = 0, hi = 0, end = f->fog_offset + 33 * step;
    for (u32 d = 0; d <= end; d += step < 8 ? 1 : step / 8) {
        int k = fog_density(f, d);
        if (!lo && k > 4) lo = d ? d : 1;
        if (k >= 123) { hi = d; break; }
    }
    if (!hi) hi = end;
    if (hi <= lo) hi = lo + step;
    fog_near_w = (float)lo * 512.0f, fog_far_w = (float)hi * 512.0f;
    fog_rgb = c555_to_8888((u16)(f->fog_color & 0x7FFF), 255);
}

static void fog_set(int path, u32 attr) { /* path 1 batch, 2 CPU path; attr: the polygon's */
    int want = fog_on && (attr & 0x8000) ? path : 0;
    if (want == fog_path) return;
    fog_path = want;
    if (!want) {
        sceGuDisable(GU_FOG);
        return;
    }
    if (want == 1) sceGuFog(fog_near_w / 4096.0f, fog_far_w / 4096.0f, fog_rgb);
    else sceGuFog(-fog_near_w, -fog_far_w, fog_rgb);
    sceGuEnable(GU_FOG);
}
int g_r3d_exp; /* hardware experiments (mkds_ge_exp): 1 no textures, 2 no cached-list batches, 4 no CPU-path polygons */
static float depth_a, depth_b; /* z_ndc = a + b / w (raw w units), shared by both paths */
static int clip_on = -1;       /* GU_CLIP_PLANES as set: on only for batches the GE clips at the near plane */
u32 g_r3d_zclip_closer;        /* frames whose depth range starts closer than the clipped pieces' near plane */
static int proj_is_cpu = 1;    /* which projection is loaded: the CPU path's or a batch's */
/* GE state sent only on change (every sceGu call writes the list and costs the CPU; a race frame has ~100
 * batches, each used to re-send the projection, the depth test and the texture scale): the batch
 * projection last sent (valid while proj_is_cpu is 0), the depth function, the texture scale/offset */
static float cur_proj[16];
static int cur_depth_func = -1;
static float cur_tex_s[4] = {-1, -1, -1, -1}; /* scale u v, offset u v */
static void depth_func(int f) {
    if (f == cur_depth_func) return;
    cur_depth_func = f;
    sceGuDepthFunc(f);
}
static void tex_st(float su, float sv, float ou, float ov) {
    if (su == cur_tex_s[0] && sv == cur_tex_s[1] && ou == cur_tex_s[2] && ov == cur_tex_s[3]) return;
    if (su != cur_tex_s[0] || sv != cur_tex_s[1]) sceGuTexScale(su, sv);
    if (ou != cur_tex_s[2] || ov != cur_tex_s[3]) sceGuTexOffset(ou, ov);
    cur_tex_s[0] = su, cur_tex_s[1] = sv, cur_tex_s[2] = ou, cur_tex_s[3] = ov;
}

/* More GE state sent only on change, the same way: what the batches and the CPU path switch per draw
 * (texturing, face culling, lighting, the depth mask, the texture function, the material colour, the
 * model matrix, the lights). -1: not known, sent on first use; all of it is forgotten at the frame's
 * start (the 2D before it sets its own). Only a send that would leave a register as it is gets dropped,
 * so the GE's state at every draw is the one the full sends gave (tools/gecheck GECHECK_STATE=1). */
static int ge_tex2d = -1, ge_cull = -1, ge_front = -1, ge_dmask = -1, ge_lighting = -1, ge_tfunc = -1;
static int ge_light_on[4] = {-1, -1, -1, -1};
static int ge_color_ok, ge_mat_ok, ge_mat_fixed, ge_lightv_ok[4]; /* (material colours: sceGuColor and the lit block share them) */
static u32 ge_color, ge_mat[4], ge_light_col[4];
static float ge_light_dir[4][3];
static int ge_model; /* 0 not known, 1 the batch world in ge_world, 2 identity */
static float ge_world[16], ge_proj_raw[16];
static int ge_proj_raw_ok;
static void ge_switch(int state, int *cur, int on) {
    if (*cur == on) return;
    *cur = on;
    if (on) sceGuEnable(state);
    else sceGuDisable(state);
}
static void ge_state_forget(void) {
    ge_tex2d = ge_cull = ge_front = ge_dmask = ge_tfunc = -1;
    ge_lighting = 0; /* (off outside the 3D: the frame's end switches it off, and nothing else turns it on) */
    for (int i = 0; i < 4; i++) ge_light_on[i] = -1, ge_lightv_ok[i] = 0;
    ge_color_ok = ge_mat_ok = ge_mat_fixed = 0;
    ge_model = 0;
    ge_proj_raw_ok = 0;
}
static void depth_mask(int m) {
    if (m == ge_dmask) return;
    ge_dmask = m;
    sceGuDepthMask(m);
}
static void tex_func(int tfx) {
    if (tfx == ge_tfunc) return;
    ge_tfunc = tfx;
    sceGuTexFunc(tfx, GU_TCC_RGBA);
}
/* the last texture looked up (a frame's batches mostly reuse it): the same lookup gives the same entry */
static u32 tl_param, tl_pltt, tl_gen;
static const void *tl_tag;
static TexEntry *tl_entry;
static TexEntry *tex_get_last(u32 param, u32 pltt, const void *tag) {
    if (tl_entry && param == tl_param && pltt == tl_pltt && tag == tl_tag && tl_gen == tex_gen) return tl_entry;
    TexEntry *t = tex_get(param, pltt, tag);
    tl_param = param, tl_pltt = pltt, tl_tag = tag, tl_gen = tex_gen, tl_entry = t;
    return t;
}
/* texture image, CLUT, wrap and filter of t, sent when it is not the one the GE has */
static void tex_bind(TexEntry *t, u32 prm) {
    if (t == cur_tex) return;
    if (t->clut) {
        sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
        sceGuClutLoad(t->clut_n / 8, t->clut);
    }
    sceGuTexMode(t->psm, t->nmip, 0, t->swz);
    sceGuTexImage(0, t->w, t->h, t->bw, t->data);
    if (t->nmip) { /* (only T4 ones have them: tex_palettize) */
        u8 *a = t->data;
        for (int l = 1; l <= t->nmip; l++) {
            a += (t->bw >> (l - 1)) * (t->h >> (l - 1)) / 2;
            sceGuTexImage(l, t->w >> l, t->h >> l, t->bw >> l, a);
        }
        if (g_tex_lod) sceGuTexLevelMode(GU_TEXTURE_CONST, (float)g_tex_lod); /* (test: one copy everywhere) */
        else sceGuTexLevelMode(GU_TEXTURE_AUTO, 0);
    }
    sceGuTexWrap((prm & (1 << 16)) ? GU_REPEAT : GU_CLAMP, (prm & (1 << 17)) ? GU_REPEAT : GU_CLAMP);
    sceGuTexFilter(t->nmip ? GU_NEAREST_MIPMAP_NEAREST : t->smooth ? GU_LINEAR : GU_NEAREST, t->smooth ? GU_LINEAR : GU_NEAREST);
    cur_tex = t;
}

static void set_cpu_matrices(void) {
    if (proj_is_cpu) return;
    ScePspFMatrix4 id;
    memset(&id, 0, sizeof id);
    id.x.x = id.y.y = id.z.z = id.w.w = 1;
    if (ge_model != 2) sceGuSetMatrix(GU_MODEL, &id), ge_model = 2;
    ScePspFMatrix4 m;
    memset(&m, 0, sizeof m);
    m.x.x = 1;
    m.y.y = 1;
    m.z.z = depth_a;
    m.z.w = 1;
    m.w.z = depth_b;
    sceGuSetMatrix(GU_PROJECTION, &m);
    proj_is_cpu = 1;
}

static void __attribute__((noinline)) batch_log(const GxFrame *f, const GxPoly *p) {
    const GxBatch *b = &f->batches[p->first];
    const GxDl *d = b->dl;
    (void)f;
    const float *m = b->world;
    float det = m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
    /* where its vertices land (NDC, as the GE computes them) */
    float x0 = 1e9, x1 = -1e9, y0 = 1e9, y1 = -1e9, w0 = 1e30f, w1 = -1e30f;
    for (int k = 0; k < b->count; k++) {
        int vi = b->ix ? b->ix[k] : d->idx[b->first + k];
        s16 xyz[3];
        if (b->dyn) {
            const GxDynVert *dv = &b->dyn[vi - b->vfirst];
            xyz[0] = dv->x, xyz[1] = dv->y, xyz[2] = dv->z;
        } else if (b->lit) {
            memcpy(xyz, d->ge_lit + vi * d->ge_lit_stride + (d->has_tex ? 8 : 0) + 6, 6);
        } else {
            memcpy(xyz, d->ge + vi * d->ge_stride + d->ge_stride - 6, 6);
        }
        float v[3], c4[4];
        for (int j = 0; j < 3; j++)
            v[j] = (xyz[0] * b->world[j] + xyz[1] * b->world[4 + j] + xyz[2] * b->world[8 + j]) / 4096.0f + b->world[12 + j];
        for (int j = 0; j < 4; j++)
            c4[j] = (v[0] * b->proj[j] + v[1] * b->proj[4 + j] + v[2] * b->proj[8 + j]) / 4096.0f + b->proj[12 + j];
        float nx = c4[0] / c4[3], ny = c4[1] / c4[3];
        if (nx < x0) x0 = nx;
        if (nx > x1) x1 = nx;
        if (ny < y0) y0 = ny;
        if (ny > y1) y1 = ny;
        if (c4[3] < w0) w0 = c4[3];
        if (c4[3] > w1) w1 = c4[3];
    }
    plat_log("batch dl %08X first %d count %d dyn %d tex %d col %d nrm %d attr %08X texp %08X pltt %04X lit %d det %g "
             "ndc x %.2f..%.2f y %.2f..%.2f w %.0f..%.0f\n",
             d->addr, b->first, b->count, b->dyn != 0, d->has_tex, d->has_color, d->has_normals, p->attr, p->tex.param,
             p->tex.pltt, b->lit, det, x0, x1, y0, y1, w0, w1);
}

/* a cached display list drawn with the GE's transform: world = DS position matrix, projection = DS
 * projection with its z row rebuilt for the shared w-based depth */
static void draw_batch(const GxFrame *f, const GxPoly *p, int tex_on) {
    const GxBatch *b = &f->batches[p->first];
    const GxDl *d = b->dl;
    if (g_r3d_log) batch_log(f, p);
    int vis = (p->attr >> 6) & 3; /* bit 0 back visible, bit 1 front visible */
    if (!vis) return;
    fog_set(1, p->attr);
    ScePspFMatrix4 w;
    const float kp = 1.0f / 512.0f, kt = 1.0f / 4096.0f;
    if (b->nbones) {
        /* skinned list: each vertex moves with one of the bone matrices (its weight is 1.0) */
        for (int k = 0; k < b->nbones; k++) {
            const float *m = f->bones[b->bone0 + k];
            ScePspFMatrix4 bm;
            bm.x.x = m[0] * kp; bm.x.y = m[1] * kp; bm.x.z = m[2] * kp; bm.x.w = 0;
            bm.y.x = m[4] * kp; bm.y.y = m[5] * kp; bm.y.z = m[6] * kp; bm.y.w = 0;
            bm.z.x = m[8] * kp; bm.z.y = m[9] * kp; bm.z.z = m[10] * kp; bm.z.w = 0;
            bm.w.x = m[12] * kt; bm.w.y = m[13] * kt; bm.w.z = m[14] * kt; bm.w.w = 1;
            sceGuBoneMatrix(k, &bm);
        }
        if (ge_model != 2) {
            memset(&w, 0, sizeof w);
            w.x.x = w.y.y = w.z.z = w.w.w = 1;
            sceGuSetMatrix(GU_MODEL, &w);
            ge_model = 2;
        }
    } else if (ge_model != 1 || memcmp(b->world, ge_world, sizeof ge_world) != 0) { /* (a list's batches share it) */
        w.x.x = b->world[0] * kp; w.x.y = b->world[1] * kp; w.x.z = b->world[2] * kp; w.x.w = 0;
        w.y.x = b->world[4] * kp; w.y.y = b->world[5] * kp; w.y.z = b->world[6] * kp; w.y.w = 0;
        w.z.x = b->world[8] * kp; w.z.y = b->world[9] * kp; w.z.z = b->world[10] * kp; w.z.w = 0;
        w.w.x = b->world[12] * kt; w.w.y = b->world[13] * kt; w.w.z = b->world[14] * kt; w.w.w = 1;
        sceGuSetMatrix(GU_MODEL, &w);
        memcpy(ge_world, b->world, sizeof ge_world);
        ge_model = 1;
    }
    /* the projection from the same DS projection is the same matrix (depth_a, depth_b are the frame's) */
    if (proj_is_cpu || !ge_proj_raw_ok || memcmp(b->proj, ge_proj_raw, sizeof ge_proj_raw) != 0) {
        ScePspFMatrix4 pr;
        float *pc[4] = {&pr.x.x, &pr.y.x, &pr.z.x, &pr.w.x};
        for (int i = 0; i < 4; i++) {
            float *c = pc[i];
            c[0] = b->proj[i * 4 + 0] * kt;
            c[1] = b->proj[i * 4 + 1] * kt;
            c[3] = b->proj[i * 4 + 3] * kt;
            c[2] = depth_a * c[3] + (i == 3 ? depth_b * kt : 0);
        }
        if (proj_is_cpu || memcmp(&pr, cur_proj, sizeof cur_proj) != 0) { /* (the same projection for most batches of a frame) */
            sceGuSetMatrix(GU_PROJECTION, &pr);
            memcpy(cur_proj, &pr, sizeof cur_proj);
        }
        memcpy(ge_proj_raw, b->proj, sizeof ge_proj_raw);
        ge_proj_raw_ok = 1;
    }
    proj_is_cpu = 0;
    if (clip_on >= 0 && b->zclip != clip_on) { /* a piece crossing the near plane: the GE clips it there (gx.c ge_clip_box) */
        clip_on = b->zclip;
        if (clip_on) sceGuEnable(GU_CLIP_PLANES);
        else sceGuDisable(GU_CLIP_PLANES);
    }
    int fmt = tex_on ? (p->tex.param >> 26) & 7 : 0;
    TexEntry *t = fmt && d->has_tex ? tex_get_last(p->tex.param, p->tex.pltt, p->tag) : 0;
    if (t) {
        ge_switch(GU_TEXTURE_2D, &ge_tex2d, 1);
        tex_bind(t, p->tex.param);
        tex_func(p->mode == 1 ? GU_TFX_DECAL : GU_TFX_MODULATE);
        /* texcoords are in texels: normalise and apply the texture matrix's scale/offset */
        tex_st(b->uv_scale[0] / t->uw, b->uv_scale[1] / t->uh, b->uv_off[0] / t->uw, b->uv_off[1] / t->uh);
    } else {
        ge_switch(GU_TEXTURE_2D, &ge_tex2d, 0); /* (the texture registers stay: cur_tex is still what they hold) */
    }
    if (!b->dyn && !b->lit && !d->has_color) {
        u32 c = c555_to_8888((u16)b->color, 255);
        if (!ge_color_ok || c != ge_color) {
            sceGuColor(c);
            ge_color = c, ge_color_ok = 1;
            ge_mat_ok = 0; /* (sceGuColor writes the material's ambient, diffuse and specular) */
        }
    }
    if (b->lit) {
        /* the DS model: emission + per light (diffuse * N.L + specular * shine + ambient) * light colour */
        u32 da = b->dif_amb, se = b->spe_emi;
        u32 a8 = p->alpha && p->alpha < 31 ? (u32)p->alpha * 255 / 31 : 255;
        u32 dif = c555_to_8888((u16)(da & 0x7FFF), a8), amb = c555_to_8888((u16)((da >> 16) & 0x7FFF), 255);
        u32 spe = c555_to_8888((u16)(se & 0x7FFF), 255), emi = c555_to_8888((u16)((se >> 16) & 0x7FFF), 255);
        ge_switch(GU_LIGHTING, &ge_lighting, 1);
        if (!ge_mat_fixed) {
            sceGuAmbient(0xFF000000); /* no scene ambient; its alpha times the material ambient alpha is the vertex alpha */
            sceGuColorMaterial(0);
            sceGuSpecular(2.0f);
            ge_mat_fixed = 1;
        }
        if (!ge_mat_ok || ge_mat[0] != emi || ge_mat[1] != amb || ge_mat[2] != dif || ge_mat[3] != spe) {
            sceGuModelColor(emi, amb, dif, spe);
            sceGuAmbientColor(amb); /* material ambient again, with its alpha (sceGuModelColor leaves it) */
            ge_mat[0] = emi, ge_mat[1] = amb, ge_mat[2] = dif, ge_mat[3] = spe, ge_mat_ok = 1;
            ge_color_ok = 0;
        }
        for (int i = 0; i < 4; i++) {
            if (!(b->lights & (1 << i))) {
                ge_switch(GU_LIGHT0 + i, &ge_light_on[i], 0);
                continue;
            }
            u32 lc = c555_to_8888((u16)b->light_col[i], 255);
            ScePspFVector3 dir = {-b->light_dir[i][0], -b->light_dir[i][1], -b->light_dir[i][2]};
            if (!ge_lightv_ok[i] || lc != ge_light_col[i] || memcmp(&dir, ge_light_dir[i], sizeof dir) != 0) {
                sceGuLight(i, GU_DIRECTIONAL, GU_DIFFUSE_AND_SPECULAR, &dir);
                /* the component argument is one of the GU_* values, not a mask */
                sceGuLightColor(i, GU_AMBIENT_AND_DIFFUSE, lc);
                sceGuLightColor(i, GU_SPECULAR, lc);
                memcpy(ge_light_dir[i], &dir, sizeof dir);
                ge_light_col[i] = lc, ge_lightv_ok[i] = 1;
            }
            ge_switch(GU_LIGHT0 + i, &ge_light_on[i], 1);
        }
    } else {
        ge_switch(GU_LIGHTING, &ge_lighting, 0);
    }
    if (vis == 3) {
        ge_switch(GU_CULL_FACE, &ge_cull, 0);
    } else {
        ge_switch(GU_CULL_FACE, &ge_cull, 1);
        /* the GE culls by screen winding with y down: a DS front face (counterclockwise in clip space,
         * y up) is counterclockwise on screen too once the viewport flips y and the winding is read
         * with y down; checked against the host renderer on the karts' rear views */
        int ff = vis == 2 ? GU_CCW : GU_CW;
        if (ff != ge_front) ge_front = ff, sceGuFrontFace(ff);
    }
    int depth_write = !p->translucent || (p->attr & 0x800);
    depth_mask(depth_write ? GU_FALSE : GU_TRUE);
    depth_func(GU_GEQUAL);
    /* indexed: the indices are list-wide, so the vertex base is where vertex 0 would be */
    const u16 *ix = b->ix ? b->ix : d->idx + b->first;
    if (b->dyn) {
        sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_16BIT | GU_INDEX_16BIT | GU_TRANSFORM_3D,
                       b->count, ix, (const u8 *)b->dyn - b->vfirst * (int)sizeof(GxDynVert));
    } else if (b->lit) {
        int vt = GU_VERTEX_16BIT | GU_NORMAL_16BIT | GU_INDEX_16BIT | GU_TRANSFORM_3D | (d->has_tex ? GU_TEXTURE_32BITF : 0) |
                 (b->nbones ? GU_WEIGHTS(b->nbones) | GU_WEIGHT_8BIT : 0);
        sceGuDrawArray(GU_TRIANGLES, vt, b->count, ix, d->ge_lit);
    } else {
        int vt = GU_VERTEX_16BIT | GU_INDEX_16BIT | GU_TRANSFORM_3D | (d->has_tex ? GU_TEXTURE_32BITF : 0) |
                 (d->has_color ? GU_COLOR_5551 : 0) | (b->nbones ? GU_WEIGHTS(b->nbones) | GU_WEIGHT_8BIT : 0);
        sceGuDrawArray(GU_TRIANGLES, vt, b->count, ix, d->ge);
    }
    /* (face culling and lighting stay as set: the CPU path and the frame's end switch them off;
     * the texture scale stays as set: the next user, a batch, the CPU path or the sprites, sets its own through tex_st) */
    g_r3d_tris += b->count / 3;
    g_r3d_batches++;
}

/* Draws the pending 3D frame into the current draw buffer. sx/sy: DS pixel -> PSP pixel scale,
 * (ox, oy): where the DS screen's top left corner is on the PSP screen. */
static void r3d_ge_draw_(float sx, float sy, float ox, float oy);

void r3d_ge_draw(float sx, float sy, float ox, float oy) {
    PROF_SCOPE(PROF_R3D);
    r3d_ge_draw_(sx, sy, ox, oy);
    PROF_END();
}

static void r3d_ge_draw_(float sx, float sy, float ox, float oy) {
    const GxFrame *f = pending;
    frame_no++;
    g_r3d_tris = g_r3d_batches = 0;
    if (!f) return;
    ge_state_forget();
    tl_entry = 0;
    ScePspFMatrix4 id;
    memset(&id, 0, sizeof id);
    id.x.x = id.y.y = id.z.z = id.w.w = 1;
    sceGuSetMatrix(GU_VIEW, &id);
    sceGuSetMatrix(GU_MODEL, &id);
    ge_model = 2;
    /* depth range from the frame's own w extent (CPU-path vertices and batch boxes) */
    float wmin = 1e30f, wmax = 0;
    for (int i = 0; i < f->nverts; i++) {
        float w = f->verts[i].w;
        if (w < wmin) wmin = w;
        if (w > wmax) wmax = w;
    }
    /* per-frame vertices of lit/translucent lists: the GE reads them from memory */
    if (f->ndyn) sceKernelDcacheWritebackRange(f->dyn, f->ndyn * sizeof(GxDynVert));
    if (f->nidx) sceKernelDcacheWritebackRange(f->idx, f->nidx * sizeof(u16));
    /* batches: w extent of their cluster boxes, from the front end's box tests */
    if (f->nbatches) {
        if (f->bw_min < wmin) wmin = f->bw_min;
        if (f->bw_max > wmax) wmax = f->bw_max;
    }
    /* nothing on screen has w <= 0 (the front end clips or culls it first); if something did, the
     * fallback below would squeeze the whole frame into a few depth steps */
    if (f->zclip_w > 0) { /* the GE clips at the depth range's near end: the DS near plane, as ge_clip_box assumed */
        if (wmin < f->zclip_w * 0.9999f) g_r3d_zclip_closer++;
        if (f->zclip_w < wmin) wmin = f->zclip_w;
    }
    if (wmin <= 0) {
        static int told;
        if (!told++) plat_log("depth range: w %g in the frame (nothing drawn should have w <= 0)\n", wmin);
        wmin = 1;
    }
    if (wmax <= wmin) wmax = wmin * 2;
    if (g_r3d_log) plat_log("depth range: w %g .. %g\n", wmin, wmax);
    {
        float n = wmin * 0.999f, fa = wmax * 1.001f;
        depth_a = (fa + n) / (fa - n);
        depth_b = -2.0f * n * fa / (fa - n);
    }
    proj_is_cpu = 0;
    set_cpu_matrices();
    /* DS viewport -> PSP pixels */
    float vw = (f->vx1 - f->vx0 + 1), vh = (f->vy1 - f->vy0 + 1);
    float cx = ox + (f->vx0 + vw * 0.5f) * sx, cy = oy + (192.0f - (f->vy0 + vh * 0.5f)) * sy;
    sceGuViewport(2048, 2048, 480, 272);
    sceGuSendCommandf(66, vw * 0.5f * sx);
    /* Where the screen's scale is not uniform (the 16:9 race: 1.875 x 1.417), what the game draws
     * through a 4:3 projection (GxPoly.narrow: the countdown, GOAL, the lap numbers, the ceremony,
     * the ending) is drawn at the vertical scale both ways, around the same centre, so it keeps its
     * aspect; the widened race camera's polygons fill the width. Uniform viewports (the menus' scene
     * boxes) are left as they are. */
    float vx_wide = vw * 0.5f * sx, vx_narrow = vw * 0.5f * (sx > sy * 1.01f ? sy : sx);
    int vx_cur = 0; /* 0: the wide x scale is set */
    sceGuSendCommandf(67, -vh * 0.5f * sy);
    sceGuSendCommandf(69, 2048.0f - 240 + cx);
    sceGuSendCommandf(70, 2048.0f - 136 + cy);
    sceGuDepthRange(65535, 0);
    int clip_was = -1; /* (the GE's clip state is left as it was in frames without clipped pieces) */
    clip_on = -1;
    if (f->zclip_w > 0) {
        clip_was = sceGuGetStatus(GU_CLIP_PLANES);
        sceGuDisable(GU_CLIP_PLANES);
        clip_on = 0;
    }
    sceGuEnable(GU_DEPTH_TEST);
    cur_depth_func = -1; /* (the frame's first sends go out whatever the sprites left) */
    depth_func(GU_GEQUAL);
    sceGuDisable(GU_CULL_FACE);
    ge_cull = 0;
    sceGuShadeModel(GU_SMOOTH);
    cur_tex_s[0] = cur_tex_s[1] = cur_tex_s[2] = cur_tex_s[3] = -1;
    tex_st(1, 1, 0, 0);
    int alpha_test = f->disp3dcnt & 4, blend_on = f->disp3dcnt & 8, tex_on = (f->disp3dcnt & 1) && !(g_r3d_exp & 1);
    if (alpha_test) {
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(GU_GREATER, f->alpha_ref * 255 / 31, 0xFF);
    } else {
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(GU_GREATER, 0, 0xFF); /* alpha 0 texels are never drawn on the DS */
    }
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    cur_state_key = ~0u;
    cur_tex = 0;
    fog_frame(f);
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1 && blend_on) {
            sceGuEnable(GU_BLEND);
        } else {
            sceGuDisable(GU_BLEND);
        }
        int i = 0;
        while (i < f->npolys) {
            const GxPoly *p = &f->polys[i];
            int trans = p->translucent;
            if (trans != pass || (p->attr & 0x30) == 0x30) {
                i++;
                continue;
            }
            if (p->narrow != vx_cur) vx_cur = p->narrow, sceGuSendCommandf(66, vx_cur ? vx_narrow : vx_wide);
            if (p->batch) {
                PROF_SCOPE(PROF_R3D_BATCH);
                if (!(g_r3d_exp & 2)) draw_batch(f, p, tex_on);
                PROF_END();
                i++;
                continue;
            }
            if (g_r3d_exp & 4) {
                i++;
                continue;
            }
            PROF_SCOPE(PROF_R3D_CPU);
            set_cpu_matrices();
            ge_switch(GU_CULL_FACE, &ge_cull, 0); /* (as a batch before it may have left them) */
            ge_switch(GU_LIGHTING, &ge_lighting, 0);
            /* batch: consecutive polygons of this pass with the same state */
            int fmt = tex_on ? (p->tex.param >> 26) & 7 : 0;
            u32 skey = (p->tex.param & 0x1FFFFFFF) ^ (p->tex.pltt << 3) ^ ((u32)p->mode << 29) ^ (fmt ? 0 : 0x80000000u);
            int depth_write = !trans || (p->attr & 0x800);
            int j = i, nv = 0;
            while (j < f->npolys) {
                const GxPoly *q = &f->polys[j];
                if (q->batch || q->translucent != pass || (q->attr & 0x30) == 0x30) break;
                int qfmt = tex_on ? (q->tex.param >> 26) & 7 : 0;
                u32 qkey = (q->tex.param & 0x1FFFFFFF) ^ (q->tex.pltt << 3) ^ ((u32)q->mode << 29) ^ (qfmt ? 0 : 0x80000000u);
                int qdw = !q->translucent || (q->attr & 0x800);
                if (qkey != skey || qdw != depth_write || ((q->attr ^ p->attr) & 0xC000) || q->tag != p->tag || q->narrow != p->narrow) break;
                nv += (q->nverts - 2) * 3;
                j++;
            }
            /* state */
            TexEntry *t = fmt ? tex_get_last(p->tex.param, p->tex.pltt, p->tag) : 0;
            if (t) {
                ge_switch(GU_TEXTURE_2D, &ge_tex2d, 1);
                tex_bind(t, p->tex.param);
                tex_func(p->mode == 1 ? GU_TFX_DECAL : GU_TFX_MODULATE);
            } else {
                ge_switch(GU_TEXTURE_2D, &ge_tex2d, 0);
            }
            depth_mask(depth_write ? GU_FALSE : GU_TRUE);
            depth_func((p->attr & 0x4000) ? GU_EQUAL : GU_GEQUAL);
            tex_st(1, 1, 0, 0); /* (a batch before it may have left its texture matrix) */
            fog_set(2, p->attr);
            /* vertices: each polygon as a fan of triangles */
            GeV *v = sceGuGetMemory(nv * sizeof(GeV));
            GeV *o = v;
            float iw_s = t ? 1.0f / t->uw : 0, iw_t = t ? 1.0f / t->uh : 0;
            for (int k = i; k < j; k++) {
                const GxPoly *q = &f->polys[k];
                u32 a = q->alpha ? (u32)q->alpha * 255 / 31 : 255;
                const GxVertex *pv = &f->verts[q->first];
                GeV tmp[10];
                for (int m = 0; m < q->nverts; m++) {
                    const GxVertex *s = &pv[m];
                    int r = (int)s->r, g = (int)s->g, b = (int)s->b;
                    tmp[m].u = s->s * iw_s;
                    tmp[m].v = s->t * iw_t;
                    tmp[m].color = (u32)(r * 255 / 31) | (u32)(g * 255 / 31) << 8 | (u32)(b * 255 / 31) << 16 | a << 24;
                    tmp[m].x = s->x;
                    tmp[m].y = s->y;
                    tmp[m].z = s->w;
                }
                for (int m = 1; m + 1 < q->nverts; m++) {
                    *o++ = tmp[0];
                    *o++ = tmp[m];
                    *o++ = tmp[m + 1];
                }
            }
            sceGuDrawArray(GU_TRIANGLES, VTYPE, nv, 0, v);
            g_r3d_tris += nv / 3;
            g_r3d_batches++;
            i = j;
            PROF_END();
        }
    }
    ge_switch(GU_CULL_FACE, &ge_cull, 0);
    ge_switch(GU_LIGHTING, &ge_lighting, 0);
    set_cpu_matrices();
    sceGuDepthMask(GU_FALSE);
    if (clip_was >= 0) {
        if (clip_was) sceGuEnable(GU_CLIP_PLANES);
        else sceGuDisable(GU_CLIP_PLANES);
    }
    if (cur_tex && cur_tex->nmip) sceGuTexMode(cur_tex->psm, 0, 0, cur_tex->swz), sceGuTexFilter(GU_NEAREST, GU_NEAREST); /* (the 2D has no smaller copies) */
    sceGuDisable(GU_BLEND);
    tex_st(1, 1, 0, 0); /* (the 2D after it draws with the plain texture matrix) */
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_FOG); /* (the 2D after it) */
    sceGuDisable(GU_ALPHA_TEST);
    /* back to the 2D setup */
    sceGuViewport(2048, 2048, 480, 272);
    drew_last = 1;
    if (tex_live_n) {
        plat_log("tex: %u converted on a live menu frame (frame %u, scene %d, %.1f ms)\n", tex_live_n, frame_no, gx_scene(),
                 tex_live_us / 1000.0);
        tex_live_n = tex_live_us = 0;
    }
    /* entries of a texture generation that is gone (the game remapped its texture VRAM: a load) can never
     * be found again (a lookup wants the current generation): freed once the frames in flight are past
     * them, not left to hold their CLUTs and RAM copies until a miss in the same bucket */
    if (tex_swept != tex_gen) {
        int left = 0;
        for (int b = 0; b < TEX_BUCKETS; b++) {
            TexEntry **pp = &tex_hash[b];
            while (*pp) {
                TexEntry *e = *pp;
                if (e->gen != tex_gen && frame_no - e->used >= 3) {
                    *pp = e->next;
                    tex_freed_n++, tex_freed_heap += tex_heap_bytes(e);
                    tex_free(e);
                } else {
                    left += e->gen != tex_gen;
                    pp = &e->next;
                }
            }
        }
        if (!left) tex_swept = tex_gen;
    }
    /* the smooth copies of the race's 3D lettering (made by the precompile behind the fly-over, or where a
     * banner first shows) are kept for the whole race, so a banner coming back is never converted again
     * mid-race (on the Go a conversion is a hitch); given back when the race is left, once unused for 3 frames */
    extern int ui_scene(void);
    int in_race = ui_scene() == 2;
    for (int b = 0; !in_race && b < TEX_BUCKETS; b++) {
        TexEntry **pp = &tex_hash[b];
        while (*pp) {
            if ((*pp)->smooth && frame_no - (*pp)->used >= 3) { /* (one drawn in the last frames may still be in the GE's lists) */
                TexEntry *dead = *pp;
                *pp = dead->next;
                tex_free(dead);
            } else {
                pp = &(*pp)->next;
            }
        }
    }
    /* keep the cache bounded: drop textures unused for 10 seconds when it grows past 12 MB */
    if (tex_bytes > (12u << 20)) {
        for (int b = 0; b < TEX_BUCKETS; b++) {
            TexEntry **pp = &tex_hash[b];
            while (*pp) {
                if (frame_no - (*pp)->used > 600) {
                    TexEntry *dead = *pp;
                    *pp = dead->next;
                    tex_free(dead);
                } else {
                    pp = &(*pp)->next;
                }
            }
        }
    }
}

/* the rear plane: alpha 0 when it is transparent (the layers behind the 3D show) */
u32 r3d_ge_clear_color(void) {
    const GxFrame *f = pending;
    if (!f) return 0xFF000000;
    return c555_to_8888((u16)f->clear_color, ((f->clear_color >> 16) & 31) ? 255 : 0);
}

int r3d_ge_pending_polys(void) { return pending ? pending->npolys : -1; }

/* the texture cache's heap bytes and entries; stale entries freed since the last call (count, heap bytes) */
void r3d_ge_tex_heap(u32 *heap, u32 *entries, u32 *freed, u32 *freed_heap) {
    u32 h = 0, n = 0;
    for (int i = 0; i < TEX_BUCKETS; i++)
        for (const TexEntry *e = tex_hash[i]; e; e = e->next) n++, h += tex_heap_bytes(e);
    *heap = h, *entries = n, *freed = tex_freed_n, *freed_heap = tex_freed_heap;
    tex_freed_n = tex_freed_heap = 0;
}

/* textures the last frame drew with (count, bytes) and the whole cache (bytes) */
void r3d_ge_tex_stats(u32 *used, u32 *used_bytes, u32 *all_bytes) {
    u32 n = 0, b = 0;
    for (int i = 0; i < TEX_BUCKETS; i++)
        for (TexEntry *e = tex_hash[i]; e; e = e->next)
            if (e->used == frame_no) n++, b += e->bytes;
    *used = n, *used_bytes = b, *all_bytes = tex_bytes;
}

/* textures converted since the last call, their time and the worst frame's (us) */
void r3d_ge_conv_stats(u32 *n, u32 *us, u32 *worst_us) {
    *n = conv_n, *us = (u32)conv_us, *worst_us = (u32)conv_worst;
    conv_n = 0, conv_us = conv_worst = 0;
}
