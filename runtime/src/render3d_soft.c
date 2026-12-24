#include <stdlib.h>
/* Software rasterizer for GX polygon lists: the host's view of the 3D layer, used to check the
 * front end against the reference emulator. Not used on the PSP (the GE backend draws there). */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "gx.h"

u16 g_3d_line[192][256];
u8 g_3d_alpha[192][256];
static float zbuf[192][256];
static u8 fogbuf[192][256]; /* the pixel's fog flag (polygon attribute bit 15) */

static inline u16 rgb_mul(int tr, int tg, int tb, int vr, int vg, int vb) {
    int r = ((tr + 1) * (vr + 1) - 1) >> 5, g = ((tg + 1) * (vg + 1) - 1) >> 5, b = ((tb + 1) * (vb + 1) - 1) >> 5;
    return (u16)(r | (g << 5) | (b << 10));
}

/* texel at integer coords -> RGB555 with alpha 0..31 in *a */
static u16 texel(const GxTex *t, int s, int tt, int *a) {
    u32 p = t->param;
    u32 addr = (p & 0xFFFF) << 3;
    int w = 8 << ((p >> 20) & 7), h = 8 << ((p >> 23) & 7);
    int fmt = (p >> 26) & 7;
    /* wrap / clamp / mirror */
    if (p & (1 << 16)) {
        if (p & (1 << 18)) {
            int per = s & (2 * w - 1);
            s = per >= w ? 2 * w - 1 - per : per;
        } else {
            s &= w - 1;
        }
    } else {
        s = s < 0 ? 0 : s >= w ? w - 1 : s;
    }
    if (p & (1 << 17)) {
        if (p & (1 << 19)) {
            int per = tt & (2 * h - 1);
            tt = per >= h ? 2 * h - 1 - per : per;
        } else {
            tt &= h - 1;
        }
    } else {
        tt = tt < 0 ? 0 : tt >= h ? h - 1 : tt;
    }
    u32 pal = t->pltt << (fmt == 2 ? 3 : 4);
    int c0t = (p >> 29) & 1;
    u32 off = (u32)(tt * w + s);
    *a = 31;
    switch (fmt) {
    case 1: { /* A3I5 */
        u8 *d = gx_tex_slot(addr + off);
        if (!d) return 0;
        u8 v = *d;
        u16 *pp = gx_pal_slot(pal + (v & 31) * 2);
        int a3 = v >> 5;
        *a = (a3 << 2) + (a3 >> 1);
        return pp ? *pp & 0x7FFF : 0;
    }
    case 2: { /* 4 colours */
        u8 *d = gx_tex_slot(addr + off / 4);
        if (!d) return 0;
        int i = (*d >> ((off & 3) * 2)) & 3;
        if (c0t && !i) *a = 0;
        u16 *pp = gx_pal_slot(pal + i * 2);
        return pp ? *pp & 0x7FFF : 0;
    }
    case 3: { /* 16 colours */
        u8 *d = gx_tex_slot(addr + off / 2);
        if (!d) return 0;
        int i = (*d >> ((off & 1) * 4)) & 15;
        if (c0t && !i) *a = 0;
        u16 *pp = gx_pal_slot(pal + i * 2);
        return pp ? *pp & 0x7FFF : 0;
    }
    case 4: { /* 256 colours */
        u8 *d = gx_tex_slot(addr + off);
        if (!d) return 0;
        int i = *d;
        if (c0t && !i) *a = 0;
        u16 *pp = gx_pal_slot(pal + i * 2);
        return pp ? *pp & 0x7FFF : 0;
    }
    case 5: { /* 4x4 compressed */
        u32 bx = s >> 2, by = tt >> 2;
        u32 blk = by * (w >> 2) + bx;
        u8 *d = gx_tex_slot(addr + blk * 4);
        if (!d) return 0;
        u32 bits = d[(tt & 3)];
        int i = (bits >> ((s & 3) * 2)) & 3;
        u32 slot1 = 0x20000 + ((addr + blk * 4) & 0x1FFFF) / 2 + ((addr + blk * 4) >= 0x40000 ? 0x10000 : 0);
        u8 *pi = gx_tex_slot(slot1);
        if (!pi) return 0;
        u16 info = (u16)(pi[0] | (pi[1] << 8));
        u32 pb = pal + (info & 0x3FFF) * 4;
        int mode = info >> 14;
        u16 *pp = gx_pal_slot(pb);
        if (!pp) return 0;
        u16 c[4] = {pp[0], pp[1], 0, 0};
        switch (mode) {
        case 0: c[2] = pp[2]; *a = i == 3 ? 0 : 31; break;
        case 1: {
            int r = ((c[0] & 31) + (c[1] & 31)) / 2, g = (((c[0] >> 5) & 31) + ((c[1] >> 5) & 31)) / 2,
                b = (((c[0] >> 10) & 31) + ((c[1] >> 10) & 31)) / 2;
            c[2] = (u16)(r | (g << 5) | (b << 10));
            *a = i == 3 ? 0 : 31;
            break;
        }
        case 2: c[2] = pp[2]; c[3] = pp[3]; break;
        case 3: {
            int r0 = c[0] & 31, g0 = (c[0] >> 5) & 31, b0 = (c[0] >> 10) & 31;
            int r1 = c[1] & 31, g1 = (c[1] >> 5) & 31, b1 = (c[1] >> 10) & 31;
            c[2] = (u16)((r0 * 5 + r1 * 3) / 8 | ((g0 * 5 + g1 * 3) / 8) << 5 | ((b0 * 5 + b1 * 3) / 8) << 10);
            c[3] = (u16)((r0 * 3 + r1 * 5) / 8 | ((g0 * 3 + g1 * 5) / 8) << 5 | ((b0 * 3 + b1 * 5) / 8) << 10);
            break;
        }
        }
        return c[i] & 0x7FFF;
    }
    case 6: { /* A5I3 */
        u8 *d = gx_tex_slot(addr + off);
        if (!d) return 0;
        u8 v = *d;
        u16 *pp = gx_pal_slot(pal + (v & 7) * 2);
        *a = v >> 3;
        return pp ? *pp & 0x7FFF : 0;
    }
    case 7: { /* direct */
        u8 *d = gx_tex_slot(addr + off * 2);
        if (!d) return 0;
        u16 v = (u16)(d[0] | (d[1] << 8));
        *a = (v & 0x8000) ? 31 : 0;
        return v & 0x7FFF;
    }
    }
    return 0x7FFF;
}

typedef struct {
    float sx, sy, z, iw, r, g, b, s, t; /* r,g,b,s,t premultiplied by iw */
} SV;

static void raster_tri(const GxFrame *f, const GxPoly *p, SV *a, SV *b, SV *c, int translucent_pass) {
    float area = (b->sx - a->sx) * (c->sy - a->sy) - (c->sx - a->sx) * (b->sy - a->sy);
    if (area == 0) return;
    int minx = (int)floorf(fminf(a->sx, fminf(b->sx, c->sx))), maxx = (int)ceilf(fmaxf(a->sx, fmaxf(b->sx, c->sx)));
    int miny = (int)floorf(fminf(a->sy, fminf(b->sy, c->sy))), maxy = (int)ceilf(fmaxf(a->sy, fmaxf(b->sy, c->sy)));
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx > 255) maxx = 255;
    if (maxy > 191) maxy = 191;
    int fmt = (p->tex.param >> 26) & 7;
    int textured = fmt && (f->disp3dcnt & 1);
    int alpha_test = f->disp3dcnt & 4, blend = f->disp3dcnt & 8;
    int palpha = p->alpha ? p->alpha : 31;
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            float px = x + 0.5f, py = y + 0.5f;
            float w0 = ((b->sx - px) * (c->sy - py) - (c->sx - px) * (b->sy - py)) / area;
            float w1 = ((c->sx - px) * (a->sy - py) - (a->sx - px) * (c->sy - py)) / area;
            float w2 = 1 - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            /* Z-buffer: z/w is affine on screen; W-buffer: w is not, it comes from the interpolated 1/w */
            float z = (f->swap_param & 2) ? 1.0f / ((a->iw * w0 + b->iw * w1 + c->iw * w2) * 4096.0f)
                                          : a->z * w0 + b->z * w1 + c->z * w2;
            if (p->attr & 0x4000) {
                if (fabsf(z - zbuf[y][x]) > 1e-4f) continue;
            } else if (z >= zbuf[y][x]) {
                continue;
            }
            float iw = a->iw * w0 + b->iw * w1 + c->iw * w2;
            float r = (a->r * w0 + b->r * w1 + c->r * w2) / iw;
            float g = (a->g * w0 + b->g * w1 + c->g * w2) / iw;
            float bl = (a->b * w0 + b->b * w1 + c->b * w2) / iw;
            int vr = (int)r, vg = (int)g, vb = (int)bl;
            vr = vr < 0 ? 0 : vr > 31 ? 31 : vr;
            vg = vg < 0 ? 0 : vg > 31 ? 31 : vg;
            vb = vb < 0 ? 0 : vb > 31 ? 31 : vb;
            u16 col = (u16)(vr | (vg << 5) | (vb << 10));
            int alpha = palpha;
            if (textured) {
                float s = (a->s * w0 + b->s * w1 + c->s * w2) / iw;
                float t = (a->t * w0 + b->t * w1 + c->t * w2) / iw;
                int ta;
                u16 tc = texel(&p->tex, (int)floorf(s), (int)floorf(t), &ta);
                int tr = tc & 31, tg = (tc >> 5) & 31, tb = (tc >> 10) & 31;
                if (p->mode == 1) { /* decal */
                    int r2 = (tr * ta + vr * (31 - ta)) / 31, g2 = (tg * ta + vg * (31 - ta)) / 31, b2 = (tb * ta + vb * (31 - ta)) / 31;
                    col = (u16)(r2 | (g2 << 5) | (b2 << 10));
                } else {
                    col = rgb_mul(tr, tg, tb, vr, vg, vb);
                    alpha = ((ta + 1) * (palpha + 1) - 1) >> 5;
                }
            }
            if (p->mode == 2) { /* toon */
                u16 tn = f->toon[vr];
                if (!textured) col = tn & 0x7FFF;
            }
            if (alpha == 0) continue;
            if (alpha_test && alpha <= f->alpha_ref) continue;
            int is_trans = alpha < 31;
            if (is_trans != translucent_pass && !(translucent_pass && p->translucent)) continue;
            if (is_trans && blend && (g_3d_line[y][x] & 0x8000)) {
                u16 d = g_3d_line[y][x];
                int dr = d & 31, dg = (d >> 5) & 31, db = (d >> 10) & 31;
                int sr = col & 31, sg = (col >> 5) & 31, sb = (col >> 10) & 31;
                int a1 = alpha + 1;
                col = (u16)(((sr * a1 + dr * (32 - a1)) >> 5) | (((sg * a1 + dg * (32 - a1)) >> 5) << 5) |
                            (((sb * a1 + db * (32 - a1)) >> 5) << 10));
                int na = g_3d_alpha[y][x] > alpha ? g_3d_alpha[y][x] : alpha;
                g_3d_alpha[y][x] = (u8)na;
            } else {
                g_3d_alpha[y][x] = (u8)alpha;
            }
            g_3d_line[y][x] = col | 0x8000;
            if (!is_trans || (p->attr & 0x800)) zbuf[y][x] = z;
            /* opaque pixels take the polygon's fog flag, translucent ones keep it only if both have it */
            fogbuf[y][x] = !is_trans ? (u8)((p->attr >> 15) & 1) : (u8)(fogbuf[y][x] & ((p->attr >> 15) & 1));
        }
    }
}

/* a cached display list (what the PSP's GE transforms itself), transformed here on the CPU so the
 * host can check the batch path against the interpreted one */
int g_batch_log;

static void draw_batch_soft(const GxFrame *f, const GxPoly *p, int pass, float vw, float vh) {
    const GxBatch *b = &f->batches[p->first];
    const GxDl *d = b->dl;
    int vis = (p->attr >> 6) & 3;
    float minx = 1e9, maxx = -1e9, miny = 1e9, maxy = -1e9;
    int drawn = 0;
    for (int v = 0; v + 2 < b->count; v += 3) {
        SV sv[3];
        float cx[3], cy[3], cw[3];
        for (int k = 0; k < 3; k++) {
            s16 x, y, z;
            float u = 0, t = 0;
            u32 col;
            int vi = b->ix ? b->ix[v + k] : d->idx[b->first + v + k];
            if (b->dyn) {
                const GxDynVert *dv = &b->dyn[vi - b->vfirst];
                x = dv->x, y = dv->y, z = dv->z, u = dv->u, t = dv->v;
                u32 c = dv->color;
                col = ((c & 0xFF) >> 3) | (((c >> 8) & 0xFF) >> 3) << 5 | (((c >> 16) & 0xFF) >> 3) << 10;
            } else if (b->nbones) { /* skinned: from the list's own vertices */
                const GxDlVert *sv = &d->verts[vi];
                x = sv->x, y = sv->y, z = sv->z;
                u = sv->u * (1.0f / 16.0f), t = sv->v * (1.0f / 16.0f);
                col = d->has_color ? (sv->color & 0x7FFFu) : b->color;
            } else {
                const u8 *q = d->ge + vi * d->ge_stride;
                if (d->has_tex) {
                    float uv[2];
                    memcpy(uv, q, 8);
                    u = uv[0], t = uv[1];
                    q += 8;
                }
                u16 c16 = 0;
                if (d->has_color) {
                    memcpy(&c16, q, 2);
                    q += 2;
                }
                col = d->has_color ? (c16 & 0x7FFFu) : b->color;
                s16 xyz[3];
                memcpy(xyz, q, 6);
                x = xyz[0], y = xyz[1], z = xyz[2];
            }
            const float *wm = b->nbones ? f->bones[b->bone0 + d->verts[vi].bone] : b->world;
            float vv[3];
            for (int j = 0; j < 3; j++)
                vv[j] = (x * wm[j] + y * wm[4 + j] + z * wm[8 + j]) * (1.0f / 4096.0f) + wm[12 + j];
            float c4[4];
            for (int j = 0; j < 4; j++)
                c4[j] = (vv[0] * b->proj[j] + vv[1] * b->proj[4 + j] + vv[2] * b->proj[8 + j]) * (1.0f / 4096.0f) + b->proj[12 + j];
            float w = c4[3] != 0 ? c4[3] : 1e-6f, iw = 1.0f / w;
            cx[k] = c4[0], cy[k] = c4[1], cw[k] = c4[3];
            sv[k].sx = (c4[0] * iw + 1) * vw * 0.5f + f->vx0;
            sv[k].sy = 192 - ((c4[1] * iw + 1) * vh * 0.5f + f->vy0);
            sv[k].z = (f->swap_param & 2) ? w / 4096.0f : (c4[2] * iw);
            sv[k].iw = iw;
            sv[k].r = (col & 31) * iw;
            sv[k].g = ((col >> 5) & 31) * iw;
            sv[k].b = ((col >> 10) & 31) * iw;
            sv[k].s = (u * b->uv_scale[0] + b->uv_off[0]) * iw;
            sv[k].t = (t * b->uv_scale[1] + b->uv_off[1]) * iw;
        }
        float det = cx[0] * (cy[1] * cw[2] - cy[2] * cw[1]) - cy[0] * (cx[1] * cw[2] - cx[2] * cw[1]) +
                    cw[0] * (cx[1] * cy[2] - cx[2] * cy[1]);
        int front = det >= 0;
        if ((front && !(vis & 2)) || (!front && !(vis & 1))) continue;
        for (int k = 0; k < 3; k++) {
            if (sv[k].sx < minx) minx = sv[k].sx;
            if (sv[k].sx > maxx) maxx = sv[k].sx;
            if (sv[k].sy < miny) miny = sv[k].sy;
            if (sv[k].sy > maxy) maxy = sv[k].sy;
        }
        drawn++;
        raster_tri(f, p, &sv[0], &sv[1], &sv[2], pass);
    }
    if (g_batch_log)
        fprintf(stderr, "batch dl %08X first %d count %d dyn %d tex %d col %d nrm %d attr %08X tex %08X: %d tris drawn, screen x %.0f..%.0f y %.0f..%.0f\n",
                d->addr, b->first, b->count, b->dyn != 0, d->has_tex, d->has_color, d->has_normals, p->attr, p->tex.param,
                drawn, minx, maxx, miny, maxy);
}

/* DS fog (DISP3DCNT bit 7), per pixel after the polygons: the depth's upper 15 bits (W-buffer: w; Z-buffer:
 * the 24-bit z) against FOG_OFFSET (0x0400035C), 32 densities (0x04000360, 0..127, 127 meaning 128) each
 * 0x400 >> FOG_SHIFT (DISP3DCNT bits 8-11) of depth apart, linear between them, the first one before
 * the offset and the last one past the table; the colour (0x04000358, alpha in bits 16-20) blended
 * by the density into colour and alpha (bit 6: alpha only) */
static void fog_pass(const GxFrame *f) {
    int shift = (f->disp3dcnt >> 8) & 15, alpha_only = f->disp3dcnt & 0x40;
    u32 step = 0x400u >> shift;
    if (!step) step = 1;
    int fr = f->fog_color & 31, fg = (f->fog_color >> 5) & 31, fb = (f->fog_color >> 10) & 31, fa = (f->fog_color >> 16) & 31;
    for (int y = 0; y < 192; y++)
        for (int x = 0; x < 256; x++) {
            if (!fogbuf[y][x] || !(g_3d_line[y][x] & 0x8000)) continue;
            float z = zbuf[y][x];
            u32 d = (f->swap_param & 2) ? (u32)(z * 8.0f) : (u32)((z * 0x4000 + 0x3FFF) * 0x200) >> 9;
            int dens;
            if (d < f->fog_offset) dens = f->fog_table[0];
            else {
                u32 i = (d - f->fog_offset) / step, fr2 = (d - f->fog_offset) % step;
                if (i >= 31) dens = f->fog_table[31];
                else dens = (int)((f->fog_table[i] * (step - fr2) + f->fog_table[i + 1] * fr2) / step);
            }
            dens &= 0x7F;
            if (dens == 127) dens = 128;
            u16 cpx = g_3d_line[y][x];
            int r = cpx & 31, g = (cpx >> 5) & 31, b = (cpx >> 10) & 31;
            if (!alpha_only) {
                r = (fr * dens + r * (128 - dens)) >> 7;
                g = (fg * dens + g * (128 - dens)) >> 7;
                b = (fb * dens + b * (128 - dens)) >> 7;
                g_3d_line[y][x] = (u16)(r | g << 5 | b << 10 | 0x8000);
            }
            g_3d_alpha[y][x] = (u8)((fa * dens + g_3d_alpha[y][x] * (128 - dens)) >> 7);
        }
}

void r3d_render(const GxFrame *f) {
    u32 cc = f->clear_color;
    u16 clear = (u16)(cc & 0x7FFF);
    int calpha = (cc >> 16) & 31;
    for (int y = 0; y < 192; y++)
        for (int x = 0; x < 256; x++) {
            g_3d_line[y][x] = calpha ? (clear | 0x8000) : 0;
            g_3d_alpha[y][x] = (u8)calpha;
            zbuf[y][x] = 1e30f;
            fogbuf[y][x] = 0;
        }
    float vw = (float)(f->vx1 - f->vx0 + 1), vh = (float)(f->vy1 - f->vy0 + 1);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < f->npolys; i++) {
            const GxPoly *p = &f->polys[i];
            if (pass == 0 && p->translucent && p->alpha != 31) continue;
            if (pass == 1 && !p->translucent) continue;
            if ((p->attr & 0x30) == 0x30) continue; /* shadow polygons: not yet */
            if (p->batch) {
                draw_batch_soft(f, p, pass, vw, vh);
                continue;
            }
            SV sv[10];
            for (int k = 0; k < p->nverts; k++) {
                const GxVertex *v = &f->verts[p->first + k];
                float w = v->w != 0 ? v->w : 1e-6f;
                float iw = 1.0f / w;
                sv[k].sx = (v->x * iw + 1) * vw * 0.5f + f->vx0;
                sv[k].sy = 192 - ((v->y * iw + 1) * vh * 0.5f + f->vy0);
                sv[k].z = (f->swap_param & 2) ? w / 4096.0f : (v->z * iw);
                sv[k].iw = iw;
                sv[k].r = v->r * iw;
                sv[k].g = v->g * iw;
                sv[k].b = v->b * iw;
                sv[k].s = v->s * iw;
                sv[k].t = v->t * iw;
            }
            for (int k = 1; k + 1 < p->nverts; k++) raster_tri(f, p, &sv[0], &sv[k], &sv[k + 1], pass);
        }
    }
    static int nofog = -1;
    if (nofog < 0) nofog = getenv("MKDS_NOFOG") != 0; /* (comparison runs) */
    if ((f->disp3dcnt & 0x80) && !nofog) fog_pass(f);
}
