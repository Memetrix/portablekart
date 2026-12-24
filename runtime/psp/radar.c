/* The race map of the DS bottom screen as a round radar on the main screen (16:9 race).
 *
 * In a race the sub engine shows the course map on its affine BG layers (BG2 and BG3, extended
 * affine with 16-bit map entries, rotated and zoomed by the game around the player, who sits at
 * (128,96)) and the karts and items on it as sprites. The radar draws the disc of radius R_DS
 * around that point at (cx,cy) on the PSP screen: each map layer is converted once into a GE
 * texture (T8 with the layer's palette as CLUT, 16-bit when its tiles use several palettes) and
 * drawn as the disc polygon with the layer's own affine mapping as texture coordinates, clipped to
 * the layer's area unless it wraps; then the map sprites inside the disc. */
#include <pspgu.h>
#include <pspkernel.h>
#include <math.h>
#include <string.h>
#include "rt.h"
#include "gpu2d.h"
#include "obj_ge.h"
#include "radar.h"

/* What the disc shows of the game's map, in DS screen pixels at the game's own map zoom: a radius
 * of 112 (the DS screen shows 128 either side of the player) with the player RADAR_AHEAD below the
 * centre, so 96 behind as the DS's own map and the rest ahead (the map turns with the camera,
 * heading up). */
#define R_DS RADAR_VIEW_R
#define AHEAD RADAR_AHEAD
#define SEGS 32      /* disc polygon */
#define TEX_MAX 512  /* GE texture limit: 1024-wide layers are not drawn */

typedef struct {
    u32 key, map_hash, tile_hash, pal_hash;
    int size, t16, valid, pal_ofs; /* (pal_ofs: the one palette of a T8 layer's tiles, in entries) */
    int bx0, by0, bx1, by1; /* texels in use (the whole-track view's bounds) */
} LayerTex;
static LayerTex lt[2]; /* BG2, BG3 */
static u8 *tex_mem[2];
void radar_alloc(void) {
    for (int i = 0; i < 2; i++) tex_mem[i] = big_alloc(TEX_MAX * TEX_MAX * 2);
}
static u32 __attribute__((aligned(64))) tex_clut[2][256];
static u32 frame_no;
static float ring_c[SEGS + 1], ring_s[SEGS + 1]; /* unit circle */

typedef struct {
    float u, v;
    float x, y, z;
} TV;
typedef struct {
    u32 color;
    float x, y, z;
} CV;

static inline const u8 *bgp(const Gpu2dVram *v, u32 a) { return v->bg[(a >> 14) & v->bg_mask] + (a & 0x3FFF); }

static u32 hash_run(const u32 *p, u32 words, u32 h) {
    for (u32 i = 0; i < words; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

/* bytes from VRAM address a, a 16 KB page at a time */
static u32 hash_words(const Gpu2dVram *v, u32 a, u32 bytes) {
    u32 h = 2166136261u;
    while (bytes) {
        u32 n = 0x4000 - (a & 0x3FFF);
        if (n > bytes) n = bytes;
        h = hash_run((const u32 *)bgp(v, a), n / 4, h);
        a += n, bytes -= n;
    }
    return h;
}

static u32 c8888(u16 c) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | 0xFF000000u;
}

/* the CLUT of a T8 layer from its palette (entry 0 transparent) */
static void clut_fill(int n, const u16 *pal) {
    tex_clut[n - 2][0] = 0;
    for (int i = 1; i < 256; i++) tex_clut[n - 2][i] = c8888(pal[i]);
    sceKernelDcacheWritebackRange(tex_clut[n - 2], 1024);
}

/* layer n (2 or 3) of the sub engine into tex_mem[n - 2]; returns 0 when it cannot be drawn */
static int layer_texture(const Gpu2dVram *v, int n, int type, u16 cnt, u32 dispcnt) {
    LayerTex *t = &lt[n - 2];
    int ext = type == 2;
    if (ext && (cnt & 0x80)) return 0; /* bitmap layers: not used by the race map */
    int size = 128 << (cnt >> 14);
    if (size > TEX_MAX) return 0;
    u32 cbase = ((cnt >> 2) & 15) * 0x4000, sbase = ((cnt >> 8) & 31) * 0x800;
    u32 tiles_w = (u32)size / 8, map_bytes = tiles_w * tiles_w * (ext ? 2 : 1);
    const u16 *pal = ext && (dispcnt & (1u << 30)) ? v->bg_ext[n] : (const u16 *)(g_pal + 0x400);
    u32 key = cnt | (u32)type << 16 | (dispcnt & (1u << 30) ? 1u << 20 : 0);
    /* the race map hardly ever changes: map and palette are checked every 4th frame, the tiles
     * every 32nd (and whenever the map changed) */
    if (t->valid && t->key == key && (frame_no & 3)) return 1;
    u32 mh = hash_words(v, sbase, map_bytes);
    u32 ph = hash_run((const u32 *)pal, (ext && (dispcnt & (1u << 30)) ? 16 * 256 : 256) / 2, 2166136261u);
    u32 th = t->tile_hash;
    if (!t->valid || t->key != key || t->map_hash != mh || (frame_no & 31) == 0)
        th = hash_words(v, cbase, (ext ? 1024u : 256u) * 64);
    if (t->valid && t->key == key && t->map_hash == mh && t->tile_hash == th) {
        if (t->pal_hash == ph) return 1;
        /* only the colours changed (Tick-Tock Clock cycles its map's palette every 4 to 8 frames):
         * a T8 layer's texels are palette indices, so its CLUT is all that changes. Rebuilding both
         * 512x512 layers each time took 18.8 ms a frame on the Go, a 95 ms frame every second. */
        if (!t->t16) {
            clut_fill(n, pal + t->pal_ofs);
            t->pal_hash = ph;
            return 1;
        }
    }
    /* one palette for every tile: T8 and a CLUT; several: 16-bit texels */
    int t16 = 0, pal_ofs = 0;
    if (ext) {
        u32 p0 = *(const u16 *)bgp(v, sbase) >> 12;
        for (u32 i = 0; i < tiles_w * tiles_w && !t16; i++)
            if ((*(const u16 *)bgp(v, sbase + i * 2) >> 12) != p0) t16 = 1;
        if (!t16) pal_ofs = (int)p0 * 256, pal += pal_ofs;
    }
    u8 *tex = tex_mem[n - 2];
    for (u32 ty = 0; ty < tiles_w; ty++)
        for (u32 tx = 0; tx < tiles_w; tx++) {
            u32 e = ext ? *(const u16 *)bgp(v, sbase + (ty * tiles_w + tx) * 2) : *bgp(v, sbase + ty * tiles_w + tx);
            u32 tile = ext ? e & 0x3FF : e;
            int hf = ext && (e & 0x400), vf = ext && (e & 0x800);
            const u8 *src = bgp(v, cbase + tile * 64);
            const u16 *tp = pal + (ext ? (e >> 12) * 256 : 0);
            for (int y = 0; y < 8; y++) {
                const u8 *row = src + (vf ? 7 - y : y) * 8;
                u32 o = (ty * 8 + y) * (u32)size + tx * 8;
                for (int x = 0; x < 8; x++) {
                    u8 c = row[hf ? 7 - x : x];
                    if (t16) ((u16 *)tex)[o + x] = c ? (tp[c] | 0x8000) : 0;
                    else tex[o + x] = c;
                }
            }
        }
    sceKernelDcacheWritebackRange(tex, (u32)size * size * (t16 ? 2 : 1));
    /* the track's bounds: texels of the rarer colours; the most common ones (adding up to 70% of
     * the layer: transparency and the field around the track) are left out */
    static u8 common_ix[256];
    memset(common_ix, 0, sizeof common_ix);
    u32 bg = 0;
    if (!t16) {
        static u32 hist[256];
        memset(hist, 0, sizeof hist);
        u32 total = 0;
        for (int i = 0; i < size * size; i += 5) hist[tex[i]]++, total++;
        for (u32 covered = 0; covered < total * 7 / 10;) {
            u32 best = 0;
            for (int i = 1; i < 256; i++)
                if (!common_ix[i] && hist[i] > hist[best]) best = (u32)i;
            if (common_ix[best]) break;
            common_ix[best] = 1, covered += hist[best], bg++;
        }
        common_ix[0] = 1;
    }
    t->bx0 = t->by0 = size, t->bx1 = t->by1 = 0;
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            u32 c = t16 ? ((u16 *)tex)[y * size + x] : tex[y * size + x];
            int on = t16 ? c != 0 : !common_ix[c];
            if (!on) continue;
            if (x < t->bx0) t->bx0 = x;
            if (x >= t->bx1) t->bx1 = x + 1;
            if (y < t->by0) t->by0 = y;
            if (y >= t->by1) t->by1 = y + 1;
        }
    if (!t16) clut_fill(n, pal);
    t->key = key, t->map_hash = mh, t->tile_hash = th, t->pal_hash = ph;
    t->size = size, t->t16 = t16, t->valid = 1, t->pal_ofs = pal_ofs;
    return 1;
}

/* Sutherland-Hodgman against one texture edge: keep vertices with s * (coord - lim) >= 0 */
static int clip(const TV *in, int n, TV *out, int use_v, float lim, float sgn) {
    int m = 0;
    for (int i = 0; i < n; i++) {
        const TV *a = &in[i], *b = &in[(i + 1) % n];
        float da = sgn * ((use_v ? a->v : a->u) - lim), db = sgn * ((use_v ? b->v : b->u) - lim);
        if (da >= 0) out[m++] = *a;
        if ((da >= 0) != (db >= 0)) {
            float k = da / (da - db);
            out[m++] = (TV){a->u + (b->u - a->u) * k, a->v + (b->v - a->v) * k, a->x + (b->x - a->x) * k,
                            a->y + (b->y - a->y) * k, 0};
        }
    }
    return m;
}

static void disc(float cx, float cy, float r, u32 color) {
    CV *v = sceGuGetMemory((SEGS + 2) * sizeof(CV));
    v[0] = (CV){color, cx, cy, 0};
    for (int i = 0; i <= SEGS; i++) v[i + 1] = (CV){color, cx + r * ring_c[i], cy + r * ring_s[i], 0};
    sceGuDrawArray(GU_TRIANGLE_FAN, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, SEGS + 2, 0, v);
}

static void draw_layer(int n, u16 cnt, float cx, float cy, float k) {
    const LayerTex *t = &lt[n - 2];
    u32 r = 0x1020 + 0x10 * (n - 2);
    float pa = (s16)IO16(r), pb = (s16)IO16(r + 2), pc = (s16)IO16(r + 4), pd = (s16)IO16(r + 6);
    float x0 = ((s32)(IO32(r + 8) << 4)) >> 4, y0 = ((s32)(IO32(r + 12) << 4)) >> 4;
    TV a[SEGS + 8], b[SEGS + 8];
    for (int i = 0; i < SEGS; i++) {
        float sx = 128 + R_DS * ring_c[i], sy = 96 - AHEAD + R_DS * ring_s[i];
        a[i] = (TV){(x0 + pa * sx + pb * sy) / 256.0f, (y0 + pc * sx + pd * sy) / 256.0f, cx + (sx - 128) * k,
                    cy + (sy - 96 + AHEAD) * k, 0};
    }
    int m = SEGS;
    if (!(cnt & 0x2000)) { /* no wraparound: only the layer's own area */
        float s = (float)t->size;
        m = clip(a, m, b, 0, 0, 1);
        m = clip(b, m, a, 0, s, -1);
        m = clip(a, m, b, 1, 0, 1);
        m = clip(b, m, a, 1, s, -1);
        if (m < 3) return;
    }
    TV *v = sceGuGetMemory(m * sizeof(TV));
    memcpy(v, a, m * sizeof(TV));
    u8 *tex = tex_mem[n - 2];
    if (t->t16) {
        sceGuTexMode(GU_PSM_5551, 0, 0, 0);
    } else {
        sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
        sceGuClutLoad(32, tex_clut[n - 2]);
        sceGuTexMode(GU_PSM_T8, 0, 0, 0);
    }
    sceGuTexImage(0, t->size, t->size, t->size, tex);
    sceGuTexWrap((cnt & 0x2000) ? GU_REPEAT : GU_CLAMP, (cnt & 0x2000) ? GU_REPEAT : GU_CLAMP);
    sceGuDrawArray(GU_TRIANGLE_FAN, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, m, 0, v);
}

void radar_draw(float cx, float cy, float r) {
    if (!frame_no)
        for (int i = 0; i <= SEGS; i++) ring_c[i] = cosf(i * (6.2831853f / SEGS)), ring_s[i] = sinf(i * (6.2831853f / SEGS));
    frame_no++;
    u32 dispcnt = IO32(0x1000);
    Gpu2dVram m, s;
    gpu2d_map_vram(&m, &s);
    float k = r / R_DS;
    sceGuDisable(GU_TEXTURE_2D);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    disc(cx, cy, r + 2, 0xE0F0F0F0u);
    u16 backdrop = *(const u16 *)(g_pal + 0x400);
    disc(cx, cy, r, (c8888(backdrop) & 0x00FFFFFFu) | 0xD0000000u);
    sceGuDisable(GU_BLEND);
    /* map layers, back to front: higher priority value first, then the higher layer number */
    int order[2] = {3, 2};
    if ((IO16(0x100C) & 3) > (IO16(0x100E) & 3)) order[0] = 2, order[1] = 3;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0x7F, 0xFF);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    for (int i = 0; i < 2; i++) {
        int n = order[i];
        if (!(dispcnt & (0x100u << n))) continue;
        int type = gpu2d_layer_type(1, n);
        if (type == 0) continue;
        u16 cnt = IO16(0x1008 + 2 * n);
        if (layer_texture(&s, n, type, cnt, dispcnt)) draw_layer(n, cnt, cx, cy, k);
    }
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuDisable(GU_ALPHA_TEST);
    /* the karts on the map are drawn by ui_race_hud from the game's state (ui.c) */
}

/* the map's rotation and zoom as the game set it for the disc: DS screen offset from the player
 * = m * (map offset from the player), m = 256 * inverse of BG2's affine matrix */
int radar_map_matrix(float m[4]) {
    float pa = (s16)IO16(0x1020), pb = (s16)IO16(0x1022), pc = (s16)IO16(0x1024), pd = (s16)IO16(0x1026);
    float det = pa * pd - pb * pc;
    if (det == 0) return 0;
    m[0] = 256 * pd / det, m[1] = -256 * pb / det, m[2] = -256 * pc / det, m[3] = 256 * pa / det;
    return 1;
}

/* The whole track in a box (SELECT's second mode): both map layers at one scale, fitted to the
 * texels they use. A layer's place in map pixels comes from the game's own scroll of it around the
 * player (map = texture + offset), so (px, pz), the player in map pixels, is needed. The mapping
 * map -> screen is returned in map_out: screen = (map - (m[0], m[1])) * m[2] + (x, y). */
int radar_draw_full(float x, float y, float w, float h, float px, float pz, const float *bounds, float map_out[3]) {
    if (!frame_no)
        for (int i = 0; i <= SEGS; i++) ring_c[i] = cosf(i * (6.2831853f / SEGS)), ring_s[i] = sinf(i * (6.2831853f / SEGS));
    frame_no++;
    u32 dispcnt = IO32(0x1000);
    Gpu2dVram m, sv;
    gpu2d_map_vram(&m, &sv);
    static float off[2][2];
    int use[2] = {0, 0};
    float b0x = 1e9f, b0y = 1e9f, b1x = -1e9f, b1y = -1e9f;
    for (int n = 2; n <= 3; n++) {
        if (!(dispcnt & (0x100u << n))) continue;
        int type = gpu2d_layer_type(1, n);
        if (type == 0) continue;
        u16 cnt = IO16(0x1008 + 2 * n);
        if (!layer_texture(&sv, n, type, cnt, dispcnt)) continue;
        const LayerTex *t = &lt[n - 2];
        if (t->bx1 <= t->bx0) continue;
        u32 r = 0x1020 + 0x10 * (n - 2);
        float pa = (s16)IO16(r), pb = (s16)IO16(r + 2), pc = (s16)IO16(r + 4), pd = (s16)IO16(r + 6);
        float x0 = ((s32)(IO32(r + 8) << 4)) >> 4, y0 = ((s32)(IO32(r + 12) << 4)) >> 4;
        float cu = (x0 + pa * 128 + pb * 96) / 256.0f, cv = (y0 + pc * 128 + pd * 96) / 256.0f;
        off[n - 2][0] = 8 * floorf((px - cu) / 8 + 0.5f), off[n - 2][1] = 8 * floorf((pz - cv) / 8 + 0.5f);
        use[n - 2] = 1;
        float ax = off[n - 2][0] + t->bx0, ay = off[n - 2][1] + t->by0, ex = off[n - 2][0] + t->bx1, ey = off[n - 2][1] + t->by1;
        if (ax < b0x) b0x = ax;
        if (ay < b0y) b0y = ay;
        if (ex > b1x) b1x = ex;
        if (ey > b1y) b1y = ey;
    }
    if (bounds) b0x = bounds[0], b0y = bounds[1], b1x = bounds[2], b1y = bounds[3];
    sceGuDisable(GU_TEXTURE_2D);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    CV *bg = sceGuGetMemory(2 * sizeof(CV));
    bg[0] = (CV){0xA0402010u, x, y, 0};
    bg[1] = (CV){0xA0402010u, x + w, y + h, 0};
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, bg);
    sceGuDisable(GU_BLEND);
    if (b1x <= b0x || b1y <= b0y) return 0;
    float k = (w - 8) / (b1x - b0x) < (h - 8) / (b1y - b0y) ? (w - 8) / (b1x - b0x) : (h - 8) / (b1y - b0y);
    float ox = x + (w - (b1x - b0x) * k) / 2, oy = y + (h - (b1y - b0y) * k) / 2;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0x7F, 0xFF);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    int order[2] = {3, 2};
    if ((IO16(0x100C) & 3) > (IO16(0x100E) & 3)) order[0] = 2, order[1] = 3;
    sceGuScissor((int)x, (int)y, (int)w, (int)h);
    for (int i = 0; i < 2; i++) {
        int n = order[i];
        if (!use[n - 2]) continue;
        const LayerTex *t = &lt[n - 2];
        u8 *tex = tex_mem[n - 2];
        if (t->t16) {
            sceGuTexMode(GU_PSM_5551, 0, 0, 0);
        } else {
            sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
            sceGuClutLoad(32, tex_clut[n - 2]);
            sceGuTexMode(GU_PSM_T8, 0, 0, 0);
        }
        sceGuTexImage(0, t->size, t->size, t->size, tex);
        sceGuTexWrap(GU_CLAMP, GU_CLAMP);
        TV *v = sceGuGetMemory(2 * sizeof(TV));
        float sx0 = ox + (off[n - 2][0] + t->bx0 - b0x) * k, sy0 = oy + (off[n - 2][1] + t->by0 - b0y) * k;
        v[0] = (TV){(float)t->bx0, (float)t->by0, sx0, sy0, 0};
        v[1] = (TV){(float)t->bx1, (float)t->by1, sx0 + (t->bx1 - t->bx0) * k, sy0 + (t->by1 - t->by0) * k, 0};
        sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
    }
    sceGuScissor(0, 0, 480, 272);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_TEXTURE_2D);
    map_out[0] = b0x - (ox - x) / k, map_out[1] = b0y - (oy - y) / k, map_out[2] = k;
    return 1;
}
