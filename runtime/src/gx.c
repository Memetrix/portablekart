/* DS 3D geometry engine: command decoding (GXFIFO packed commands and the direct ports), matrix
 * stacks in the hardware's 20.12 fixed point (the game reads matrices and test results back),
 * lighting, polygon assembly, clipping. Complete polygon lists go to the rasterizer backend. */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "gx.h"
#ifndef __psp__
#include <stdio.h>
#include <time.h>
#endif

typedef s32 Mtx[16]; /* row-major 4x4, 20.12; vectors are rows: v' = v * M */

static Mtx proj, pos, vec, tex, clip;
static Mtx proj_stack[1], pos_stack[32], vec_stack[32], tex_stack[1];
static int proj_sp, pos_sp, tex_sp;
static int mtx_mode;
static int stack_error;

/* three lists: the one being built, the one ready at the last swap, and the one a backend may
 * still be drawing from (the PSP draws a frame one VBlank after its swap) */
static GxFrame frames[3];
static int cur;
GxFrame *g_gx_ready;
int g_gx_peak[5]; /* the most a frame used: polygons, CPU vertices, batches, lit vertices, indices */

/* vertex state */
static u32 color_rgb;            /* current vertex colour (15-bit) */
static s16 tex_s, tex_t;         /* 12.4 */
static s16 tex_rs, tex_rt;       /* the last TEXCOORD as sent: texcoord mode 2 adds the normal's product to it */
static s16 normal[3];            /* 1.0.9 -> 12 bits */
static s16 vx, vy, vz;           /* last vertex (4.12), for relative forms */
static u32 poly_attr, poly_attr_pending, tex_param, pltt_base;
static u32 dif_amb, spe_emi, light_vec[4], light_col[4];
static u8 shininess[128];
static int prim_type = -1;
static int nstrip, strip_count;
static u32 viewport = 0xBFFF0000;
static const void *cur_tag; /* the native walk's material (gx_set_tag), cleared by texture commands */

static void gx_set_tag_now(const void *tag) { cur_tag = tag; }

/* --- fixed-point matrix helpers --------------------------------------------------------------- */

static void mtx_identity(s32 *m) {
    memset(m, 0, sizeof(Mtx));
    m[0] = m[5] = m[10] = m[15] = 1 << 12;
}

static void mtx_mul(s32 *out, const s32 *a, const s32 *b) { /* out = a * b */
    Mtx r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            s64 s = 0;
            for (int k = 0; k < 4; k++) s += (s64)a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = (s32)(s >> 12);
        }
    memcpy(out, r, sizeof r);
}

static void update_clip(void);

/* M := N * M where N is 4x3 (fourth column 0,0,0,1): rows < nrows of N are used (3: a 3x3) */
static void mtx_mul43(s32 *m, const s32 *n, int nrows) {
    PROF_SCOPE(PROF_GX_MTX);
    Mtx r;
    memcpy(r, m, sizeof r);
    for (int i = 0; i < nrows; i++) {
        const s32 *ni = &n[i * 4];
        for (int j = 0; j < 4; j++) {
            s64 acc = (s64)ni[0] * m[j] + (s64)ni[1] * m[4 + j] + (s64)ni[2] * m[8 + j];
            if (i == 3) acc += (s64)m[12 + j] << 12;
            r[i * 4 + j] = (s32)(acc >> 12);
        }
    }
    memcpy(m, r, sizeof r);
    PROF_END();
}

static s32 *mode_mtx(void) { return mtx_mode == 0 ? proj : mtx_mode == 3 ? tex : pos; }

/* N = 4x3 or 3x3 multiply in the current mode (with the vector matrix in mode 2) */
static void mult43(const s32 *n, int nrows) {
    mtx_mul43(mode_mtx(), n, nrows);
    if (mtx_mode == 2) mtx_mul43(vec, n, nrows);
    if (mtx_mode < 3) update_clip();
}

static void mult_scale(s32 sx, s32 sy, s32 sz) {
    s32 *m = mode_mtx(); /* scale never touches the vector matrix */
    for (int j = 0; j < 4; j++) {
        m[j] = (s32)(((s64)sx * m[j]) >> 12);
        m[4 + j] = (s32)(((s64)sy * m[4 + j]) >> 12);
        m[8 + j] = (s32)(((s64)sz * m[8 + j]) >> 12);
    }
    if (mtx_mode < 3) update_clip();
}

static void mult_trans_one(s32 *m, s32 tx, s32 ty, s32 tz) {
    for (int j = 0; j < 4; j++)
        m[12 + j] = (s32)((((s64)tx * m[j] + (s64)ty * m[4 + j] + (s64)tz * m[8 + j]) >> 12)) + m[12 + j];
}

static void mult_trans(s32 tx, s32 ty, s32 tz) {
    mult_trans_one(mode_mtx(), tx, ty, tz);
    if (mtx_mode == 2) mult_trans_one(vec, tx, ty, tz);
    if (mtx_mode < 3) update_clip();
}

/* M := N * M for the current mode (and the vector matrix in mode 2) */
static void mult(const s32 *n, int with_vec) {
    if (mtx_mode == 0) mtx_mul(proj, n, proj);
    else if (mtx_mode == 3) mtx_mul(tex, n, tex);
    else {
        mtx_mul(pos, n, pos);
        if (mtx_mode == 2 && with_vec) mtx_mul(vec, n, vec);
    }
    if (mtx_mode < 3) update_clip();
}

static void load(const s32 *n) {
    if (mtx_mode == 0) memcpy(proj, n, sizeof(Mtx));
    else if (mtx_mode == 3) memcpy(tex, n, sizeof(Mtx));
    else {
        memcpy(pos, n, sizeof(Mtx));
        if (mtx_mode == 2) memcpy(vec, n, sizeof(Mtx));
    }
    if (mtx_mode < 3) update_clip();
}

/* --- lighting ---------------------------------------------------------------------------------- */

/* Lighting in float: the vector matrix and light directions are converted when they change. */
static float vecf[9];
static int vec_dirty = 1;
static float lightf[4][3];
static float shinef[128];

static void ensure_vec(void) {
    if (!vec_dirty) return;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) vecf[i * 3 + j] = vec[i * 4 + j] * (1.0f / 4096.0f);
    vec_dirty = 0;
}

static void do_light(void) {
    PROF_SCOPE(PROF_GX_LIGHT);
    ensure_vec();
    float nx = normal[0] * (1.0f / 4096.0f), ny = normal[1] * (1.0f / 4096.0f), nz = normal[2] * (1.0f / 4096.0f);
    float tx = nx * vecf[0] + ny * vecf[3] + nz * vecf[6];
    float ty = nx * vecf[1] + ny * vecf[4] + nz * vecf[7];
    float tz = nx * vecf[2] + ny * vecf[5] + nz * vecf[8];
    int dr = dif_amb & 31, dg = (dif_amb >> 5) & 31, db = (dif_amb >> 10) & 31;
    int ar = (dif_amb >> 16) & 31, ag = (dif_amb >> 21) & 31, ab = (dif_amb >> 26) & 31;
    int sr = spe_emi & 31, sg = (spe_emi >> 5) & 31, sb = (spe_emi >> 10) & 31;
    float r = (float)((spe_emi >> 16) & 31), g = (float)((spe_emi >> 21) & 31), b = (float)((spe_emi >> 26) & 31);
    int use_shine = spe_emi & 0x8000;
    for (int l = 0; l < 4; l++) {
        if (!(poly_attr & (1u << l))) continue;
        float lx = lightf[l][0], ly = lightf[l][1], lz = lightf[l][2];
        float diff = -(lx * tx + ly * ty + lz * tz);
        if (diff < 0) diff = 0;
        if (diff > 1) diff = 1;
        /* half vector with the line of sight (0, 0, -1) */
        float sdot = -(lx * tx + ly * ty + (lz - 1.0f) * tz) * 0.5f;
        if (sdot < 0) sdot = 0;
        if (sdot > 1) sdot = 1;
        float shine = sdot * sdot;
        if (use_shine) shine = shinef[(int)(shine * 127.0f) & 127];
        u32 lc = light_col[l];
        float lr = (float)(lc & 31) * (1.0f / 31.0f), lg = (float)((lc >> 5) & 31) * (1.0f / 31.0f),
              lb = (float)((lc >> 10) & 31) * (1.0f / 31.0f);
        r += (dr * diff + sr * shine + ar) * lr;
        g += (dg * diff + sg * shine + ag) * lg;
        b += (db * diff + sb * shine + ab) * lb;
    }
    int ir = (int)r, ig = (int)g, ib = (int)b;
    if (ir > 31) ir = 31;
    if (ig > 31) ig = 31;
    if (ib > 31) ib = 31;
    color_rgb = (u32)(ir | (ig << 5) | (ib << 10));
    PROF_END();
}

/* --- vertices and polygons ---------------------------------------------------------------------- */

static GxFrame *F(void) { return &frames[cur]; }

static void update_clip(void);

/* clip matrix in float for the vertex path; the exact 20.12 one is kept for the readbacks */
static float clipf[16];
static int clip_dirty = 1;

static void update_clip(void) {
    clip_dirty = 1;
    vec_dirty = 1; /* every vector matrix change also passes here */
}

/* the projection is a 4:3 orthographic one (x scale 3/4 of y scale): 2D-like 3D drawn flat (the race
 * camera's is a perspective widened to 480:272, frame.c, and is not). Only marks the polygons (GxPoly.narrow); proj, clip and their readbacks stay exact. */
static int proj_43(void) {
    s64 a = proj[0] < 0 ? -(s64)proj[0] : proj[0], b = proj[5] < 0 ? -(s64)proj[5] : proj[5];
    s64 d = a * 4 - b * 3;
    /* orthographic only (w does not depend on z): a 4:3 perspective view (the course's fly-over) drawn
     * narrower would leave bars at the sides, the front end having clipped it to the 4:3 frustum */
    if (proj[11] != 0 || proj[15] == 0) return 0;
    return a && b && (d < 0 ? -d : d) * 64 <= b * 3; /* within 1.5% */
}

static u32 clip_gen; /* bumped whenever clipf changes (the VFPU copy for immediate vertices follows it) */
/* (one copy of the 4x4 product: inlined, it was repeated in each of the five callers) */
static void __attribute__((noinline)) clip_rebuild(void) {
    PROF_SCOPE(PROF_GX_MTX);
    mtx_mul(clip, pos, proj);
    for (int i = 0; i < 16; i++) clipf[i] = (float)clip[i];
    clip_dirty = 0;
    clip_gen++;
    PROF_END();
}
static inline void ensure_clip(void) {
    if (clip_dirty) clip_rebuild();
}

/* clip a polygon against one plane of the view volume in homogeneous space */
static int clip_plane(GxVertex *in, int n, GxVertex *out, int axis, float sign) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        GxVertex *a = &in[i], *b = &in[(i + 1) % n];
        float da = a->w - sign * (&a->x)[axis], db = b->w - sign * (&b->x)[axis];
        if (da >= 0) out[m++] = *a;
        if ((da >= 0) != (db >= 0)) {
            float t = da / (da - db);
            GxVertex *o = &out[m++];
            float *pa = (float *)a, *pb = (float *)b, *po = (float *)o;
            for (int k = 0; k < 9; k++) po[k] = pa[k] + (pb[k] - pa[k]) * t;
        }
    }
    return m;
}

u32 g_gx_stat[6]; /* polygons: full, far plane, clipped away, culled, kept, vertices */
int g_gx_log;     /* debug: log this many of the next polygons */

/* A float's bits as a signed integer that orders as the float does: magnitude for f >= 0, minus the
 * magnitude below (so -0.0 and +0.0 both give 0, and key(-f) = -key(f)). Clip-space coordinates are
 * never NaN (finite matrices times 16-bit coordinates), so integer comparisons of keys give exactly
 * the float comparisons, without the FPU's compare-and-branch per test. */
static inline s32 fkey(const float *f) {
    s32 b;
    memcpy(&b, f, 4);
    s32 m = b >> 31;
    return ((b & 0x7FFFFFFF) ^ m) - m;
}

/* outcode bits: x > w, x < -w, y > w, y < -w, z > w (far), z < -w (near) */
static inline u32 outcode(const GxVertex *v) {
    s32 kx = fkey(&v->x), ky = fkey(&v->y), kz = fkey(&v->z), kw = fkey(&v->w), nw = -kw;
    return (u32)(kx > kw) | (u32)(kx < nw) << 1 | (u32)(ky > kw) << 2 | (u32)(ky < nw) << 3 | (u32)(kz > kw) << 4 |
           (u32)(kz < nw) << 5;
}

static GxVertex strip[4];
static u8 strip_oc[4];

/* polygon from vertices v[0..n) of the strip buffer (indices), in drawing order */
static void emit_poly_(const int *idx, int n);

static void emit_poly(const int *idx, int n) {
    PROF_SCOPE(PROF_GX_POLY);
    emit_poly_(idx, n);
    PROF_END();
}

static void emit_poly_v(const GxVertex *const *vp, const u8 *ocs, int n);

static void emit_poly_(const int *idx, int n) {
    const GxVertex *vp[4];
    u8 ocs[4];
    for (int i = 0; i < n; i++) vp[i] = &strip[idx[i]], ocs[i] = strip_oc[idx[i]];
    emit_poly_v(vp, ocs, n);
}


/* The DS draws no translucent pixel over a translucent pixel of the same polygon ID. The race's name
 * tags lean on it: the emblem (a translucent quad) first, then a larger quad of the tag's colour with
 * the same ID and depth, which therefore shows only around the emblem as its frame (py-desmume); drawn
 * whole it covered the emblem (VS start: solid magenta, cyan, yellow boxes). Neither backend keeps a
 * per-pixel ID, so that case is done in geometry: a translucent screen-aligned quad (flat depth) that
 * holds the previous polygon's quad of the same ID becomes the strips around it, its texcoords and
 * colours interpolated across the rectangle. */
static int quad_rect(const GxVertex *v, float r[4], int uv[4][2]) {
    float w = v[0].w;
    if (w <= 0) return 0;
    float eps = w * 1e-4f;
    for (int i = 1; i < 4; i++)
        if (fabsf(v[i].w - w) > eps || fabsf(v[i].z - v[0].z) > eps) return 0;
    r[0] = r[2] = v[0].x, r[1] = r[3] = v[0].y;
    for (int i = 1; i < 4; i++) {
        if (v[i].x < r[0]) r[0] = v[i].x;
        if (v[i].x > r[2]) r[2] = v[i].x;
        if (v[i].y < r[1]) r[1] = v[i].y;
        if (v[i].y > r[3]) r[3] = v[i].y;
    }
    if (r[2] - r[0] <= 0 || r[3] - r[1] <= 0) return 0;
    for (int i = 0; i < 4; i++) { /* each corner on the rectangle's corners: an axis-aligned quad */
        int ux = fabsf(v[i].x - r[0]) <= eps ? 0 : fabsf(v[i].x - r[2]) <= eps ? 1 : -1;
        int uy = fabsf(v[i].y - r[1]) <= eps ? 0 : fabsf(v[i].y - r[3]) <= eps ? 1 : -1;
        if (ux < 0 || uy < 0) return 0;
        uv[i][0] = ux, uv[i][1] = uy;
    }
    return 1;
}
static void __attribute__((noinline)) same_id_overlap(GxFrame *f) { /* (rare: out of the polygon path) */
    if (f->npolys < 2) return;
    GxPoly *p = &f->polys[f->npolys - 1], *q = &f->polys[f->npolys - 2];
    if (!p->translucent || !q->translucent || p->batch || q->batch || p->id != q->id || p->nverts != 4 || q->nverts != 4) return;
    GxVertex *pv = &f->verts[p->first], *qv = &f->verts[q->first];
    float pr[4], qr[4];
    int puv[4][2], quv[4][2];
    if (!quad_rect(pv, pr, puv) || !quad_rect(qv, qr, quv) || fabsf(qv[0].z - pv[0].z) > pv[0].w * 1e-4f || fabsf(qv[0].w - pv[0].w) > pv[0].w * 1e-4f) return;
    float e = pv[0].w * 1e-4f;
    if (!(pr[0] <= qr[0] + e && pr[1] <= qr[1] + e && pr[2] >= qr[2] - e && pr[3] >= qr[3] - e)) return;
    if (f->npolys + 3 > GX_MAX_POLYS || f->nverts + 12 > GX_MAX_VERTS) return;
    GxVertex c[2][2]; /* the corners by (x side, y side) */
    for (int i = 0; i < 4; i++) c[puv[i][0]][puv[i][1]] = pv[i];
    const float strips[4][4] = {{pr[0], pr[1], pr[2], qr[1]}, {pr[0], qr[3], pr[2], pr[3]}, /* below, above */
                                {pr[0], qr[1], qr[0], qr[3]}, {qr[2], qr[1], pr[2], qr[3]}}; /* left, right */
    GxPoly tmpl = *p;
    f->npolys--, f->nverts -= 4; /* the whole quad out, its strips in */
    for (int k = 0; k < 4; k++) {
        const float *r = strips[k];
        if (r[2] - r[0] <= 0 || r[3] - r[1] <= 0) continue;
        GxPoly *np = &f->polys[f->npolys++];
        *np = tmpl;
        np->first = (u16)f->nverts;
        for (int i = 0; i < 4; i++) {
            float x = puv[i][0] ? r[2] : r[0], y = puv[i][1] ? r[3] : r[1];
            float u = (x - pr[0]) / (pr[2] - pr[0]), t = (y - pr[1]) / (pr[3] - pr[1]);
            GxVertex *o = &f->verts[f->nverts++];
#define LERP2(fld) ((c[0][0].fld * (1 - u) + c[1][0].fld * u) * (1 - t) + (c[0][1].fld * (1 - u) + c[1][1].fld * u) * t)
            o->x = x, o->y = y, o->z = pv[0].z, o->w = pv[0].w;
            o->r = LERP2(r), o->g = LERP2(g), o->b = LERP2(b), o->s = LERP2(s), o->t = LERP2(t);
#undef LERP2
        }
    }
}

/* a polygon from vertices vp[0..n) with their outcodes, in drawing order */
static void emit_poly_v(const GxVertex *const *vp, const u8 *ocs, int n) {
    GxFrame *f = F();
    if (f->npolys >= GX_MAX_POLYS || f->nverts + 10 > GX_MAX_VERTS) {
        g_gx_stat[0]++;
        return;
    }
    u32 oc_and = 0x3F, oc_or = 0;
    for (int i = 0; i < n; i++) {
        oc_and &= ocs[i];
        oc_or |= ocs[i];
    }
    if ((oc_or & 16) && !(poly_attr & 0x1000)) { /* crosses the far plane: hidden unless attr bit 12 */
        g_gx_stat[1]++;
        return;
    }
    if (oc_and) { /* entirely outside one plane */
        g_gx_stat[2]++;
        return;
    }
    GxVertex *out = &f->verts[f->nverts];
    int m;
    if (!oc_or) {
        for (int i = 0; i < n; i++) out[i] = *vp[i];
        m = n;
    } else {
        PROF_SCOPE(PROF_GX_CLIP);
        GxVertex a[16], b[16];
        for (int i = 0; i < n; i++) a[i] = *vp[i];
        m = n;
        for (int axis = 0; axis < 3 && m; axis++) {
            if (!(oc_or & (3u << (axis * 2)))) continue;
            m = clip_plane(a, m, b, axis, 1.0f);
            if (m) m = clip_plane(b, m, a, axis, -1.0f);
        }
        PROF_END();
        if (m < 3) {
            g_gx_stat[2]++;
            return;
        }
        if (m > 10) m = 10;
        for (int i = 0; i < m; i++) out[i] = a[i];
    }
    int toon = ((poly_attr >> 4) & 3) == 2 && !(IO16(0x060) & 2);
    if (toon) /* toon shading: each vertex's red picks its colour from the toon table (as cluster_dyn) */
        for (int i = 0; i < m; i++) {
            int r = (int)(out[i].r + 0.5f);
            u16 c = *(const u16 *)&g_io[0x380 + ((r < 0 ? 0 : r > 31 ? 31 : r) * 2)];
            out[i].r = (float)(c & 31), out[i].g = (float)((c >> 5) & 31), out[i].b = (float)((c >> 10) & 31);
        }
    /* winding of the projected polygon from the homogeneous (x, y, w) determinant: no divisions,
     * valid since every vertex now has w > 0 */
    /* (fan of triangles from vertex 0; each determinant is the triangle's projected area times
     * w0*w1*w2 > 0, so the sum of the signs' weights orders like the projected area) */
    const GxVertex *p0 = &out[0];
    float det = 0;
    for (int i = 1; i + 1 < m; i++) {
        const GxVertex *p1 = &out[i], *p2 = &out[i + 1];
        float d = p0->x * (p1->y * p2->w - p2->y * p1->w) - p0->y * (p1->x * p2->w - p2->x * p1->w) +
                  p0->w * (p1->x * p2->y - p2->x * p1->y);
        det += m == 3 ? d : d / (p1->w * p2->w); /* one triangle: only the sign matters */
    }
    int front = det >= 0;
    if (g_gx_log > 0) {
        g_gx_log--;
        plat_log("poly attr %08X n %d det %g v0 %g %g %g %g v1 %g %g %g %g v2 %g %g %g %g\n", poly_attr, m, det, out[0].x,
                 out[0].y, out[0].z, out[0].w, out[1].x, out[1].y, out[1].z, out[1].w, out[2].x, out[2].y, out[2].z, out[2].w);
    }
    if ((front && !(poly_attr & 0x80)) || (!front && !(poly_attr & 0x40))) {
        g_gx_stat[3]++;
        return;
    }
    g_gx_stat[4]++;
    GxPoly *p = &f->polys[f->npolys++];
    p->batch = 0;
    p->narrow = (u8)proj_43();
    p->nverts = (u8)m;
    p->first = (u16)f->nverts;
    p->attr = poly_attr;
    p->alpha = (poly_attr >> 16) & 31;
    p->mode = toon ? 0 : (poly_attr >> 4) & 3; /* (toon colours already applied) */
    p->id = (poly_attr >> 24) & 63;
    p->tex.param = tex_param;
    p->tex.pltt = pltt_base;
    p->tag = cur_tag;
    u32 fmt = (tex_param >> 26) & 7;
    p->translucent = (p->alpha > 0 && p->alpha < 31) || fmt == 1 || fmt == 6;
    f->nverts += m;
    same_id_overlap(f);
}

static const float k_inv16 = 1.0f / 16.0f, k_inv4096 = 1.0f / 4096.0f;

static void add_vertex_(s16 x, s16 y, s16 z);
int g_gx_imm_vfpu; /* immediate vertices through the VFPU (switch mkds_imm_vfpu, or the profile A/B) */
#ifdef __psp__
static void imm_vfpu_xform(s16 x, s16 y, s16 z, float *out);
#endif

static void add_vertex(s16 x, s16 y, s16 z) {
    PROF_SCOPE(PROF_GX_VTX);
    add_vertex_(x, y, z);
    PROF_END();
}

/* shadow polygons (mode 3) are not drawn by either backend yet: skipped before any work */
int g_gx_skip_shadow = 1;
/* Frame pacing (psp/main.c, mode 2): a frame whose picture will not be shown skips its vertex work. The
 * state every command leaves behind (matrices, the last vertex, colours, lights, tests) is kept, so the
 * next frame starts as the DS would; only polygons are not made and cached lists only apply their end state. */
int g_gx_skip_draw;
u32 g_gx_skipped_frames;

static void add_vertex_(s16 x, s16 y, s16 z) {
    vx = x, vy = y, vz = z;
    if (prim_type < 0) return;
    if (g_gx_skip_draw) return;
    if (g_gx_skip_shadow && (poly_attr & 0x30) == 0x30) return;
    ensure_clip();
    float fx = x, fy = y, fz = z;
    GxVertex *v = &strip[nstrip];
#ifdef __psp__
    if (g_gx_imm_vfpu) imm_vfpu_xform(x, y, z, &v->x); /* (profile A/B: the VFPU, as the display lists' CPU path) */
    else
#endif
    {
        v->x = (fx * clipf[0] + fy * clipf[4] + fz * clipf[8]) * k_inv4096 + clipf[12];
        v->y = (fx * clipf[1] + fy * clipf[5] + fz * clipf[9]) * k_inv4096 + clipf[13];
        v->z = (fx * clipf[2] + fy * clipf[6] + fz * clipf[10]) * k_inv4096 + clipf[14];
        v->w = (fx * clipf[3] + fy * clipf[7] + fz * clipf[11]) * k_inv4096 + clipf[15];
    }
    v->r = (float)(color_rgb & 31);
    v->g = (float)((color_rgb >> 5) & 31);
    v->b = (float)((color_rgb >> 10) & 31);
    if ((tex_param >> 30) == 3) { /* texcoords from the vertex through the texture matrix */
        s64 s = ((s64)x * tex[0] + (s64)y * tex[4] + (s64)z * tex[8]) >> 24;
        s64 t = ((s64)x * tex[1] + (s64)y * tex[5] + (s64)z * tex[9]) >> 24;
        v->s = (float)(s32)(s + tex_s) * k_inv16;
        v->t = (float)(s32)(t + tex_t) * k_inv16;
    } else {
        v->s = tex_s * k_inv16;
        v->t = tex_t * k_inv16;
    }
    strip_oc[nstrip] = (u8)outcode(v);
    nstrip++;
    g_gx_stat[5]++;
    switch (prim_type) {
    case 0:
        if (nstrip == 3) {
            static const int i3[3] = {0, 1, 2};
            emit_poly(i3, 3);
            nstrip = 0;
        }
        break;
    case 1:
        if (nstrip == 4) {
            static const int i4[4] = {0, 1, 2, 3};
            emit_poly(i4, 4);
            nstrip = 0;
        }
        break;
    case 2: /* triangle strip: odd triangles reversed */
        if (nstrip == 3) {
            static const int even[3] = {0, 1, 2}, odd[3] = {1, 0, 2};
            emit_poly((strip_count & 1) ? odd : even, 3);
            strip[0] = strip[1];
            strip[1] = strip[2];
            strip_oc[0] = strip_oc[1];
            strip_oc[1] = strip_oc[2];
            nstrip = 2;
            strip_count++;
        }
        break;
    case 3: /* quad strip: v0 v1 v3 v2 */
        if (nstrip == 4) {
            static const int q[4] = {0, 1, 3, 2};
            emit_poly(q, 4);
            strip[0] = strip[2];
            strip[1] = strip[3];
            strip_oc[0] = strip_oc[2];
            strip_oc[1] = strip_oc[3];
            nstrip = 2;
        }
        break;
    }
}

/* --- tests the game reads back ---------------------------------------------------------------- */

static void box_test(const u32 *p) {
    ensure_clip();
    s16 x = (s16)p[0], y = (s16)(p[0] >> 16), z = (s16)p[1];
    s16 w = (s16)(p[1] >> 16), h = (s16)p[2], d = (s16)(p[2] >> 16);
    s64 c[8][4];
    for (int i = 0; i < 8; i++) {
        s32 px = x + ((i & 1) ? w : 0), py = y + ((i & 2) ? h : 0), pz = z + ((i & 4) ? d : 0);
        for (int j = 0; j < 4; j++)
            c[i][j] = ((s64)px * clip[j] + (s64)py * clip[4 + j] + (s64)pz * clip[8 + j] + ((s64)clip[12 + j] << 12)) >> 12;
    }
    /* outside if all corners are beyond the same plane (conservative: boxes near a corner pass) */
    int inside = 1;
    for (int axis = 0; axis < 3 && inside; axis++) {
        int all_hi = 1, all_lo = 1;
        for (int i = 0; i < 8; i++) {
            if (c[i][axis] <= c[i][3]) all_hi = 0;
            if (c[i][axis] >= -c[i][3]) all_lo = 0;
        }
        if (all_hi || all_lo) inside = 0;
    }
    if (inside) IO32(0x600) |= 2;
    else IO32(0x600) &= ~2u;
}

static void pos_test(const u32 *p) {
    ensure_clip();
    s16 x = (s16)p[0], y = (s16)(p[0] >> 16), z = (s16)p[1];
    vx = x, vy = y, vz = z;
    for (int j = 0; j < 4; j++)
        IO32(0x620 + 4 * j) = (u32)(((s64)x * clip[j] + (s64)y * clip[4 + j] + (s64)z * clip[8 + j] + ((s64)clip[12 + j] << 12)) >> 12);
}

static void vec_test(u32 p) {
    s32 n[3] = {((s32)(p << 22)) >> 19, ((s32)(p << 12)) >> 19, ((s32)(p << 2)) >> 19};
    for (int j = 0; j < 3; j++) {
        s32 v = (s32)(((s64)n[0] * vec[j] + (s64)n[1] * vec[4 + j] + (s64)n[2] * vec[8 + j]) >> 12);
        IO16(0x630 + 2 * j) = (u16)(((v << 4) >> 4) & 0xFFFF);
    }
}

/* --- command execution ---------------------------------------------------------------------- */

static const u8 nparams[256] = {
    [0x10] = 1, [0x11] = 0, [0x12] = 1, [0x13] = 1, [0x14] = 1, [0x15] = 0, [0x16] = 16, [0x17] = 12,
    [0x18] = 16, [0x19] = 12, [0x1A] = 9, [0x1B] = 3, [0x1C] = 3, [0x20] = 1, [0x21] = 1, [0x22] = 1,
    [0x23] = 2, [0x24] = 1, [0x25] = 1, [0x26] = 1, [0x27] = 1, [0x28] = 1, [0x29] = 1, [0x2A] = 1,
    [0x2B] = 1, [0x30] = 1, [0x31] = 1, [0x32] = 1, [0x33] = 1, [0x34] = 32, [0x40] = 1, [0x41] = 0,
    [0x50] = 1, [0x60] = 1, [0x70] = 3, [0x71] = 2, [0x72] = 1,
};

static void gx_swap(u32 param);
u32 g_gx_cmds;

u32 g_gx_hist[256];

#ifdef RT_TRACE
/* MKDS_GXSRC=frame: the commands executed that frame, by the guest function that ran last before each */
static int gxsrc_at = -2;
static u32 gxsrc_fn[512], gxsrc_cmd[512], gxsrc_n[512], gxsrc_used;
static void gxsrc_count(u32 cmd) {
    if (gxsrc_at == -2) gxsrc_at = getenv("MKDS_GXSRC") ? atoi(getenv("MKDS_GXSRC")) : -1;
    if (gxsrc_at < 0 || g_frame != (u32)gxsrc_at) return;
    u32 fn = g_trace[(g_trace_i - 1) & 255];
    for (u32 i = 0; i < gxsrc_used; i++)
        if (gxsrc_fn[i] == fn && gxsrc_cmd[i] == cmd) {
            gxsrc_n[i]++;
            return;
        }
    if (gxsrc_used < 512) gxsrc_fn[gxsrc_used] = fn, gxsrc_cmd[gxsrc_used] = cmd, gxsrc_n[gxsrc_used++] = 1;
}
static void gxsrc_report(void) {
    if (gxsrc_at < 0 || g_frame != (u32)gxsrc_at || !gxsrc_used) return;
    for (u32 i = 0; i < gxsrc_used; i++) plat_log("gxsrc %08X cmd %02X x%u\n", gxsrc_fn[i], gxsrc_cmd[i], gxsrc_n[i]);
    gxsrc_used = 0;
}
#else
#define gxsrc_count(c) ((void)0)
#define gxsrc_report() ((void)0)
#endif

#ifdef RT_TRACE
/* MKDS_GXCMDLOG=frame: every command executed that frame with its parameters */
static void cmd_log(u32 cmd, const u32 *p) {
    static int at = -2;
    if (at == -2) at = getenv("MKDS_GXCMDLOG") ? atoi(getenv("MKDS_GXCMDLOG")) : -1;
    if (at < 0 || g_frame != (u32)at) return;
    plat_log("gx %02X", cmd);
    for (int i = 0; i < nparams[cmd & 255]; i++) plat_log(" %08X", p[i]);
    plat_log("\n");
}
#else
#define cmd_log(c, p) ((void)0)
#endif

int g_icinv_every; /* profile A/B: the whole instruction cache invalidated every this many GX commands (0 off) */
u32 g_icinv_n;      /* invalidations done (logged and reset per window) */
#ifdef __psp__
void sceKernelIcacheInvalidateAll(void);
#endif

static void exec(u32 cmd, const u32 *p) {
    g_gx_cmds++;
#ifdef __psp__
    if (UNLIKELY(g_icinv_every)) { /* (a known number of cold refills: the cost of an instruction-cache miss in place) */
        static int k;
        if (++k >= g_icinv_every) k = 0, sceKernelIcacheInvalidateAll(), g_icinv_n++;
    }
#endif
    g_gx_hist[cmd & 255]++;
    gxsrc_count(cmd);
    cmd_log(cmd, p);
    switch (cmd) {
    case 0x10: mtx_mode = p[0] & 3; break;
    case 0x11:
        if (mtx_mode == 0) {
            if (proj_sp >= 1) stack_error = 1;
            memcpy(proj_stack[0], proj, sizeof(Mtx));
            proj_sp = 1;
        } else if (mtx_mode == 3) {
            memcpy(tex_stack[0], tex, sizeof(Mtx));
            tex_sp = 1;
        } else {
            if (pos_sp >= 31) stack_error = 1;
            memcpy(pos_stack[pos_sp & 31], pos, sizeof(Mtx));
            memcpy(vec_stack[pos_sp & 31], vec, sizeof(Mtx));
            pos_sp = (pos_sp + 1) & 63;
        }
        break;
    case 0x12:
        if (mtx_mode == 0) {
            proj_sp = 0;
            memcpy(proj, proj_stack[0], sizeof(Mtx));
        } else if (mtx_mode == 3) {
            tex_sp = 0;
            memcpy(tex, tex_stack[0], sizeof(Mtx));
        } else {
            int n = ((s32)(p[0] << 26)) >> 26;
            pos_sp = (pos_sp - n) & 63;
            if (pos_sp >= 31) stack_error = 1;
            memcpy(pos, pos_stack[pos_sp & 31], sizeof(Mtx));
            memcpy(vec, vec_stack[pos_sp & 31], sizeof(Mtx));
        }
        update_clip();
        break;
    case 0x13:
        if (mtx_mode == 0) memcpy(proj_stack[0], proj, sizeof(Mtx));
        else if (mtx_mode == 3) memcpy(tex_stack[0], tex, sizeof(Mtx));
        else {
            int i = p[0] & 31;
            if (i == 31) stack_error = 1;
            memcpy(pos_stack[i], pos, sizeof(Mtx));
            memcpy(vec_stack[i], vec, sizeof(Mtx));
        }
        break;
    case 0x14:
        if (mtx_mode == 0) memcpy(proj, proj_stack[0], sizeof(Mtx));
        else if (mtx_mode == 3) memcpy(tex, tex_stack[0], sizeof(Mtx));
        else {
            int i = p[0] & 31;
            if (i == 31) stack_error = 1;
            memcpy(pos, pos_stack[i], sizeof(Mtx));
            memcpy(vec, vec_stack[i], sizeof(Mtx));
        }
        update_clip();
        break;
    case 0x15: {
        Mtx m;
        mtx_identity(m);
        load(m);
        break;
    }
    case 0x16: load((const s32 *)p); break;
    case 0x17: {
        Mtx m = {(s32)p[0], (s32)p[1], (s32)p[2], 0, (s32)p[3], (s32)p[4], (s32)p[5], 0,
                 (s32)p[6], (s32)p[7], (s32)p[8], 0, (s32)p[9], (s32)p[10], (s32)p[11], 1 << 12};
        load(m);
        break;
    }
    case 0x18: mult((const s32 *)p, 1); break;
    case 0x19: {
        s32 m[16] = {(s32)p[0], (s32)p[1], (s32)p[2], 0, (s32)p[3], (s32)p[4], (s32)p[5], 0,
                     (s32)p[6], (s32)p[7], (s32)p[8], 0, (s32)p[9], (s32)p[10], (s32)p[11], 0};
        mult43(m, 4);
        break;
    }
    case 0x1A: {
        s32 m[16] = {(s32)p[0], (s32)p[1], (s32)p[2], 0, (s32)p[3], (s32)p[4], (s32)p[5], 0,
                     (s32)p[6], (s32)p[7], (s32)p[8], 0, 0, 0, 0, 0};
        mult43(m, 3);
        break;
    }
    case 0x1B: mult_scale((s32)p[0], (s32)p[1], (s32)p[2]); break;
    case 0x1C: mult_trans((s32)p[0], (s32)p[1], (s32)p[2]); break;
    case 0x20: color_rgb = p[0] & 0x7FFF; break;
    case 0x21:
        normal[0] = (s16)(((s32)(p[0] << 22)) >> 19);
        normal[1] = (s16)(((s32)(p[0] << 12)) >> 19);
        normal[2] = (s16)(((s32)(p[0] << 2)) >> 19);
        if ((tex_param >> 30) == 2) { /* sphere-map style texcoords from the normal */
            /* (S' T') = (S T) + (Nx Ny Nz) * M: the last TEXCOORD's S and T as the offset, not the matrix's
             * fourth row (melonDS, GBATEK); NNS centres an environment map that way, and with the matrix's
             * row (0) the award ceremony's trophies showed the map's corner. The shift is the DS's 21 and 3 more:
             * normal[] is kept with 12 fraction bits here, not the DS's 9 (with 21 the map repeated 8 times over) */
            s32 s = (s32)(((s64)normal[0] * tex[0] + (s64)normal[1] * tex[4] + (s64)normal[2] * tex[8]) >> 24);
            s32 t = (s32)(((s64)normal[0] * tex[1] + (s64)normal[1] * tex[5] + (s64)normal[2] * tex[9]) >> 24);
            tex_s = (s16)(s + tex_rs);
            tex_t = (s16)(t + tex_rt);
        }
        if (poly_attr & 15) do_light();
        break;
    case 0x22:
        tex_s = tex_rs = (s16)p[0];
        tex_t = tex_rt = (s16)(p[0] >> 16);
        if ((tex_param >> 30) == 1) {
            /* (S' T') = (S T 1/16 1/16) * M, S and T in 1/16 texels: the matrix's third and fourth rows
             * count in 1/16 texels too (a 32-texel tire scaled 2x about its far edge, NNS's T offset
             * -512.0, is -32 texels; read as texels, -512, its two halves came out swapped) */
            s32 s = (s32)(((s64)tex_s * tex[0] + (s64)tex_t * tex[4] + (s64)tex[8] + (s64)tex[12]) >> 12);
            s32 t = (s32)(((s64)tex_s * tex[1] + (s64)tex_t * tex[5] + (s64)tex[9] + (s64)tex[13]) >> 12);
            tex_s = (s16)s;
            tex_t = (s16)t;
        }
        break;
    case 0x23: add_vertex((s16)p[0], (s16)(p[0] >> 16), (s16)p[1]); break;
    case 0x24:
        add_vertex((s16)(((s32)(p[0] << 22)) >> 16), (s16)(((s32)(p[0] << 12)) >> 16), (s16)(((s32)(p[0] << 2)) >> 16));
        break;
    case 0x25: add_vertex((s16)p[0], (s16)(p[0] >> 16), vz); break;
    case 0x26: add_vertex((s16)p[0], vy, (s16)(p[0] >> 16)); break;
    case 0x27: add_vertex(vx, (s16)p[0], (s16)(p[0] >> 16)); break;
    case 0x28:
        add_vertex((s16)(vx + (((s32)(p[0] << 22)) >> 22)), (s16)(vy + (((s32)(p[0] << 12)) >> 22)),
                   (s16)(vz + (((s32)(p[0] << 2)) >> 22)));
        break;
    case 0x29: poly_attr_pending = p[0]; break;
    case 0x2A: tex_param = p[0], cur_tag = 0; break;
    case 0x2B: pltt_base = p[0] & 0x1FFF, cur_tag = 0; break;
    case 0x30:
        dif_amb = p[0];
        if (p[0] & 0x8000) color_rgb = p[0] & 0x7FFF;
        break;
    case 0x31: spe_emi = p[0]; break;
    case 0x32: {
        int l = p[0] >> 30;
        s32 v[3] = {((s32)(p[0] << 22)) >> 22, ((s32)(p[0] << 12)) >> 22, ((s32)(p[0] << 2)) >> 22};
        s32 o[3];
        for (int j = 0; j < 3; j++) {
            o[j] = (s32)(((s64)v[0] * vec[j] + (s64)v[1] * vec[4 + j] + (s64)v[2] * vec[8 + j]) >> 12);
            if (o[j] > 511) o[j] = 511;
            if (o[j] < -512) o[j] = -512;
        }
        light_vec[l] = (u32)(o[0] & 0x3FF) | ((u32)(o[1] & 0x3FF) << 10) | ((u32)(o[2] & 0x3FF) << 20);
        for (int j = 0; j < 3; j++) lightf[l][j] = o[j] * (1.0f / 512.0f);
        break;
    }
    case 0x33: light_col[p[0] >> 30] = p[0] & 0x7FFF; break;
    case 0x34:
        for (int i = 0; i < 32; i++)
            for (int k = 0; k < 4; k++) {
                shininess[i * 4 + k] = (u8)(p[i] >> (8 * k));
                shinef[i * 4 + k] = shininess[i * 4 + k] * (1.0f / 255.0f);
            }
        break;
    case 0x40:
#ifdef RT_TRACE
        { /* MKDS_GXBEGIN=frame: the guest functions entered before each immediate-mode BEGIN_VTXS */
            static int at = -2;
            if (at == -2) at = getenv("MKDS_GXBEGIN") ? atoi(getenv("MKDS_GXBEGIN")) : -1;
            if (at >= 0 && g_frame == (u32)at) {
                plat_log("begin prim %u attr %08X tex %08X  last:", p[0] & 3, poly_attr_pending, tex_param);
                for (int i = 8; i > 0; i--) plat_log(" %08X", g_trace[(g_trace_i - i) & 255]);
                plat_log("\n");
            }
        }
#endif
        poly_attr = poly_attr_pending;
        prim_type = p[0] & 3;
        nstrip = 0;
        strip_count = 0;
        break;
    case 0x41: break;
    case 0x50: gx_swap(p[0]); break;
    case 0x60: viewport = p[0]; break;
    case 0x70: box_test(p); break;
    case 0x71: pos_test(p); break;
    case 0x72: vec_test(p[0]); break;
    default: break;
    }
}

/* --- FIFO --------------------------------------------------------------------------------------- */

static u32 pending_cmds;     /* queued command bytes, next one in the low byte */
static int pending_n;
static u32 params[32];
static int nparam, need;     /* parameters collected / needed by the current command */

/* the next queued command: run the ones without parameters at once */
static inline void fifo_advance(void) {
    while (pending_n > 0) {
        u32 cmd = pending_cmds & 0xFF;
        need = nparams[cmd];
        if (need) return;
        exec(cmd, params);
        pending_cmds >>= 8;
        if (--pending_n && pending_cmds == 0) pending_n = 0; /* the rest are NOPs */
    }
}

static inline void fifo_word(u32 v) {
    if (pending_n == 0) {
        if (v == 0) return;
        pending_cmds = v;
        pending_n = 4;
        nparam = 0;
        fifo_advance();
        return;
    }
    params[nparam++] = v;
    if (nparam < need) return;
    exec(pending_cmds & 0xFF, params);
    nparam = 0;
    pending_cmds >>= 8;
    if (--pending_n && pending_cmds == 0) pending_n = 0;
    fifo_advance();
}

static void gx_fifo_write_now(u32 v) {
    PROF_SCOPE(PROF_GX_FIFO);
    fifo_word(v);
    PROF_END();
}

/* Packed commands with all their parameters at once (the native model walk, g3d.c): the same as
 * writing them to the FIFO, without the word-by-word decoding. Words past one packed command's
 * parameters are the next packed command. */
static void gx_packed_now(u32 cmds, const u32 *p, u32 n) {
    PROF_SCOPE(PROF_GX);
    for (;;) {
        if (pending_n != 0) { /* something left a command half-sent: keep the FIFO's order */
            fifo_word(cmds);
            for (u32 i = 0; i < n; i++) fifo_word(p[i]);
            break;
        }
        u32 used = 0, c = cmds;
        int k = 0;
        for (; k < 4 && c; k++, c >>= 8) {
            u32 cmd = c & 0xFF, np = nparams[cmd];
            if (used + np > n) break; /* parameters run out: the rest as the FIFO would take it */
            exec(cmd, p + used);
            used += np;
        }
        if (k < 4 && c) {
            fifo_word(c);
            for (u32 i = used; i < n; i++) fifo_word(p[i]);
            break;
        }
        if (used >= n) break;
        cmds = p[used];
        p += used + 1;
        n -= used + 1;
    }
    PROF_END();
}

/* --- display list cache --------------------------------------------------------------------- *
 *
 * NNS sends each shape of a model as a display list by DMA, the same words every frame. A list made
 * only of vertex commands (BEGIN/END, VTX*, TEXCOORD, COLOR, NORMAL) is decoded once into an
 * object-space triangle list cut into clusters with bounding boxes. Each frame, a cluster entirely
 * outside the view is skipped, one inside the GE's safe range (in front of the near plane, inside
 * the guard band) is drawn by the backend with the hardware transform from the DS position and
 * projection matrices, and one crossing the near plane goes through the CPU vertex path with
 * clipping. Lit or translucent lists get their vertex colours computed here each frame; static
 * lists are drawn straight from the cache. */

int g_gx_hw_transform;
int g_gx_no_dyn; /* debug: lit/translucent clusters through the CPU path */
int g_gx_hw_light; /* lit lists lit by the GE when its model matches (off: colours from the CPU) */
int g_gx_no_split; /* debug: clusters crossing the near plane go to the CPU path whole */
u32 g_gx_lit_why[3]; /* lit lists lit on the CPU because: no normals buffer, shininess table, matrix not a scaled vector matrix */
u32 g_gx_dl_stat[4]; /* clusters or sub-clusters drawn by the GE, culled, on the CPU path; lists not cacheable */
u32 g_gx_dl_why[10]; /* [8]: skinned lists interpreted; lists interpreted because of: texgen/format, shadow, texmtx, pos; lit lists lit by the CPU,
                      * by the GE; interpreted because of toon/highlight, depth-equal */

#define DL_BUCKETS 1024
static GxDl *dl_hash[DL_BUCKETS];
static u32 dl_frame;
static int dl_scene = -1;
static u32 dl_last_g; /* the game frame of the last 3D frame built */
static u32 dl_live_n, dl_live_frame; /* lists compiled on live menu frames (logged once a frame) */

#ifdef __psp__
#include <malloc.h>
extern void sceKernelDcacheWritebackRange(const void *, unsigned);
static void *memalign_cached(size_t a, size_t n) { return memalign(a, n); }
static void dl_flush(const void *p, unsigned n) { sceKernelDcacheWritebackRange(p, n); }
#else
static void *memalign_cached(size_t a, size_t n) { (void)a; return malloc(n); }
static void dl_flush(const void *p, unsigned n) { (void)p, (void)n; }
#endif

/* lists come from model files loaded once: a hash of 32 words spread over the list (and its length)
 * tells them apart without reading every word every frame */
static u32 words_hash(const u32 *w, u32 n) {
    u32 h = 2166136261u ^ n;
    if (n <= 32) {
        for (u32 i = 0; i < n; i++) h = (h ^ w[i]) * 16777619u;
        return h;
    }
    u32 step = n / 32;
    for (u32 i = 0; i < 32; i++) h = (h ^ w[i * step]) * 16777619u;
    return (h ^ w[n - 1]) * 16777619u;
}

static void box_add(float *bmin, float *bmax, const GxDlVert *v) {
    float p[3] = {v->x, v->y, v->z};
    for (int a = 0; a < 3; a++) {
        if (p[a] < bmin[a]) bmin[a] = p[a];
        if (p[a] > bmax[a]) bmax[a] = p[a];
    }
}

/* decode a list in isolation; ok = 0 if it holds anything but vertex commands */
/* (out of line: it runs once per list, and inlined it sat in the middle of dl_try, the per-list path) */
static GxDl *__attribute__((noinline)) dl_compile(u32 addr, const u32 *w, u32 n, u32 hash) {
    GxDl *d = calloc(1, sizeof *d);
    if (!d) return 0;
    d->addr = addr;
    d->nwords = n;
    d->hash = hash;
    int cap = 64;
    d->verts = malloc(sizeof(GxDlVert) * cap);
    if (!d->verts) return d;
    int ok = 1, color_known = 0, tex_known = 0, any_vertex = 0, color_cmds = 0, tex_cmds = 0;
    u16 color = 0;
    s16 ts = 0, tt = 0, px = 0, py = 0, pz = 0;
    s16 nrm[3] = {0, 0, 0};
    int prim = -1, ns = 0, sc = 0;
    int bone = -1;        /* skinned lists: the current matrix slot's index in d->bone_slot */
    int unboned = 0;      /* vertices sent before the first MTX_RESTORE (moved by the incoming matrix) */
    GxDlVert st[4];
    memset(st, 0, sizeof st);
    u32 i = 0;
    while (i < n && ok) {
        u32 packed = w[i++];
        if (!packed) continue;
        for (int k = 0; k < 4 && ok; k++, packed >>= 8) {
            u32 cmd = packed & 0xFF;
            if (!cmd) {
                if (!packed) break;
                continue;
            }
            int np = nparams[cmd];
            if (i + np > n) {
                ok = 0;
                break;
            }
            const u32 *p = &w[i];
            i += np;
            int vtx = 0;
            switch (cmd) {
            case 0x20: color = (u16)(p[0] & 0x7FFF); color_known = 1; color_cmds++; break;
            case 0x21:
                nrm[0] = (s16)(((s32)(p[0] << 22)) >> 19);
                nrm[1] = (s16)(((s32)(p[0] << 12)) >> 19);
                nrm[2] = (s16)(((s32)(p[0] << 2)) >> 19);
                d->has_normals = 1;
                d->end_n_slot = bone >= 0 ? d->bone_slot[bone] : GX_SLOT_CURRENT;
                break;
            case 0x14: { /* MTX_RESTORE: a skinned list (joints' matrices from the stack slots) */
                u32 slot = p[0] & 31;
                int bi = -1;
                for (int k = 0; k < d->nbones; k++)
                    if (d->bone_slot[k] == slot) bi = k;
                if (bi < 0) {
                    if (d->nbones == GX_DL_BONES || slot == 31) {
                        ok = 0;
                        break;
                    }
                    bi = d->nbones++;
                    d->bone_slot[bi] = (u8)slot;
                }
                bone = bi;
                d->skinned = 1;
                d->end_slot = (u8)slot;
                break;
            }
            case 0x22: ts = (s16)p[0]; tt = (s16)(p[0] >> 16); tex_known = 1; tex_cmds++; break;
            case 0x23: px = (s16)p[0]; py = (s16)(p[0] >> 16); pz = (s16)p[1]; vtx = 1; break;
            case 0x24:
                px = (s16)(((s32)(p[0] << 22)) >> 16); py = (s16)(((s32)(p[0] << 12)) >> 16);
                pz = (s16)(((s32)(p[0] << 2)) >> 16); vtx = 1; break;
            case 0x25: px = (s16)p[0]; py = (s16)(p[0] >> 16); vtx = 1; break;
            case 0x26: px = (s16)p[0]; pz = (s16)(p[0] >> 16); vtx = 1; break;
            case 0x27: py = (s16)p[0]; pz = (s16)(p[0] >> 16); vtx = 1; break;
            case 0x28:
                px = (s16)(px + (((s32)(p[0] << 22)) >> 22)); py = (s16)(py + (((s32)(p[0] << 12)) >> 22));
                pz = (s16)(pz + (((s32)(p[0] << 2)) >> 22)); vtx = 1; break;
            case 0x40:
                prim = p[0] & 3; ns = 0; sc = 0;
                if (!any_vertex) d->has_begin = 1;
                break;
            case 0x41: break;
            default:
#ifdef RT_TRACE
                if (cmd == 0x14 && getenv("MKDS_DLSKIN")) { /* (analysis: lists that switch matrices) */
                    static u32 seen[256], nseen;
                    int known = 0;
                    for (u32 q = 0; q < nseen; q++) known |= seen[q] == addr;
                    if (!known && nseen < 256) {
                        seen[nseen++] = addr;
                        u32 slots = 0, restores = 0;
                        for (u32 j = 0; j < n;) { /* count this list's MTX_RESTOREs and slots */
                            u32 pk = w[j++];
                            for (int kk = 0; kk < 4 && pk; kk++, pk >>= 8) {
                                u32 cc = pk & 0xFF;
                                if (cc == 0x14 && j < n) restores++, slots |= 1u << (w[j] & 31);
                                j += nparams[cc];
                            }
                        }
                        plat_log("skinned list %08X: %u words, %u restores, %d slots\n", addr, n, restores,
                                 __builtin_popcount(slots));
                    }
                }
#endif
                ok = 0;
                break; /* matrices, materials, tests: interpreted every time */
            }
            if (!vtx || !ok) continue;
            /* relative vertex forms before the first absolute one depend on the incoming vertex */
            if (!any_vertex && (cmd == 0x25 || cmd == 0x26 || cmd == 0x27 || cmd == 0x28)) ok = 0;
            /* attributes must be either set before the first vertex or never set at all */
            if (!any_vertex) {
                if (color_cmds == 0) color_known = 0;
                if (tex_cmds == 0) tex_known = 0;
                d->has_color = (u8)color_known;
                d->has_tex = (u8)tex_known;
            } else if (color_known != d->has_color || tex_known != d->has_tex) {
                ok = 0;
            }
            if (d->has_normals && !any_vertex && 0) ok = 0;
            any_vertex = 1;
            if (prim < 0) {
                ok = 0;
                continue;
            }
            GxDlVert *o = &st[ns++];
            o->u = ts;
            o->v = tt;
            o->color = color | 0x8000;
            o->x = px;
            o->y = py;
            o->z = pz;
            o->n[0] = nrm[0], o->n[1] = nrm[1], o->n[2] = nrm[2];
            if (bone < 0) { /* before the first MTX_RESTORE: the matrix current when the list is sent */
                if (d->nbones == GX_DL_BONES) {
                    ok = 0;
                    continue;
                }
                unboned = 1;
                bone = d->nbones++;
                d->bone_slot[bone] = GX_SLOT_CURRENT;
            }
            o->bone = (u8)bone;
            o->pad = 0;
            /* unroll the primitive into triangles with the DS's winding */
            GxDlVert tri[6];
            int nt = 0;
            switch (prim) {
            case 0: if (ns == 3) { tri[0] = st[0]; tri[1] = st[1]; tri[2] = st[2]; nt = 3; ns = 0; } break;
            case 1:
                if (ns == 4) {
                    tri[0] = st[0]; tri[1] = st[1]; tri[2] = st[2];
                    tri[3] = st[0]; tri[4] = st[2]; tri[5] = st[3];
                    nt = 6; ns = 0;
                }
                break;
            case 2:
                if (ns == 3) {
                    if (sc & 1) { tri[0] = st[1]; tri[1] = st[0]; tri[2] = st[2]; }
                    else { tri[0] = st[0]; tri[1] = st[1]; tri[2] = st[2]; }
                    nt = 3;
                    st[0] = st[1]; st[1] = st[2]; ns = 2; sc++;
                }
                break;
            case 3:
                if (ns == 4) { /* quad v0 v1 v3 v2 */
                    tri[0] = st[0]; tri[1] = st[1]; tri[2] = st[3];
                    tri[3] = st[0]; tri[4] = st[3]; tri[5] = st[2];
                    nt = 6;
                    st[0] = st[2]; st[1] = st[3]; ns = 2;
                }
                break;
            }
            if (nt) {
                if (d->nverts + nt > cap) {
                    cap *= 2;
                    GxDlVert *nv = realloc(d->verts, sizeof(GxDlVert) * cap);
                    if (!nv) {
                        ok = 0;
                        break;
                    }
                    d->verts = nv;
                }
                memcpy(&d->verts[d->nverts], tri, sizeof(GxDlVert) * nt);
                d->nverts += nt;
            }
        }
    }
    d->ok = ok && d->nverts > 0;
    if (!d->skinned) { /* no MTX_RESTORE after all: every vertex on the incoming matrix */
        d->nbones = 0;
        for (int v = 0; v < d->nverts; v++) d->verts[v].bone = 0;
    }
#ifdef RT_TRACE
    if ((d->nbones || n == 979) && getenv("MKDS_DLSKIN"))
        plat_log("skinned list %08X: %u words, %d bones, unboned %d, ok %d (stopped at word %u of %u), %d vertices\n", addr,
                 n, d->nbones, unboned, d->ok, i, n, d->nverts);
#endif
    d->end_v[0] = px, d->end_v[1] = py, d->end_v[2] = pz;
    d->end_n[0] = nrm[0], d->end_n[1] = nrm[1], d->end_n[2] = nrm[2];
    d->end_prim = prim, d->end_nstrip = ns, d->end_strip_count = sc;
    d->end_color = color;
    d->end_s = ts, d->end_t = tt;
    if (!d->ok) {
        free(d->verts);
        d->verts = 0;
        d->nverts = 0;
        return d;
    }
    /* clusters: runs of triangles in list order (NNS strips are spatially coherent), each with its
     * vertices stored once and the triangles as indices */
    GxDlVert *tris = d->verts;
    int ntv = d->nverts, ntri = ntv / 3;
    d->nclusters = (ntri + CLUSTER_TRIS - 1) / CLUSTER_TRIS;
    d->clusters = malloc(sizeof(GxCluster) * d->nclusters);
    d->verts = malloc(sizeof(GxDlVert) * ntv);
    d->idx = memalign_cached(64, sizeof(u16) * ntv);
    d->nidx = ntv;
    d->nverts = 0;
    if (!d->clusters || !d->verts || !d->idx) {
        plat_log("gx: out of memory for a display list (%d vertices)\n", ntv);
        free(tris);
        d->ok = 0;
        return d;
    }
    for (int a = 0; a < 3; a++) d->bmin[a] = 1e30f, d->bmax[a] = -1e30f;
    for (int c = 0; c < d->nclusters; c++) {
        GxCluster *cl = &d->clusters[c];
        cl->first = c * CLUSTER_TRIS * 3;
        cl->count = (c == d->nclusters - 1) ? ntv - cl->first : CLUSTER_TRIS * 3;
        cl->vfirst = d->nverts;
        u8 slot[256]; /* open hash of this cluster's vertices: local index + 1 */
        memset(slot, 0, sizeof slot);
        for (int a = 0; a < 3; a++) cl->bmin[a] = 1e30f, cl->bmax[a] = -1e30f;
        for (int v = cl->first; v < cl->first + cl->count; v++) {
            const GxDlVert *tv = &tris[v];
            u32 h = (u16)tv->x * 31u + (u16)tv->y * 17u + (u16)tv->z * 7u + (u16)tv->u * 3u + (u16)tv->v + tv->color +
                    (u16)tv->n[0] * 5u + (u16)tv->n[1] * 11u + (u16)tv->n[2] * 13u;
            int local = -1;
            for (u32 k = h & 255;; k = (k + 1) & 255) {
                if (!slot[k]) {
                    local = d->nverts - cl->vfirst;
                    slot[k] = (u8)(local + 1);
                    d->verts[d->nverts++] = *tv;
                    box_add(cl->bmin, cl->bmax, tv);
                    box_add(d->bmin, d->bmax, tv);
                    break;
                }
                if (!memcmp(&d->verts[cl->vfirst + slot[k] - 1], tv, sizeof *tv)) {
                    local = slot[k] - 1;
                    break;
                }
            }
            d->idx[v] = (u16)(cl->vfirst + local);
        }
        cl->vcount = d->nverts - cl->vfirst;
        cl->nsub = (cl->count / 3 + SUB_TRIS - 1) / SUB_TRIS;
        for (int sb = 0; sb < cl->nsub; sb++) {
            float *b = cl->sub[sb];
            b[0] = b[1] = b[2] = 1e30f, b[3] = b[4] = b[5] = -1e30f;
            int s0 = cl->first + sb * SUB_TRIS * 3, s1 = s0 + SUB_TRIS * 3;
            if (s1 > cl->first + cl->count) s1 = cl->first + cl->count;
            for (int v = s0; v < s1; v++) box_add(b, b + 3, &d->verts[d->idx[v]]);
        }
        if (d->nverts > 65535) { /* indices are 16-bit */
            free(tris);
            d->ok = 0;
            return d;
        }
    }
    free(tris);
    d->verts = realloc(d->verts, sizeof(GxDlVert) * d->nverts);
    dl_flush(d->idx, sizeof(u16) * d->nidx);
    /* static GE vertices: only the components the list really has; skinned lists start with one 8-bit
     * weight per bone (128 = 1.0) */
    int wn = d->skinned ? d->nbones : 0, wpad = d->has_tex ? ((wn + 3) & ~3) : ((wn + 1) & ~1);
    int stride = wpad + (d->has_tex ? 8 : 0) + (d->has_color ? 2 : 0) + 6;
    if (d->has_tex) stride = (stride + 3) & ~3;
    d->ge_stride = stride;
    d->ge = memalign_cached(64, (size_t)stride * d->nverts);
    if (!d->ge || !d->clusters) {
        plat_log("gx: out of memory for a display list (%d vertices)\n", d->nverts);
        d->ok = 0;
        return d;
    }
    memset(d->ge, 0, (size_t)stride * d->nverts);
    for (int v = 0; v < d->nverts; v++) {
        const GxDlVert *sv = &d->verts[v];
        u8 *o = d->ge + v * stride;
        if (wn) o[sv->bone] = 128;
        o += wpad;
        if (d->has_tex) {
            float uv[2] = {sv->u * k_inv16, sv->v * k_inv16};
            memcpy(o, uv, 8);
            o += 8;
        }
        if (d->has_color) {
            memcpy(o, &sv->color, 2);
            o += 2;
        }
        s16 xyz[3] = {sv->x, sv->y, sv->z};
        memcpy(o, xyz, 6);
    }
    dl_flush(d->ge, (unsigned)stride * d->nverts);
    if (d->has_normals) {
        int ls = wpad + (d->has_tex ? 20 : 12);
        d->ge_lit_stride = ls;
        d->ge_lit = memalign_cached(64, (size_t)ls * d->nverts);
        if (d->ge_lit) {
            memset(d->ge_lit, 0, (size_t)ls * d->nverts);
            for (int v = 0; v < d->nverts; v++) {
                const GxDlVert *sv = &d->verts[v];
                u8 *o = d->ge_lit + v * ls;
                if (wn) o[sv->bone] = 128;
                o += wpad;
                if (d->has_tex) {
                    float uv[2] = {sv->u * k_inv16, sv->v * k_inv16};
                    memcpy(o, uv, 8);
                    o += 8;
                }
                s16 nv[6];
                for (int a = 0; a < 3; a++) {
                    s32 nn = sv->n[a] * 8;
                    nv[a] = (s16)(nn > 32767 ? 32767 : nn < -32767 ? -32767 : nn);
                }
                nv[3] = sv->x, nv[4] = sv->y, nv[5] = sv->z;
                memcpy(o, nv, 12);
            }
            dl_flush(d->ge_lit, (unsigned)ls * d->nverts);
        }
    }
    return d;
}

/* the GE transforms normals with the position matrix and renormalises them; its lighting matches
 * the DS (normals through the vector matrix) when the position matrix is the vector matrix times a
 * (nearly) uniform scale */
static int vec_matches_pos(void) {
    float pn = 0, vn = 0;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            float a = (float)pos[i * 4 + j], b = (float)vec[i * 4 + j];
            pn += a * a;
            vn += b * b;
        }
    if (vn <= 0 || pn <= 0) return 0;
    /* 5% of the scaled 1.0: the karts carry a ~2% stretch on one axis, which turns a normal by at most
     * a degree or two once the GE renormalises it */
    float sc = sqrtf(pn / vn), tol = 0.05f * 4096.0f * sc;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            float dv = (float)pos[i * 4 + j] - sc * (float)vec[i * 4 + j];
            if (dv > tol || dv < -tol) return 0;
        }
    return 1;
}

static int f_bones_room(int n);

/* the w extent of a skinned list: its box through each of its slots' clip matrices (conservative:
 * every vertex lies in the box and moves with one of them) */
/* MTX_RESTORE of a position-vector slot, as a skinned list does between its vertices */
static void restore_slot(u32 slot) {
    if (slot == GX_SLOT_CURRENT) return; /* (the incoming matrix: still current when the end state is applied) */
    int i = slot & 31;
    memcpy(pos, pos_stack[i], sizeof(Mtx));
    memcpy(vec, vec_stack[i], sizeof(Mtx));
    update_clip();
}

/* vec_matches_pos for a stack slot: the GE lights a skinned vertex with its bone (position) matrix */
static int slot_vec_matches(int i) {
    const s32 *pm = i == GX_SLOT_CURRENT ? pos : pos_stack[i], *vm = i == GX_SLOT_CURRENT ? vec : vec_stack[i];
    float pn = 0, vn = 0;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) {
            float a = (float)pm[r * 4 + c], b = (float)vm[r * 4 + c];
            pn += a * a;
            vn += b * b;
        }
    if (vn <= 0 || pn <= 0) return 0;
    float sc = sqrtf(pn / vn), tol = 0.05f * 4096.0f * sc;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) {
            float dv = (float)pm[r * 4 + c] - sc * (float)vm[r * 4 + c];
            if (dv > tol || dv < -tol) return 0;
        }
    return 1;
}

/* The cached list at addr if its words are still the ones it was compiled from: sampled by a hash,
 * which for a large list costs a cache miss per sampled word. A model's shape (owner set, from the
 * native walk) is checked once: the model's own registration (assets.c, by address and header
 * signature) vouches for it afterwards. */
static GxDl *dl_get(u32 addr, const u32 *w, u32 n, const void *owner) {
    u32 b = ((addr >> 2) ^ n) & (DL_BUCKETS - 1);
    if (owner)
        for (GxDl *d = dl_hash[b]; d; d = d->next)
            if (d->addr == addr && d->nwords == n && d->owner == owner) {
                d->used = dl_frame, d->used_scene = (s8)dl_scene;
                return d;
            }
    u32 h = words_hash(w, n);
    for (GxDl *d = dl_hash[b]; d; d = d->next)
        if (d->addr == addr && d->nwords == n && d->hash == h) {
            d->used = dl_frame, d->used_scene = (s8)dl_scene;
            d->owner = owner;
            return d;
        }
#ifndef __psp__
    static int tm = -1;
    if (tm < 0) tm = getenv("MKDS_DLTIME") != 0;
    clock_t t0 = tm ? clock() : 0;
#endif
    GxDl *d = dl_compile(addr, w, n, h);
#ifndef __psp__
    if (tm) {
        static u32 fr, cnt;
        static double ms;
        if (fr != g_frame) {
            if (cnt) fprintf(stderr, "dltime f%u: %u lists compiled, %.1f ms\n", fr, cnt, ms);
            fr = g_frame, cnt = 0, ms = 0;
        }
        cnt++, ms += (clock() - t0) * 1000.0 / CLOCKS_PER_SEC;
    }
#endif
    if (!d) return 0;
    d->used = dl_frame, d->used_scene = (s8)dl_scene;
    d->owner = owner;
    d->next = dl_hash[b];
    dl_hash[b] = d;
    if ((dl_scene == 0 || dl_scene == 1) && gx_screen_live()) dl_live_n++, dl_live_frame = g_frame;
    return d;
}

int gx_scene(void) { return (s16)rd16(0x021653BAu); }

int gx_screen_live(void) {
    for (int e = 0; e < 2; e++) {
        u16 mb = IO16(e * 0x1000 + 0x6C);
        int mode = mb >> 14;
        if ((mode == 1 || mode == 2) && (mb & 31)) return 0;
    }
    return 1;
}

static u32 dl_size(const GxDl *d) {
    return (u32)(sizeof *d + sizeof(GxDlVert) * (u32)d->nverts + sizeof(u16) * (u32)d->nidx + sizeof(GxCluster) * (u32)d->nclusters +
                 (u32)d->ge_stride * (u32)d->nverts * (d->ge != 0) + (u32)d->ge_lit_stride * (u32)d->nverts * (d->ge_lit != 0));
}

void gx_dl_stats(u32 *lists, u32 *bytes) {
    u32 n = 0, b = 0;
    for (int i = 0; i < DL_BUCKETS; i++)
        for (const GxDl *d = dl_hash[i]; d; d = d->next) n++, b += dl_size(d);
    *lists = n, *bytes = b;
}

/* A race's lists are let go once the game is in another scene: the next course or the menus' models
 * are new data at other addresses, so a kept list would only hold the heap (the Go's grew by ~1 MB a
 * few races into a session). Two frames into the new scene, inside its fade (gx_tick: every game frame,
 * 3D or not); a list drawn in the last three 3D frames stays while 3D frames are still being built. */
void gx_tick(void) {
    static int trim_pending;
    static u32 trim_from;
    int sc = gx_scene();
    if (sc != dl_scene) dl_scene = sc, trim_pending = 1, trim_from = g_frame;
    if (dl_live_n && dl_live_frame != g_frame) {
        plat_log("gx: %u lists compiled on a live menu frame (frame %u, scene %d)\n", dl_live_n, dl_live_frame, sc);
        dl_live_n = 0;
    }
    if (!trim_pending || g_frame - trim_from < 2) return;
    trim_pending = 0;
    if (sc == 2) return;
    /* (a scene without 3D builds no frames: then nothing in flight can hold a list) */
    int idle = g_frame - dl_last_g >= 3;
    u32 n = 0, bytes = 0;
    for (int i = 0; i < DL_BUCKETS; i++) {
        GxDl **pp = &dl_hash[i];
        while (*pp) {
            GxDl *d = *pp;
            if (d->used_scene == 2 && (idle || dl_frame - d->used >= 3)) {
                *pp = d->next;
                bytes += dl_size(d), n++;
                free(d->verts), free(d->idx), free(d->clusters), free(d->ge), free(d->ge_lit), free(d);
            } else {
                pp = &d->next;
            }
        }
    }
    if (n) plat_log("gx: %u race lists let go (%u KB) at frame %u, scene %d\n", n, bytes >> 10, g_frame, sc);
}

/* the front-end state a list leaves behind, when it was not interpreted */
static void restore_slot(u32 slot); /* MTX_RESTORE in position-vector mode */

static void dl_apply_end_state(const GxDl *d, u32 attr) {
    poly_attr = attr;
    if (d->has_color) color_rgb = d->end_color;
    if (d->has_tex) {
        tex_s = tex_rs = d->end_s;
        tex_t = tex_rt = d->end_t;
    }
    if (d->has_normals) {
        normal[0] = d->end_n[0], normal[1] = d->end_n[1], normal[2] = d->end_n[2];
        if (d->skinned) restore_slot(d->end_n_slot); /* (its colour came from that slot's vector matrix) */
        if (attr & 15) do_light(); /* the last NORMAL left this colour */
    }
    if (d->skinned) restore_slot(d->end_slot);
    vx = d->end_v[0], vy = d->end_v[1], vz = d->end_v[2];
    prim_type = d->end_prim;
    nstrip = 0; /* strips do not continue across lists in NNS models */
    strip_count = d->end_strip_count;
}

/* lighting set up once per list: material and light terms folded into per-light colours */
static struct {
    int nlights;
    float dir[4][3];          /* light direction */
    float dif[4][3], spe[4][3], amb[3], emi[3];
    int use_shine;
} L;

static void dl_light_setup(u32 attr) {
    ensure_vec();
    float dr = dif_amb & 31, dg = (dif_amb >> 5) & 31, db = (dif_amb >> 10) & 31;
    float ar = (dif_amb >> 16) & 31, ag = (dif_amb >> 21) & 31, ab = (dif_amb >> 26) & 31;
    float sr = spe_emi & 31, sg = (spe_emi >> 5) & 31, sb = (spe_emi >> 10) & 31;
    L.emi[0] = (spe_emi >> 16) & 31, L.emi[1] = (spe_emi >> 21) & 31, L.emi[2] = (spe_emi >> 26) & 31;
    L.amb[0] = L.amb[1] = L.amb[2] = 0;
    L.use_shine = spe_emi & 0x8000;
    L.nlights = 0;
    for (int l = 0; l < 4; l++) {
        if (!(attr & (1u << l))) continue;
        int k = L.nlights++;
        u32 lc = light_col[l];
        float lr = (float)(lc & 31) * (1.0f / 31.0f), lg = (float)((lc >> 5) & 31) * (1.0f / 31.0f),
              lb = (float)((lc >> 10) & 31) * (1.0f / 31.0f);
        memcpy(L.dir[k], lightf[l], sizeof L.dir[k]);
        L.dif[k][0] = dr * lr, L.dif[k][1] = dg * lg, L.dif[k][2] = db * lb;
        L.spe[k][0] = sr * lr, L.spe[k][1] = sg * lg, L.spe[k][2] = sb * lb;
        L.amb[0] += ar * lr, L.amb[1] += ag * lg, L.amb[2] += ab * lb;
    }
}

/* same model as do_light, for a cached normal */
static u32 dl_light(const s16 *n) {
    float nx = n[0] * (1.0f / 4096.0f), ny = n[1] * (1.0f / 4096.0f), nz = n[2] * (1.0f / 4096.0f);
    float tx = nx * vecf[0] + ny * vecf[3] + nz * vecf[6];
    float ty = nx * vecf[1] + ny * vecf[4] + nz * vecf[7];
    float tz = nx * vecf[2] + ny * vecf[5] + nz * vecf[8];
    float r = L.emi[0] + L.amb[0], g = L.emi[1] + L.amb[1], b = L.emi[2] + L.amb[2];
    for (int k = 0; k < L.nlights; k++) {
        const float *d = L.dir[k];
        float dot = d[0] * tx + d[1] * ty + d[2] * tz;
        float diff = -dot;
        diff = diff < 0 ? 0 : diff > 1 ? 1 : diff;
        float sdot = -(dot - tz) * 0.5f;
        sdot = sdot < 0 ? 0 : sdot > 1 ? 1 : sdot;
        float shine = sdot * sdot;
        if (L.use_shine) shine = shinef[(int)(shine * 127.0f) & 127];
        r += L.dif[k][0] * diff + L.spe[k][0] * shine;
        g += L.dif[k][1] * diff + L.spe[k][1] * shine;
        b += L.dif[k][2] * diff + L.spe[k][2] * shine;
    }
    int ir = (int)r, ig = (int)g, ib = (int)b;
    if (ir > 31) ir = 31;
    if (ig > 31) ig = 31;
    if (ib > 31) ib = 31;
    return (u32)(ir | (ig << 5) | (ib << 10));
}

/* colour of a cached vertex under the current state (dl_light_setup done for lit lists) */
static u32 dl_vertex_color(const GxDl *d, const GxDlVert *v, int lit, u32 base) {
    if (lit) return dl_light(v->n);
    return d->has_color ? (u32)(v->color & 0x7FFF) : base;
}

/* texcoords of a cached vertex (texels), modes 0 and 1 */
static void dl_vertex_uv(const GxDlVert *v, int texmode, float *s, float *t) {
    if (texmode == 1) {
        s32 ss = (s32)(((s64)v->u * tex[0] + (s64)v->v * tex[4] + (s64)tex[8] + (s64)tex[12]) >> 12); /* (as TEXCOORD) */
        s32 tt = (s32)(((s64)v->u * tex[1] + (s64)v->v * tex[5] + (s64)tex[9] + (s64)tex[13]) >> 12);
        *s = (float)(s16)ss * k_inv16;
        *t = (float)(s16)tt * k_inv16;
    } else {
        *s = v->u * k_inv16;
        *t = v->v * k_inv16;
    }
}

/* A box (raw 4.12 model units) against the view volume: 0 outside (every corner beyond one plane),
 * 1 drawable by the GE as it is, 2 crossing the near or far plane or the guard band, which takes
 * the CPU path with clipping. Also the w extent of its corners.
 * Every test is a linear function of clip space, so over the box it ranges over its value at the
 * centre plus or minus the sum of its magnitudes along the three half-extents: no corners. */
u32 g_gx_box_why[5]; /* boxes for the CPU path: w <= 0, far plane, near plane, guard band x, guard band y */

static int box_class_m(const float *clipf, const float *bmin, const float *bmax, float *wlo, float *whi) {
    float mx = (bmin[0] + bmax[0]) * 0.5f, my = (bmin[1] + bmax[1]) * 0.5f, mz = (bmin[2] + bmax[2]) * 0.5f;
    float hx = (bmax[0] - bmin[0]) * (0.5f / 4096.0f), hy = (bmax[1] - bmin[1]) * (0.5f / 4096.0f),
          hz = (bmax[2] - bmin[2]) * (0.5f / 4096.0f);
    float C[4], X[4], Y[4], Z[4];
    for (int j = 0; j < 4; j++) {
        C[j] = (mx * clipf[j] + my * clipf[4 + j] + mz * clipf[8 + j]) * k_inv4096 + clipf[12 + j];
        X[j] = hx * clipf[j];
        Y[j] = hy * clipf[4 + j];
        Z[j] = hz * clipf[8 + j];
    }
    float rw = fabsf(X[3]) + fabsf(Y[3]) + fabsf(Z[3]);
    *wlo = C[3] - rw, *whi = C[3] + rw;
    /* p = s*coord - w for coord x, y, z and s = +-1: the box is outside when p > 0 at every corner */
    for (int a = 0; a < 3; a++) {
        float r = fabsf(X[a] - X[3]) + fabsf(Y[a] - Y[3]) + fabsf(Z[a] - Z[3]);
        if (C[a] - C[3] - r > 0) return 0;
        r = fabsf(-X[a] - X[3]) + fabsf(-Y[a] - Y[3]) + fabsf(-Z[a] - Z[3]);
        if (-C[a] - C[3] - r > 0) return 0;
    }
    /* the GE takes it when every corner has w > 0, z within +-w and x, y within +-8w (guard band) */
    if (C[3] - rw <= 0) return g_gx_box_why[0]++, 2;
    if (C[2] - C[3] + fabsf(X[2] - X[3]) + fabsf(Y[2] - Y[3]) + fabsf(Z[2] - Z[3]) > 0) return g_gx_box_why[1]++, 2;
    if (-C[2] - C[3] + fabsf(-X[2] - X[3]) + fabsf(-Y[2] - Y[3]) + fabsf(-Z[2] - Z[3]) > 0) return g_gx_box_why[2]++, 2;
    for (int a = 0; a < 2; a++) {
        float w8 = 8 * C[3], x8 = 8 * X[3], y8 = 8 * Y[3], z8 = 8 * Z[3];
        if (C[a] - w8 + fabsf(X[a] - x8) + fabsf(Y[a] - y8) + fabsf(Z[a] - z8) > 0) return g_gx_box_why[3 + a]++, 2;
        if (-C[a] - w8 + fabsf(-X[a] - x8) + fabsf(-Y[a] - y8) + fabsf(-Z[a] - z8) > 0) return g_gx_box_why[3 + a]++, 2;
    }
    return 1;
}

static int box_class(const float *bmin, const float *bmax, float *wlo, float *whi) {
    return box_class_m(clipf, bmin, bmax, wlo, whi);
}

/* A skinned list against the view: its bind-pose box through every bone's matrix (each vertex moves
 * with one bone, so the boxes hold every vertex). 0 when every box is outside, 1 when every box the
 * view sees is safe for the GE (with their w extent), 2 when one crosses the near or far plane or
 * the guard band: the GE cannot clip it, and a list behind the camera would put w <= 0 into the
 * frame's depth range (the whole frame's depth then collapses: walls lose to what is drawn after). */
static int skinned_class(const GxDl *d, float *wlo, float *whi) {
    float lo = 1e30f, hi = -1e30f;
    int seen = 0;
    for (int k = 0; k < d->nbones; k++) {
        const s32 *m = d->bone_slot[k] == GX_SLOT_CURRENT ? pos : pos_stack[d->bone_slot[k]];
        float c[16]; /* bone * proj, in clipf's units */
        for (int r = 0; r < 4; r++)
            for (int j = 0; j < 4; j++) {
                float acc = 0;
                for (int q = 0; q < 4; q++) acc += (float)m[r * 4 + q] * (float)proj[q * 4 + j];
                c[r * 4 + j] = acc * k_inv4096;
            }
        float bl, bh;
        int cls = box_class_m(c, d->bmin, d->bmax, &bl, &bh);
        if (cls == 2) return 2;
        if (cls == 0) continue;
        seen = 1;
        if (bl < lo) lo = bl;
        if (bh > hi) hi = bh;
    }
    *wlo = lo, *whi = hi;
    return seen;
}

/* the CPU path's view of a cluster's vertices, transformed (and lit) on first use */
/* (one entry per vertex: its position, outcode, flags and stamp share a cache line or two) */
typedef struct {
    GxVertex v;
    u32 mark;      /* == tv_stamp: transformed for this cluster */
    u8 oc, safe;   /* outcode; the GE can take it as it is */
    u8 attr;       /* colour and texcoords filled in (the CPU path's triangles) */
} TVert;
static TVert tvs[CLUSTER_TRIS * 3];
static u32 tv_stamp;

#ifdef __psp__
/* The VFPU transforms the CPU path's vertices: the clip matrix sits in M000 (its rows loaded with lv.q
 * C000-C030, rows 0-2 prescaled by 1/4096), loaded at the start of each dl_tris_cpu call since
 * every guest thread has its own VFPU registers. */
static float __attribute__((aligned(16))) vclip[16];

static u32 vclip_gen = ~0u;
static void vfpu_clip_load(void) {
    if (vclip_gen != clip_gen) { /* (the prescaled copy is rebuilt only when clipf changed) */
        for (int i = 0; i < 12; i++) vclip[i] = clipf[i] * k_inv4096;
        for (int i = 12; i < 16; i++) vclip[i] = clipf[i];
        vclip_gen = clip_gen;
    }
    __asm__ volatile("lv.q C000, 0(%0)\n\tlv.q C010, 16(%0)\n\tlv.q C020, 32(%0)\n\tlv.q C030, 48(%0)\n"
                     : : "r"(vclip) : "memory");
}

/* (x, y, z, 1) through M000 into out[0..3] (4-byte aligned is enough: scalar stores) */
static inline void vfpu_clip_xform(s32 x, s32 y, s32 z, float *out) {
    __asm__ volatile("mtv %1, S200\n\t"
                     "mtv %2, S201\n\t"
                     "mtv %3, S202\n\t"
                     "vi2f.t C200, C200, 0\n\t"
                     "vone.s S203\n\t"
                     "vtfm4.q C210, E000, C200\n\t"
                     "sv.s S210, 0(%0)\n\t"
                     "sv.s S211, 4(%0)\n\t"
                     "sv.s S212, 8(%0)\n\t"
                     "sv.s S213, 12(%0)\n\t"
                     : : "r"(out), "r"(x), "r"(y), "r"(z) : "memory");
}

/* an immediate vertex through the VFPU: the matrix (vclip, rebuilt when clipf changed) loaded each time,
 * since other code may use those registers between two vertices */
static void imm_vfpu_xform(s16 x, s16 y, s16 z, float *out) {
    if (vclip_gen != clip_gen) {
        for (int i = 0; i < 12; i++) vclip[i] = clipf[i] * k_inv4096;
        for (int i = 12; i < 16; i++) vclip[i] = clipf[i];
        vclip_gen = clip_gen;
    }
    __asm__ volatile("lv.q C000, 0(%0)\n\tlv.q C010, 16(%0)\n\tlv.q C020, 32(%0)\n\tlv.q C030, 48(%0)\n"
                     : : "r"(vclip) : "memory");
    vfpu_clip_xform(x, y, z, out);
}

/* startup check: the VFPU path against the scalar one on a test matrix */
void gx_vfpu_selftest(void) {
    float save[16];
    memcpy(save, clipf, sizeof save);
    for (int i = 0; i < 16; i++) clipf[i] = (float)(i * 37 % 11 - 5) * 512.0f + (i == 15 ? 4096.0f : 0);
    vclip_gen = ~0u; /* (load the test matrix) */
    vfpu_clip_load();
    float worst = 0;
    s32 pts[3][3] = {{4096, 0, 0}, {0, -2048, 1000}, {123, 4567, -890}};
    for (int k = 0; k < 3; k++) {
        float o[4], r[4];
        vfpu_clip_xform(pts[k][0], pts[k][1], pts[k][2], o);
        for (int j = 0; j < 4; j++) {
            r[j] = (pts[k][0] * clipf[j] + pts[k][1] * clipf[4 + j] + pts[k][2] * clipf[8 + j]) * k_inv4096 + clipf[12 + j];
            float e = o[j] - r[j];
            if (e < 0) e = -e;
            if (e > worst) worst = e;
        }
        plat_log("vfpu test %d: %g %g %g %g vs %g %g %g %g\n", k, o[0], o[1], o[2], o[3], r[0], r[1], r[2], r[3]);
    }
    plat_log("vfpu self-test: worst difference %g\n", worst);
    memcpy(clipf, save, sizeof save);
    vclip_gen = ~0u; /* (vclip held the test matrix) */
}
#endif

/* clip-space position and outcode of a cached vertex; safe: the GE can take it as it is (in front of
 * the near plane, short of the far one, inside the guard band) */
static inline void dl_vertex_pos(const GxDlVert *sv, GxVertex *o, u8 *oc, u8 *safe) {
#ifdef __psp__
    vfpu_clip_xform(sv->x, sv->y, sv->z, &o->x);
#else
    float fx = sv->x, fy = sv->y, fz = sv->z;
    o->x = (fx * clipf[0] + fy * clipf[4] + fz * clipf[8]) * k_inv4096 + clipf[12];
    o->y = (fx * clipf[1] + fy * clipf[5] + fz * clipf[9]) * k_inv4096 + clipf[13];
    o->z = (fx * clipf[2] + fy * clipf[6] + fz * clipf[10]) * k_inv4096 + clipf[14];
    o->w = (fx * clipf[3] + fy * clipf[7] + fz * clipf[11]) * k_inv4096 + clipf[15];
#endif
    u32 c = outcode(o);
    *oc = (u8)c;
    /* w > 0, z within +-w (no z bit), x and y within +-8w: within +-w (no x, y bit) already is, w being > 0 */
    s32 wb;
    memcpy(&wb, &o->w, 4); /* (w > 0: its bits as a positive integer; -0.0 is negative) */
    int s = !(c & 0x30) && wb > 0;
    if (s && (c & 15)) {
        float w8 = 8 * o->w;
        s = o->x <= w8 && o->x >= -w8 && o->y <= w8 && o->y >= -w8;
    }
    *safe = (u8)s;
}

/* colour and texcoords of a cached vertex for the CPU path */
static inline void dl_vertex_attr(const GxDl *d, const GxDlVert *sv, int lit, int texmode, u32 base, GxVertex *o) {
    u32 c = dl_vertex_color(d, sv, lit, base);
    o->r = (float)(c & 31);
    o->g = (float)((c >> 5) & 31);
    o->b = (float)((c >> 10) & 31);
    dl_vertex_uv(sv, texmode, &o->s, &o->t);
}

u32 g_gx_tri_why[4]; /* triangles of clusters near the camera, not outside the view: crossing the near plane,
                      * the far plane, the guard band (these three clipped on the CPU), drawn by the GE */

/* per-frame colours of a cluster's vertices for a dynamic batch (NULL when the frame is full) */
/* toon shading (polygon mode 2, DISP3DCNT bit 1 clear): the vertex colour's red picks the colour from
 * the toon table (0x04000380, 32 entries), which the texture then modulates. The star's rainbow is the
 * game rewriting that table every frame: the vertex colours go through it here, on the CPU, and the
 * list stays on the GE (it used to fall to the CPU path, which drew the raw, near-black colours). */
static int dl_toon;
static GxDynVert *cluster_dyn(GxFrame *f, const GxDl *d, const GxCluster *cl, int lit, u32 base, int alpha) {
    if (f->ndyn + cl->vcount > GX_MAX_DYN) return 0;
    PROF_SCOPE(PROF_GX_LIGHT);
    GxDynVert *dyn = &f->dyn[f->ndyn];
    u32 a8 = (alpha ? (u32)alpha : 31) * 255 / 31;
    for (int v = 0; v < cl->vcount; v++) {
        const GxDlVert *sv = &d->verts[cl->vfirst + v];
        u32 col = dl_vertex_color(d, sv, lit, base);
        if (dl_toon) col = *(const u16 *)&g_io[0x380 + (col & 31) * 2] & 0x7FFF;
        u32 r = col & 31, g = (col >> 5) & 31, b = (col >> 10) & 31;
        GxDynVert *o = &dyn[v];
        o->u = sv->u * k_inv16;
        o->v = sv->v * k_inv16;
        o->color = (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | a8 << 24;
        o->x = sv->x;
        o->y = sv->y;
        o->z = sv->z;
        o->pad = 0;
    }
    f->ndyn += cl->vcount;
    PROF_END();
    return dyn;
}

/* where vertex 0's colour would be: batches with the same base and adjacent triangles can merge */
static uintptr_t dyn_base(const GxDynVert *dyn, int vfirst) {
    return dyn ? (uintptr_t)dyn - (uintptr_t)vfirst * sizeof(GxDynVert) : 0;
}

/* what every batch of one list is drawn with */
typedef struct {
    const GxDl *d;
    u32 attr, base;
    int alpha, translucent, texmode, hw_lit;
} BatchState;

/* a new batch (and its polygon entry, in drawing order); NULL when the frame is full */
static GxBatch *batch_new(GxFrame *f, const BatchState *st, int first, int count, int vfirst, const GxDynVert *dyn) {
    if (f->nbatches >= GX_MAX_BATCHES || f->npolys >= GX_MAX_POLYS) return 0;
    GxBatch *bt = &f->batches[f->nbatches];
    bt->dl = st->d;
    bt->first = first;
    bt->count = count;
    bt->ix = 0;
    bt->vfirst = vfirst;
    bt->dyn = dyn;
    bt->nbones = 0;
    bt->bone0 = 0;
    bt->zclip = 0;
    for (int i = 0; i < 16; i++) {
        bt->world[i] = (float)pos[i];
        bt->proj[i] = (float)proj[i];
    }
    if (st->texmode == 1) {
        bt->uv_scale[0] = tex[0] * k_inv4096;
        bt->uv_scale[1] = tex[5] * k_inv4096;
        bt->uv_off[0] = (float)(tex[8] + tex[12]) * (k_inv4096 * k_inv16); /* (1/16 texels, as TEXCOORD) */
        bt->uv_off[1] = (float)(tex[9] + tex[13]) * (k_inv4096 * k_inv16);
    } else {
        bt->uv_scale[0] = bt->uv_scale[1] = 1;
        bt->uv_off[0] = bt->uv_off[1] = 0;
    }
    bt->color = st->base;
    bt->lit = (u8)st->hw_lit;
    if (st->hw_lit) {
        bt->lights = (u8)(st->attr & 15);
        bt->dif_amb = dif_amb;
        bt->spe_emi = spe_emi;
        memcpy(bt->light_col, light_col, sizeof bt->light_col);
        memcpy(bt->light_dir, lightf, sizeof bt->light_dir);
    }
    GxPoly *p = &f->polys[f->npolys++];
    memset(p, 0, sizeof *p);
    p->batch = 1;
    p->narrow = (u8)proj_43();
    p->first = (u16)f->nbatches++;
    p->attr = st->attr;
    p->alpha = (u8)st->alpha;
    p->mode = (st->attr >> 4) & 3;
    p->tex.param = tex_param;
    p->tex.pltt = pltt_base;
    p->tag = cur_tag;
    p->translucent = (u8)st->translucent;
    return bt;
}

/* The GE clips against the near plane in hardware (GU_CLIP_PLANES) and drops a triangle with a vertex
 * past its coordinate range (after that clip), so a piece crossing the near plane can go to it whole,
 * without each vertex through the CPU, when nothing of it in front of the near plane reaches past the
 * guard band or the far plane. A/B: g_gx_ge_clip. The near plane is a plane of constant w when the
 * projection is a perspective one (z + w = a w + b): ge_near_w() is that w (0 otherwise). */
int g_gx_ge_clip;
u32 g_gx_geclip_stat[4]; /* clusters or pieces crossing the near plane: to the GE whole, culled, pieces kept on the CPU path; clusters split */
static float ge_near_w(void) {
    if (proj[11] == 0) return 0;
    /* rows 0..2: proj[i][2] + proj[i][3] == a * proj[i][3], a = (proj[10] + proj[11]) / proj[11] */
    s64 an = (s64)proj[10] + proj[11], ad = proj[11];
    for (int i = 0; i < 2; i++)
        if (((s64)proj[i * 4 + 2] + proj[i * 4 + 3]) * ad != an * proj[i * 4 + 3]) return 0;
    if (an == 0) return 0;
    double a = (double)an / (double)ad;
    /* z + w at a point = a * w - a * proj[15] + proj[14] + proj[15] (pos[15] = 1.0, dl_try) */
    double w = (a * proj[15] - proj[14] - proj[15]) / a;
    return w > 0 ? (float)w : 0;
}
/* max of s.q(t) - 0 over t in [-1,1]^3 with q(t) = C + sum t_k K_k, subject to w(t) >= wlo: by the LP's
 * dual, min over lambda >= 0 of h(lambda) = s.C + lambda (C_w - wlo) + sum_k |s.K_k + lambda K_k,w|,
 * convex and piecewise linear: its minimum is at 0 or at a breakpoint */
static float lp_max(const float *sv, const float *C, const float K[3][4], float wlo) {
    float fc = sv[0] * C[0] + sv[1] * C[1] + sv[2] * C[2] + sv[3] * C[3], gc = C[3] - wlo, fk[3], gk[3];
    for (int k = 0; k < 3; k++) fk[k] = sv[0] * K[k][0] + sv[1] * K[k][1] + sv[2] * K[k][2] + sv[3] * K[k][3], gk[k] = K[k][3];
    float best = 1e30f;
    for (int c = 0; c < 4; c++) {
        float lam = 0;
        if (c > 0) {
            if (gk[c - 1] == 0) continue;
            lam = -fk[c - 1] / gk[c - 1];
            if (lam <= 0) continue;
        }
        float h = fc + lam * gc;
        for (int k = 0; k < 3; k++) h += fabsf(fk[k] + lam * gk[k]);
        if (h < best) best = h;
    }
    return best;
}
/* 0: nothing of the box is in front of wlo (culled); 1: the GE can take and clip it; 2: CPU path */
static int ge_clip_box(const float *bmin, const float *bmax, float wlo) {
    float mx = (bmin[0] + bmax[0]) * 0.5f, my = (bmin[1] + bmax[1]) * 0.5f, mz = (bmin[2] + bmax[2]) * 0.5f;
    float h[3] = {(bmax[0] - bmin[0]) * (0.5f / 4096.0f), (bmax[1] - bmin[1]) * (0.5f / 4096.0f), (bmax[2] - bmin[2]) * (0.5f / 4096.0f)};
    float C[4], K[3][4];
    for (int j = 0; j < 4; j++) {
        C[j] = (mx * clipf[j] + my * clipf[4 + j] + mz * clipf[8 + j]) * k_inv4096 + clipf[12 + j];
        for (int k = 0; k < 3; k++) K[k][j] = h[k] * clipf[k * 4 + j];
    }
    if (C[3] - wlo + fabsf(K[0][3]) + fabsf(K[1][3]) + fabsf(K[2][3]) < 0) return 0;
    static float gb = -1;
    if (gb < 0) { const char *e = getenv("MKDS_GECLIP_GB"); gb = e ? (float)atof(e) : 7.9f; }
    const float planes[5][4] = {{1, 0, 0, -gb}, {-1, 0, 0, -gb}, {0, 1, 0, -gb}, {0, -1, 0, -gb}, {0, 0, 1, -1}};
    for (int p = 0; p < 5; p++)
        if (lp_max(planes[p], C, K, wlo) > 0) return 2;
    return 1;
}

/* Triangles [first, first + count) of a cluster that crosses the near plane or the guard band. Each
 * triangle the GE can take as it is goes to a batch with its own indices; only the others (about a
 * tenth: crossing the near plane or reaching past the guard band) are clipped here. Drawing order
 * stays: a clipped triangle ends the batch before it. tv_stamp is bumped per cluster by the caller. */
static void __attribute__((noinline)) dl_tris_split(GxFrame *f, const BatchState *st, const GxCluster *cl, int first, int count, int lit,
                          int dynamic, GxDynVert **dyn, int *dyn_done) {
    PROF_SCOPE(PROF_GX_VTX);
#ifdef __psp__
    vfpu_clip_load();
#endif
    const GxDl *d = st->d;
    const u16 *ix = d->idx + first;
    GxBatch *run = 0;
    for (int v = 0; v + 2 < count; v += 3, ix += 3) {
        TVert *t[3];
        for (int k = 0; k < 3; k++) {
            TVert *e = t[k] = &tvs[ix[k] - cl->vfirst];
            if (e->mark != tv_stamp) {
                e->mark = tv_stamp;
                e->attr = 0;
                dl_vertex_pos(&d->verts[ix[k]], &e->v, &e->oc, &e->safe);
            }
        }
        if (t[0]->oc & t[1]->oc & t[2]->oc) { /* outside one plane */
            g_gx_stat[2]++;
            continue;
        }
        if (t[0]->safe & t[1]->safe & t[2]->safe) {
            if (dynamic && !*dyn_done) {
                *dyn = g_gx_no_dyn ? 0 : cluster_dyn(f, d, cl, lit, st->base, st->alpha);
                *dyn_done = 1;
            }
            if (!dynamic || *dyn) {
                if (run && f->nidx + 3 > GX_MAX_IDX) run = 0;
                if (!run && f->nidx + 3 <= GX_MAX_IDX) {
                    run = batch_new(f, st, first, 0, cl->vfirst, *dyn);
                    if (run) run->ix = &f->idx[f->nidx];
                }
                if (run) {
                    for (int k = 0; k < 3; k++) {
                        f->idx[f->nidx++] = ix[k];
                        float w = t[k]->v.w;
                        if (w < f->bw_min) f->bw_min = w;
                        if (w > f->bw_max) f->bw_max = w;
                    }
                    run->count += 3;
                    g_gx_tri_why[3]++;
                    continue;
                }
            }
        }
        {
            int near = 0, far = 0;
            for (int k = 0; k < 3; k++) {
                const GxVertex *q = &t[k]->v;
                if (q->w <= 0 || q->z < -q->w) near = 1;
                else if (q->z > q->w) far = 1;
            }
            g_gx_tri_why[near ? 0 : far ? 1 : 2]++;
        }
        run = 0;
        for (int k = 0; k < 3; k++)
            if (!t[k]->attr) {
                t[k]->attr = 1;
                dl_vertex_attr(d, &d->verts[ix[k]], lit, st->texmode, st->base, &t[k]->v);
            }
        const GxVertex *vp[3] = {&t[0]->v, &t[1]->v, &t[2]->v};
        const u8 ocs[3] = {t[0]->oc, t[1]->oc, t[2]->oc};
        emit_poly_v(vp, ocs, 3);
    }
    PROF_END();
}

static int f_bones_room(int n) { return F()->nbones + n <= GX_MAX_BONES; }

/* dl_try for a skinned list (out of line: the common lists' path stays short) */
static int __attribute__((noinline)) dl_try_skinned(GxDl *d, u32 attr, int alpha, int lit, int translucent, int texmode) {
    /* every vertex through its slot's matrix on the GE (bone matrices); lit only where the GE's
     * lighting matches the DS for every slot, opaque or with constant alpha; else interpreted */
    int ok = (mtx_mode == 1 || mtx_mode == 2) && f_bones_room(d->nbones);
    int hw = lit && g_gx_hw_light && d->ge_lit && !(spe_emi & 0x8000);
    for (int k = 0; ok && hw && k < d->nbones; k++) hw = slot_vec_matches(d->bone_slot[k]);
    if (!ok || (lit && !hw) || (!lit && alpha != 31 && alpha != 0)) {
        g_gx_dl_why[8]++;
        return 0;
    }
    float wlo, whi;
    int cls = skinned_class(d, &wlo, &whi);
    if (cls == 0) { /* out of view (a driver behind the camera in the course intro) */
        g_gx_dl_stat[1]++;
        dl_apply_end_state(d, attr);
        return 1;
    }
    if (cls == 2) { /* interpreted: the CPU path clips */
        g_gx_dl_why[8]++;
        return 0;
    }
#ifdef RT_TRACE
    if (getenv("MKDS_SKINCHECK")) { /* each vertex through its bone (float) vs the list replayed on the
                                     * fixed-point matrix stack as the DS would: clip-space distance */
        static double worst;
        static u32 checked;
        Mtx save_pos, save_vec;
        memcpy(save_pos, pos, sizeof pos), memcpy(save_vec, vec, sizeof vec);
        for (int v = 0; v < d->nverts; v++) {
            const GxDlVert *sv = &d->verts[v];
            u32 slot = d->bone_slot[sv->bone];
            const s32 *bm = slot == GX_SLOT_CURRENT ? pos : pos_stack[slot];
            Mtx c;
            mtx_mul(c, bm, proj);
            double ref[4], bat[4];
            for (int j = 0; j < 4; j++) {
                ref[j] = ((s64)sv->x * c[j] + (s64)sv->y * c[4 + j] + (s64)sv->z * c[8 + j] + ((s64)c[12 + j] << 12)) / 4096.0;
                double wv[3];
                for (int a = 0; a < 3; a++)
                    wv[a] = (sv->x * (double)bm[a] + sv->y * (double)bm[4 + a] + sv->z * (double)bm[8 + a]) / 4096.0 +
                            bm[12 + a];
                bat[j] = (wv[0] * proj[j] + wv[1] * proj[4 + j] + wv[2] * proj[8 + j]) / 4096.0 + proj[12 + j];
            }
            for (int j = 0; j < 4; j++) {
                double e = fabs(ref[j] - bat[j]) / (fabs(ref[3]) + 1.0);
                if (e > worst) worst = e;
            }
            checked++;
        }
        memcpy(pos, save_pos, sizeof pos), memcpy(vec, save_vec, sizeof vec);
        if ((checked & 0xFFFF) < (u32)d->nverts)
            plat_log("skincheck: %u vertices, worst clip error %.5f of w\n", checked, worst);
    }
#endif
    ensure_clip();
    if (lit) dl_light_setup(attr);
    u32 saved_attr = poly_attr;
    poly_attr = attr;
    GxFrame *f = F();
    BatchState st = {d, attr, color_rgb, alpha, translucent, texmode, hw};
    GxBatch *bt = batch_new(f, &st, 0, d->nidx, 0, 0);
    if (bt) {
        bt->bone0 = (u16)f->nbones;
        bt->nbones = d->nbones;
        for (int k = 0; k < d->nbones; k++) {
            const s32 *m = d->bone_slot[k] == GX_SLOT_CURRENT ? pos : pos_stack[d->bone_slot[k]];
            for (int j = 0; j < 16; j++) f->bones[f->nbones + k][j] = (float)m[j];
        }
        f->nbones += d->nbones;
        if (wlo < f->bw_min) f->bw_min = wlo;
        if (whi > f->bw_max) f->bw_max = whi;
        g_gx_dl_stat[0]++;
    }
    poly_attr = saved_attr;
    dl_apply_end_state(d, attr);
    return 1;
}

/* 1 if the list was handled from the cache (drawn, culled), 0 to interpret its words */
static int dl_try(u32 addr, const u32 *w, u32 n, const void *owner) {
    if (!g_gx_hw_transform || pending_n != 0) return 0;
    GxDl *d = dl_get(addr, w, n, owner);
    if (!d || !d->ok) {
        g_gx_dl_stat[3]++;
        return 0;
    }
    u32 attr = d->has_begin ? poly_attr_pending : poly_attr;
    if (g_gx_skip_draw) { /* (pacing: nothing drawn this frame; the state it leaves behind still counts) */
        dl_apply_end_state(d, attr);
        return 1;
    }
    int alpha = (attr >> 16) & 31;
    u32 fmt = (tex_param >> 26) & 7;
    int texmode = tex_param >> 30;
    int why = -1;
    if (texmode >= 2 || (fmt != 0 && !d->has_tex)) why = 0;
    else if (((attr >> 4) & 3) == 3) why = 1;
    else if (((attr >> 4) & 3) == 2 && (IO16(0x060) & 2)) why = 6; /* highlight shading: not on the GE */
    else if (attr & 0x4000) why = 7;
    else if (texmode == 1 && (tex[1] != 0 || tex[4] != 0)) why = 2;
    else if (pos[3] != 0 || pos[7] != 0 || pos[11] != 0 || pos[15] != 4096) why = 3; /* GE world is 4x3 */
    if (why == 1 && g_gx_skip_shadow) { /* nothing to draw; the state it leaves behind still counts */
        g_gx_dl_why[why]++;
        dl_apply_end_state(d, attr);
        return 1;
    }
    if (why >= 0) {
        g_gx_dl_why[why]++;
        return 0;
    }
    int lit = d->has_normals && (attr & 15);
    int translucent = (alpha != 31 && alpha != 0) || fmt == 1 || fmt == 6;
    if (d->skinned) return dl_try_skinned(d, attr, alpha, lit, translucent, texmode);
    /* lit lists use the GE's lighting when it can match the DS; otherwise colours from the CPU */
    int hw_lit = g_gx_hw_light && lit && d->ge_lit && !(spe_emi & 0x8000) && vec_matches_pos();
    if (lit && !hw_lit && g_gx_hw_light) g_gx_lit_why[!d->ge_lit ? 0 : (spe_emi & 0x8000) ? 1 : 2]++;
    int toon = ((attr >> 4) & 3) == 2; /* (highlight shading went to the CPU path above) */
    if (toon) hw_lit = 0, attr &= ~0x30u; /* colours through the toon table, then drawn as modulate */
    int dynamic = (lit && !hw_lit) || (!lit && alpha != 31 && alpha != 0) || toon;
    dl_toon = toon;
    if (lit) g_gx_dl_why[hw_lit ? 5 : 4]++;
    ensure_clip();
    if (lit) dl_light_setup(attr);
    u32 base = color_rgb;
    u32 saved_attr = poly_attr;
    poly_attr = attr; /* the CPU path below emits with the list's attributes */
    GxFrame *f = F();
    BatchState st = {d, attr, base, alpha, translucent, texmode, hw_lit};
    GxBatch *open = 0; /* consecutive GE triangles share one batch */
    float zw = g_gx_ge_clip && !(attr & 0x1000) ? ge_near_w() : 0; /* (far-plane polygons kept: attr bit 12, CPU path) */
    for (int c = 0; c < d->nclusters; c++) {
        const GxCluster *cl = &d->clusters[c];
        float wlo, whi;
        PROF_SCOPE(PROF_GX_CLIP);
        int cls = box_class(cl->bmin, cl->bmax, &wlo, &whi);
        int zc = 0; /* the whole cluster to the GE, which clips it */
        if (cls == 2 && zw > 0) {
            zc = ge_clip_box(cl->bmin, cl->bmax, zw * 0.999f);
            g_gx_geclip_stat[zc == 0 ? 1 : zc == 1 ? 0 : 3]++; /* ([3]: clusters split into their pieces) */
            if (zc == 0) cls = 0;
            else if (zc == 1) cls = 1, wlo = zw;
            else zc = 0;
        }
        PROF_END();
        if (cls == 0) {
            g_gx_dl_stat[1]++;
            continue;
        }
        tv_stamp++;
        GxDynVert *dyn = 0;
        int dyn_done = 0;
        /* the whole cluster, or (when it crosses the near plane or the guard band) its sub-clusters
         * one by one: outside ones are skipped, the ones the GE can take go to it, the rest to the
         * CPU path */
        if (cls == 2 && g_gx_no_split) cls = 3; /* debug: the whole cluster through the CPU path */
        int pieces = cls == 2 ? cl->nsub : 1;
        for (int s = 0; s < pieces; s++) {
            int first = cl->first, count = cl->count, k = cls, zpiece = zc; /* zpiece: the GE clips this piece */
            float plo = wlo, phi = whi;
            if (cls == 3) k = 2;
            if (cls == 2) {
                first = cl->first + s * SUB_TRIS * 3;
                count = cl->first + cl->count - first;
                if (count > SUB_TRIS * 3) count = SUB_TRIS * 3;
                PROF_SCOPE(PROF_GX_CLIP);
                k = box_class(cl->sub[s], cl->sub[s] + 3, &plo, &phi);
                if (k == 2 && zw > 0) {
                    int g = ge_clip_box(cl->sub[s], cl->sub[s] + 3, zw * 0.999f);
                    g_gx_geclip_stat[g == 0 ? 1 : g == 1 ? 0 : 2]++;
                    if (g == 0) k = 0;
                    else if (g == 1) k = 1, plo = zw, zpiece = 1;
                }
                PROF_END();
                if (k == 0) {
                    g_gx_dl_stat[1]++;
                    continue;
                }
            }
            if (k == 1 && dynamic && !dyn_done) {
                dyn = g_gx_no_dyn ? 0 : cluster_dyn(f, d, cl, lit, base, alpha);
                dyn_done = 1;
            }
            if (k == 1 && (!dynamic || dyn)) {
                uintptr_t db = dyn_base(dyn, cl->vfirst);
                if (open && !open->ix && open->first + open->count == first && open->lit == hw_lit &&
                    dyn_base(open->dyn, open->vfirst) == db && open->zclip == zpiece) {
                    open->count += count; /* the next triangles of the list, same colour source */
                    g_gx_dl_stat[0]++;
                    if (plo < f->bw_min) f->bw_min = plo; /* the backend's depth range */
                    if (phi > f->bw_max) f->bw_max = phi;
                    continue;
                }
                GxBatch *bt = batch_new(f, &st, first, count, cl->vfirst, dyn);
                if (bt) {
                    bt->zclip = (u8)zpiece;
                    if (zpiece && (f->zclip_w == 0 || zw < f->zclip_w)) f->zclip_w = zw;
                    g_gx_dl_stat[0]++;
                    if (plo < f->bw_min) f->bw_min = plo;
                    if (phi > f->bw_max) f->bw_max = phi;
                    open = bt;
                    continue;
                }
            }
            /* per triangle: the GE where it can, the CPU path for the rest; later GE triangles start
             * a new batch so the drawing order stays */
            g_gx_dl_stat[2]++;
            open = 0;
            dl_tris_split(f, &st, cl, first, count, lit, dynamic, &dyn, &dyn_done);
        }
    }
    poly_attr = saved_attr;
    dl_apply_end_state(d, attr);
    return 1;
}

/* a display list sent by DMA: n words from host memory at guest address addr */
#ifdef RT_TRACE
/* MKDS_DLLOG=frame: every display list sent that frame, with the guest functions entered just before */
static void dl_log(u32 addr, u32 n) {
    static int at = -2;
    if (at == -2) at = getenv("MKDS_DLLOG") ? atoi(getenv("MKDS_DLLOG")) : -1;
    if (at < 0 || g_frame != (u32)at) return;
    plat_log("dl %08X %4u words  sp %08X  last:", addr, n, g_cpu.r[13]);
    for (int i = 6; i > 0; i--) plat_log(" %08X", g_trace[(g_trace_i - i) & 255]);
    plat_log("\n");
    trace_stack(g_cpu.r[13], 160);
}
#else
#define dl_log(a, n) ((void)0)
#endif

static void gx_fifo_dl_now(u32 addr, const u32 *w, u32 n, const void *owner) {
    dl_log(addr, n);
    PROF_SCOPE(PROF_GX_DL);
    int done = dl_try(addr, w, n, owner);
    PROF_END();
    if (!done) {
        PROF_SCOPE(PROF_GX_FIFO);
        for (u32 i = 0; i < n; i++) fifo_word(w[i]);
        PROF_END();
    }
}



/* 0214D044, the SDK's send loop: r2 bytes from r0, word by word, all stored to the address r1. The
 * game sends matrix commands to the geometry FIFO this way; those go to the decoder as blocks
 * instead of one I/O write per word. Registers as the loop leaves them: r0 past the last word read,
 * r2 that word, r12 the end address. */
void HLE_CpuSend32(Cpu *c) {
    u32 src = c->r[0], dst = c->r[1], end = src + c->r[2];
    c->r[12] = end;
    if (!((s32)src < (s32)end)) return;
    u32 n = (end - src + 3) / 4;
    if (dst == 0x04000400u) {
        u32 a = src, left = n;
        while (left) {
            u8 *p = g_pages[PAGE_OF(a)];
            u32 in_page = (0x4000u - (a & PAGE_MASK)) >> 2, k = left < in_page ? left : in_page;
            if (p) gx_fifo_block((const u32 *)(p + (a & (PAGE_MASK & ~3u))), k);
            else
                for (u32 i = 0; i < k; i++) gx_fifo_write(rd32(a + 4 * i));
            a += 4 * k;
            left -= k;
        }
        c->r[2] = rd32(src + 4 * (n - 1));
        c->r[0] = src + 4 * n;
        return;
    }
    u32 v = c->r[2];
    while ((s32)src < (s32)end) {
        v = rd32(src);
        src += 4;
        wr32(dst, v);
    }
    c->r[0] = src;
    c->r[2] = v;
}

static void gx_fifo_block_now(const u32 *w, u32 n) {
    PROF_SCOPE(PROF_GX_FIFO);
    for (u32 i = 0; i < n; i++) fifo_word(w[i]);
    PROF_END();
}

/* direct port writes: 0x04000440 + 4*cmd; each write is one parameter */
static u32 port_params[32];
static int port_n;
static u32 port_cmd;

static void gx_cmd_write_(u32 addr, u32 v);

static void gx_cmd_write_now(u32 addr, u32 v) {
    PROF_SCOPE(PROF_GX);
    gx_cmd_write_(addr, v);
    PROF_END();
}

static void gx_cmd_write_(u32 addr, u32 v) {
    u32 cmd = (addr - 0x04000400) >> 2;
    if (cmd != port_cmd) port_n = 0;
    port_cmd = cmd;
    int need = nparams[cmd];
    if (need == 0) {
        exec(cmd, 0);
        port_n = 0;
        return;
    }
    port_params[port_n++] = v;
    if (port_n >= need) {
        exec(cmd, port_params);
        port_n = 0;
    }
}

/* --- registers -------------------------------------------------------------------------------- */

static void gx_reg_write_now(u32 addr, u32 v, u32 size) {
    u32 r = addr & 0x1FFF;
    if (r >= 0x600 && r < 0x604) {
        u32 w = size == 4 ? v : v << ((r & 3) * 8);
        if (w & 0x8000) stack_error = 0;
        IO32(0x600) = (IO32(0x600) & 0x3FFFFFFFu) | (w & 0xC0000000u);
        if (w & 0xC0000000u) g_irq_pending = 1;
        return;
    }
    if (size == 4) IO32(r) = v;
    else if (size == 2) IO16(r) = (u16)v;
    else g_io[r] = (u8)v;
}

/* --- deferred processing ------------------------------------------------------------------------
 * The game's 3D work is recorded as it comes (FIFO words, packed commands, display lists, port and
 * register writes, the walk's material tags) and run in one go: at SWAP_BUFFERS, when the game reads
 * GX state back, or at VBlank. A race frame reads back only GXSTAT a few times, so the 3D work runs in
 * a handful of bursts instead of interleaved with the game's code, each with its own code hot in the
 * cache; and the whole of it can later move off the game's CPU. Results are the same as running every
 * command at once: nothing observes the GX state in between. g_gx_defer = 0 runs commands at once. */
int g_gx_defer = 1;

enum { REC_WORD, REC_PACKED, REC_DL, REC_DLCOPY, REC_BLOCK, REC_PORT, REC_REG, REC_TAG };
#define REC_WORDS (64 * 1024)
#define REC_PTRS 4096
static u32 rec[REC_WORDS];
static const void *rec_ptr[REC_PTRS];
static u32 rec_n, rec_np;
u32 g_gx_flushes;

void gx_flush(void) {
    if (!rec_n) return;
    g_gx_flushes++;
    u32 i = 0, pi = 0;
    while (i < rec_n) {
        switch (rec[i]) {
        case REC_WORD: gx_fifo_write_now(rec[i + 1]); i += 2; break;
        case REC_PACKED: gx_packed_now(rec[i + 1], &rec[i + 3], rec[i + 2]); i += 3 + rec[i + 2]; break;
        case REC_DL: gx_fifo_dl_now(rec[i + 1], (const u32 *)rec_ptr[pi], rec[i + 2], rec_ptr[pi + 1]); pi += 2; i += 3; break;
        case REC_DLCOPY: gx_fifo_dl_now(rec[i + 1], &rec[i + 3], rec[i + 2], 0); i += 3 + rec[i + 2]; break;
        case REC_BLOCK: gx_fifo_block_now(&rec[i + 2], rec[i + 1]); i += 2 + rec[i + 1]; break;
        case REC_PORT: gx_cmd_write_now(rec[i + 1], rec[i + 2]); i += 3; break;
        case REC_REG: gx_reg_write_now(rec[i + 1], rec[i + 2], rec[i + 3]); i += 4; break;
        case REC_TAG: gx_set_tag_now(rec_ptr[pi++]); i += 1; break;
        default: i = rec_n; break;
        }
    }
    rec_n = rec_np = 0;
}

/* room for n more words and k more pointers, flushing first if the buffer is full; 0: run at once */
static int rec_room(u32 n, u32 k) {
    if (!g_gx_defer) return 0;
    if (n > REC_WORDS / 2) {
        gx_flush();
        return 0;
    }
    if (rec_n + n > REC_WORDS || rec_np + k > REC_PTRS) gx_flush();
    return 1;
}

void gx_set_tag(const void *tag) {
    if (!rec_room(1, 1)) {
        gx_set_tag_now(tag);
        return;
    }
    rec[rec_n++] = REC_TAG;
    rec_ptr[rec_np++] = tag;
}

void gx_fifo_write(u32 v) {
    if (!rec_room(2, 0)) {
        gx_fifo_write_now(v);
        return;
    }
    rec[rec_n++] = REC_WORD;
    rec[rec_n++] = v;
}

void gx_packed(u32 cmds, const u32 *p, u32 n) {
    if (!rec_room(3 + n, 0)) {
        gx_packed_now(cmds, p, n);
        return;
    }
    rec[rec_n++] = REC_PACKED;
    rec[rec_n++] = cmds;
    rec[rec_n++] = n;
    memcpy(&rec[rec_n], p, 4 * n);
    rec_n += n;
}

/* a model's shape (owner set) is referenced; any other list is copied, since its memory may change */
void gx_fifo_dl_owned(u32 addr, const u32 *w, u32 n, const void *owner) {
    if (!rec_room(owner ? 3 : 3 + n, owner ? 2 : 0)) {
        gx_fifo_dl_now(addr, w, n, owner);
        return;
    }
    if (owner) {
        rec[rec_n++] = REC_DL;
        rec[rec_n++] = addr;
        rec[rec_n++] = n;
        rec_ptr[rec_np++] = w;
        rec_ptr[rec_np++] = owner;
        return;
    }
    rec[rec_n++] = REC_DLCOPY;
    rec[rec_n++] = addr;
    rec[rec_n++] = n;
    memcpy(&rec[rec_n], w, 4 * n);
    rec_n += n;
}

void gx_fifo_dl(u32 addr, const u32 *w, u32 n) { gx_fifo_dl_owned(addr, w, n, 0); }

void gx_fifo_block(const u32 *w, u32 n) {
    if (!rec_room(2 + n, 0)) {
        gx_fifo_block_now(w, n);
        return;
    }
    rec[rec_n++] = REC_BLOCK;
    rec[rec_n++] = n;
    memcpy(&rec[rec_n], w, 4 * n);
    rec_n += n;
}

void gx_cmd_write(u32 addr, u32 v) {
    if (!rec_room(3, 0)) {
        gx_cmd_write_now(addr, v);
        return;
    }
    rec[rec_n++] = REC_PORT;
    rec[rec_n++] = addr;
    rec[rec_n++] = v;
    if (((addr - 0x04000400) >> 2) == 0x50) gx_flush(); /* SWAP_BUFFERS: the frame's 3D state as of now */
}

void gx_reg_write(u32 addr, u32 v, u32 size) {
    if (!rec_room(4, 0)) {
        gx_reg_write_now(addr, v, size);
        return;
    }
    rec[rec_n++] = REC_REG;
    rec[rec_n++] = addr;
    rec[rec_n++] = v;
    rec[rec_n++] = size;
}

#ifdef RT_TRACE
/* MKDS_GXREADS=frame: which GX registers the game reads back that frame, by the guest function */
static void gxread_log(u32 r) {
    static int at = -2;
    if (at == -2) at = getenv("MKDS_GXREADS") ? atoi(getenv("MKDS_GXREADS")) : -1;
    if (at >= 0 && g_frame == (u32)at) plat_log("gx read %03X by %08X\n", r, g_trace[(g_trace_i - 1) & 255]);
}
#else
#define gxread_log(r) ((void)0)
#endif

u32 gx_read(u32 addr) {
    u32 r = addr & 0x1FFC;
    gxread_log(r);
    gx_flush();
    if (r == 0x600) {
        u32 st = IO32(0x600) & 0xC0000002u;   /* irq mode, box test result */
        st |= (u32)(pos_sp & 31) << 8;
        st |= (u32)proj_sp << 13;
        if (stack_error) st |= 1u << 15;
        st |= 1u << 25 | 1u << 26;            /* FIFO less than half full, empty; engine idle */
        return st;
    }
    if (r == 0x604) return (u32)F()->npolys | ((u32)F()->nverts << 16);
    if (r >= 0x640 && r < 0x680) {
        ensure_clip();
        return (u32)clip[(r - 0x640) >> 2];
    }
    if (r >= 0x680 && r < 0x6A4) {
        int i = (r - 0x680) >> 2;
        return (u32)vec[(i / 3) * 4 + i % 3];
    }
    return IO32(r);
}

/* --- frames ---------------------------------------------------------------------------------- */

#if defined(RT_TRACE) && !defined(__psp__)
/* MKDS_GXHASH (test runs): a hash of each frame's polygon list as the backend gets it (polygons, vertices
 * bit for bit, batches with their matrices and index runs, dynamic vertices, bones, depth range), one
 * line per frame: a front-end change that keeps it keeps every picture */
static u32 fh_mix(u32 h, const void *p, u32 n) {
    const u8 *b = p;
    for (u32 i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
    return h;
}
static void gxhash_frame(const GxFrame *f) {
    static int on = -1;
    if (on < 0) on = getenv("MKDS_GXHASH") != 0;
    if (!on) return;
    u32 h = 2166136261u;
#define FH(x) (h = fh_mix(h, &(x), sizeof(x)))
    FH(f->npolys), FH(f->nverts), FH(f->nbatches), FH(f->ndyn), FH(f->nidx), FH(f->nbones);
    FH(f->bw_min), FH(f->bw_max), FH(f->zclip_w);
    for (int i = 0; i < f->npolys; i++) {
        const GxPoly *p = &f->polys[i];
        FH(p->nverts), FH(p->alpha), FH(p->mode), FH(p->id), FH(p->attr), FH(p->tex), FH(p->first), FH(p->translucent),
            FH(p->batch), FH(p->narrow);
        u32 tagged = p->tag != 0;
        FH(tagged);
    }
    h = fh_mix(h, f->verts, (u32)f->nverts * sizeof(GxVertex));
    h = fh_mix(h, f->idx, (u32)f->nidx * sizeof(u16));
    h = fh_mix(h, f->dyn, (u32)f->ndyn * sizeof(GxDynVert));
    h = fh_mix(h, f->bones, (u32)f->nbones * sizeof f->bones[0]);
    for (int i = 0; i < f->nbatches; i++) {
        const GxBatch *b = &f->batches[i];
        u32 dla = b->dl ? b->dl->addr : 0, ixo = b->ix ? (u32)(b->ix - f->idx) : ~0u;
        u32 dyo = b->dyn ? (u32)(b->dyn - f->dyn) : ~0u;
        FH(dla), FH(ixo), FH(dyo), FH(b->first), FH(b->count), FH(b->vfirst), FH(b->world), FH(b->proj), FH(b->uv_scale),
            FH(b->uv_off), FH(b->color), FH(b->nbones), FH(b->bone0), FH(b->lit), FH(b->lights), FH(b->zclip);
        if (b->lit) FH(b->dif_amb), FH(b->spe_emi), FH(b->light_col), FH(b->light_dir);
    }
#undef FH
    fprintf(stderr, "gxhash f%u %08X polys %d batches %d\n", g_frame, h, f->npolys, f->nbatches);
}
#else
#define gxhash_frame(f) ((void)0)
#endif

static void gx_swap(u32 param) {
    gxsrc_report();
    GxFrame *f = F();
    gxhash_frame(f);
    if (g_gx_skip_draw) { /* pacing: no picture this frame. The slot is reused for the next frame; the ready frame (its
                           * picture still to be built by the backend) and the one the GE draws from keep their slots */
        f->npolys = f->nverts = f->nbatches = f->ndyn = f->nidx = f->nbones = 0;
        f->bw_min = 1e30f, f->bw_max = 0, f->zclip_w = 0;
        f->skipped = 1;
        g_gx_skipped_frames++;
        dl_frame++;
        dl_last_g = g_frame;
        return;
    }
    f->skipped = 0;
    f->swap_param = param;
    f->vx0 = viewport & 0xFF;
    f->vy0 = (viewport >> 8) & 0xFF;
    f->vx1 = (viewport >> 16) & 0xFF;
    f->vy1 = (viewport >> 24) & 0xFF;
    f->disp3dcnt = IO16(0x060);
    f->clear_color = IO32(0x350);
    f->clear_depth = IO16(0x354);
    memcpy(f->toon, &g_io[0x380], 64);
    memcpy(f->edge, &g_io[0x330], 16);
    f->fog_color = IO32(0x358);
    f->fog_offset = IO16(0x35C);
    memcpy(f->fog_table, &g_io[0x360], 32);
    f->alpha_ref = g_io[0x340] & 31;
    g_gx_ready = f;
    cur = (cur + 1) % 3;
    if (F()->npolys > g_gx_peak[0]) g_gx_peak[0] = F()->npolys;
    if (F()->nverts > g_gx_peak[1]) g_gx_peak[1] = F()->nverts;
    if (F()->nbatches > g_gx_peak[2]) g_gx_peak[2] = F()->nbatches;
    if (F()->ndyn > g_gx_peak[3]) g_gx_peak[3] = F()->ndyn;
    if (F()->nidx > g_gx_peak[4]) g_gx_peak[4] = F()->nidx;
    F()->npolys = 0;
    F()->nverts = 0;
    F()->nbatches = 0;
    F()->ndyn = 0;
    F()->nidx = 0;
    F()->nbones = 0;
    F()->bw_min = 1e30f;
    F()->bw_max = 0;
    F()->zclip_w = 0;
    F()->skipped = 0;
    dl_frame++;
    dl_last_g = g_frame;
}

void gx_init(void) {
    for (int i = 0; i < 3 && !frames[i].polys; i++) {
        frames[i].batches = big_alloc(sizeof(GxBatch) * GX_MAX_BATCHES);
        frames[i].dyn = big_alloc(sizeof(GxDynVert) * GX_MAX_DYN);
        frames[i].idx = big_alloc(sizeof(u16) * GX_MAX_IDX);
        frames[i].polys = big_alloc(sizeof(GxPoly) * GX_MAX_POLYS);
        frames[i].verts = big_alloc(sizeof(GxVertex) * GX_MAX_VERTS);
    }
    mtx_identity(proj);
    mtx_identity(pos);
    mtx_identity(vec);
    mtx_identity(tex);
    update_clip();
    frames[0].npolys = frames[1].npolys = frames[2].npolys = 0;
    g_gx_ready = 0;
}

void gx_vblank(void) {
    if (g_gx_ready && !g_gx_ready->skipped) r3d_render(g_gx_ready); /* (a skipped frame leaves the last picture pending) */
}

/* --- texture memory ---------------------------------------------------------------------------- */

u8 *gx_tex_slot(u32 addr) {
    int slot = (addr >> 17) & 3;
    for (int b = 0; b < 4; b++) {
        u8 cnt = g_io[0x240 + b];
        if ((cnt & 0x87) == 0x83 && ((cnt >> 3) & 3) == slot) return g_vram + g_vram_bank_off[b] + (addr & 0x1FFFF);
    }
    return 0;
}

u16 *gx_pal_slot(u32 addr) {
    int slot = (addr >> 14) & 7;  /* 16 KB slots */
    for (int b = 4; b <= 6; b++) {
        u8 cnt = g_io[0x240 + b];
        if ((cnt & 0x87) != 0x83) continue;
        int ofs = (cnt >> 3) & 3;
        if (b == 4) {
            if (slot < 4) return (u16 *)(g_vram + g_vram_bank_off[4] + slot * 0x4000 + (addr & 0x3FFF));
        } else if (((ofs & 1) + (ofs >> 1) * 4) == slot) {
            return (u16 *)(g_vram + g_vram_bank_off[b] + (addr & 0x3FFF));
        }
    }
    return 0;
}

/* --- state snapshot (host checks: g3d.c draws a model twice from the same state) ---------------- */

#ifndef __psp__
#define GX_STATE(X)                                                                                   \
    X(proj) X(pos) X(vec) X(tex) X(clip) X(proj_stack) X(pos_stack) X(vec_stack) X(tex_stack)          \
    X(proj_sp) X(pos_sp) X(tex_sp) X(mtx_mode) X(stack_error) X(color_rgb) X(tex_s) X(tex_t) X(tex_rs) X(tex_rt) X(normal) \
    X(vx) X(vy) X(vz) X(poly_attr) X(poly_attr_pending) X(tex_param) X(pltt_base) X(dif_amb)         \
    X(spe_emi) X(light_vec) X(light_col) X(shininess) X(prim_type) X(nstrip) X(strip_count)           \
    X(viewport) X(vecf) X(vec_dirty) X(lightf) X(shinef) X(clipf) X(clip_dirty) X(strip) X(strip_oc)  \
    X(pending_cmds) X(pending_n) X(params) X(nparam) X(need) X(port_params) X(port_n) X(port_cmd) X(cur_tag)
#define GX_SIZE(v) + sizeof(v)
#define GX_SAVE(v) memcpy(p, &(v), sizeof(v)), p += sizeof(v);
#define GX_LOAD(v) memcpy(&(v), p, sizeof(v)), p += sizeof(v);
static u8 gx_saved[0 GX_STATE(GX_SIZE)];
static int gx_saved_counts[4];

void gx_state_save(void) {
    gx_flush();
    u8 *p = gx_saved;
    GX_STATE(GX_SAVE)
    gx_saved_counts[0] = F()->npolys, gx_saved_counts[1] = F()->nverts;
    gx_saved_counts[2] = F()->nbatches, gx_saved_counts[3] = F()->ndyn;
}

void gx_state_restore(void) {
    gx_flush();
    u8 *p = gx_saved;
    GX_STATE(GX_LOAD)
    clip_gen++; /* (clipf came back: the VFPU's prescaled copy is rebuilt from it) */
    F()->npolys = gx_saved_counts[0], F()->nverts = gx_saved_counts[1];
    F()->nbatches = gx_saved_counts[2], F()->ndyn = gx_saved_counts[3];
}
#endif
