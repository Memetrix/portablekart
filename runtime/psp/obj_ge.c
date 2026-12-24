/* 2D-engine sprites (OBJ) on the GE: each visible OAM entry is decoded into a small texture and
 * drawn as one quad (two triangles when affine), one priority at a time so the caller can put them
 * between the BG layers. */
#include <pspgu.h>
#include <pspkernel.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "gpu2d.h"
#include "obj_ge.h"
#include "gecheck.h"

#define ARENA (g_low_mem ? 128u * 1024 : 512u * 1024)
static u8 *arena[2];
u32 g_obj_peak; /* the most of it a frame asked for */
static u32 __attribute__((aligned(64))) clut[2][256];

static const u8 obj_w[4][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}, {8, 8, 8, 8}};
static const u8 obj_h[4][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}, {8, 8, 8, 8}};

/* per engine, for the frame being built */
static struct {
    Gpu2dVram v;
    u32 used; /* arena bytes */
} eng[2];

/* Decoded paletted sprites are kept across frames (the HUD barely changes): an entry is found by
 * the sprite's layout and a hash of its tile data, so only new or changed sprites are decoded. */
#define CACHE_SLOTS 96
#define SLOT_BYTES 4096 /* a 64x64 sprite at 8 bits */
static u8 (*cache_mem)[SLOT_BYTES];
void obj_ge_alloc(void) {
    cache_mem = big_alloc(CACHE_SLOTS * SLOT_BYTES);
    for (int i = 0; i < 2; i++) arena[i] = big_alloc(ARENA);
}
static struct {
    u32 key, hash, used; /* used: frame stamp; 0 = free */
} cache[CACHE_SLOTS];
static u32 cache_frame = 1;

static u32 c_hits, c_misses;

/* 16:9 race HUD (obj_ge_draw_hud): sprites keep the DS scale and move to the screen's corners.
 * In the top and bottom bands a sprite left of the middle sticks to the left edge, one right of it
 * to the right edge; everything else (countdown, banners) is centred. 0: no anchoring. */
static float hud_s;
static int hud_clipped; /* the item slot's scissor is on */

/* The race HUD's cheaper path (mkds_hud_fast, or the profile's A/B: g_hud_alt), the same picture:
 * the sprites the DS shows nowhere (wholly off its 256x192 screen: the game parks most of its OAM
 * there, 82 of 111 in a VS race) skipped; each sprite's tiles hashed once a frame however many OAM
 * entries use them; the palette's hash for the 2x copies taken once a frame; GE state (texture mode,
 * filter, blending, the CLUT) sent only when it changes. */
const char *plat_game_dir(void);
static int hud_fast_sw = -1;
static int hud_fast; /* this frame's race HUD takes it */
static u32 clut_hash[2];
#define MEMO_N 32
static struct {
    u32 key, hash;
    int slot;
} memo[MEMO_N];
static int memo_n;

/* The race HUD's sprites recorded once as a GE sub-list and replayed while nothing they are drawn
 * from changed (obj_ge_draw_hud): the game rewrites its OAM every frame with the same entries, so most
 * race frames draw the very list the last one drew (a host race: 4 frames in 5). What the sprites are
 * drawn from: the OAM (positions, tiles, flips, the affine matrices, and with them the banners and the
 * corners), the OBJ palette, DISPCNT, BLDALPHA, the VRAM mapping, the scale, and each sprite's tiles (a
 * replay checks their hashes as the sprite cache does). The recording points into the sprite cache
 * and the 2x copies, which only this file and hud_up.c write: any other sprite drawing (obj_gen) ends
 * it. A sprite drawn from the arena or in direct colour is not checked by hash, so a frame with one is
 * not kept. Recorded in the frame's list as it is built (the GE finished the previous frame's before
 * plat_frame runs: psp/main.c ge_present at the VBlank), two buffers all the same. libgu writes the
 * recording through the uncached view: the buffers are 64-byte aligned and whole lines (ui.c's places
 * column: a cached variable sharing a line with one corrupted it on the Go). Inside the call list
 * libgu's own sceGuScissor sends nothing (its scissor state is per context and the sub-list's is off),
 * so the item slot's scissor is sent as the same four words directly (hud_scissor). */
static u32 obj_gen; /* bumped by every sprite drawing but a replay */
#define HREC_WORDS 10240 /* 128 sprites at most 56 words each, 4 passes' state: ~7.3k */
static unsigned int __attribute__((aligned(64))) hrec_list[2][HREC_WORDS];
#define HREC_TILES 128
static struct {
    u32 oam[256];
    u16 pal[256];
    u32 dispcnt, bld, gen, ntiles;
    float s;
    int valid, buf, drawn, recording, bad;
    u32 tile_key[HREC_TILES], tile_hash[HREC_TILES];
    GECHECK(u32 cmds;) /* the checker's hash of the recording's calls */
} hrec;
static u32 hrec_replays, hrec_records;
void obj_ge_hud_stats(u32 *replays, u32 *records) { *replays = hrec_replays, *records = hrec_records; hrec_replays = hrec_records = 0; }
static void hud_scissor(int x, int y, int w, int h) {
    if (!hrec.recording) {
        sceGuScissor(x, y, w, h);
        return;
    }
    /* what libgu's sceGuScissor sends in a context with the scissor on: the corners, then the region */
    u32 x1 = (u32)(x + w - 1), y1 = (u32)(y + h - 1);
    sceGuSendCommandi(212, (int)(((u32)y << 10 | (u32)x) & 0xFFFFFF));
    sceGuSendCommandi(213, (int)((y1 << 10 | x1) & 0xFFFFFF));
    sceGuSendCommandi(21, 0);
    sceGuSendCommandi(22, (int)((y1 << 10 | x1) & 0xFFFFFF));
}

/* The item slot (DS 6..40 square at the top left): the roulette scrolls its items above and below
 * the frame, so the slot's sprites go to the left edge whatever their height and are clipped to the
 * frame (audit A24). */
/* the item slot's sprites: the roulette, and the box's pickup spin that starts at the slot and
 * reaches up and right of it (I2) */
static int in_item_slot(int x0, int x1, int y0, int y1) {
    return (x1 <= 64 && (y0 + y1) / 2 < 76 && y1 > -32) || (x0 < 96 && y0 < 80 && y1 > -32); /* pieces flying off the box: clipped to the slot */
}

#include "hud_up.h"
static int band_banner[2]; /* this frame the top / bottom band holds a banner (an OBJ across the middle) */
static float hud_origin(int x0, int x1, int y0, int y1) {
    int cy = (y0 + y1) / 2;
    if ((cy < 48 && band_banner[0]) || (cy >= 144 && band_banner[1])) return 240 - 128 * hud_s; /* kept whole */
    if (in_item_slot(x0, x1, y0, y1)) return 0;
    if (cy < 48 || cy >= 144) {
        if (x1 <= 112) return 0;
        if (x0 >= 144) return 480 - 256 * hud_s;
    }
    return 240 - 128 * hud_s;
}

/* obj_ge_draw_region: only sprites whose centre lies in the region are drawn */
static const ObjRegion *rgn;

static int in_region(int x, int y, int w, int h) {
    int cx = x + w / 2, cy = y + h / 2;
    if (cx < rgn->x0 || cx >= rgn->x1 || cy < rgn->y0 || cy >= rgn->y1) return 0;
    if (rgn->r) {
        float dx = cx - rgn->ax, dy = cy - rgn->ay;
        if (dx * dx + dy * dy > (float)rgn->r * rgn->r) return 0;
    }
    return 1;
}

void obj_ge_stats(u32 *reused, u32 *decoded) {
    *reused = c_hits, *decoded = c_misses;
    c_hits = c_misses = 0;
}

static u32 c8888(u16 c) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | 0xFF000000u;
}

static inline u8 *obj_vram(int sub, u32 off) {
    const Gpu2dVram *v = &eng[sub].v;
    return v->obj[(off >> 14) & v->obj_mask] + (off & 0x3FFF);
}

/* the hash of a paletted sprite's tiles (the sprite cache's tag with its layout key) */
static u32 tile_hash(int sub, u32 tile, int w, int h, int bpp8, int map1d, u32 bound) {
    /* rotate-xor and a sum: cheap on the Allegrex (rotr, no multiply per word) */
    u32 hx = 0, hs = 0;
#define MIX(word) (hx = ((hx << 5) | (hx >> 27)) ^ (word), hs += (word))
    if (map1d) { /* the sprite's tiles are one run of OBJ VRAM */
        u32 a = tile * bound, end = a + (u32)w * h / (bpp8 ? 1 : 2);
        while (a < end) {
            const u32 *q = (const u32 *)obj_vram(sub, a);
            u32 n4 = ((a | 0x3FFF) + 1 < end ? (a | 0x3FFF) + 1 : end) - a;
            for (u32 k = 0; k < n4 / 4; k++) MIX(q[k]);
            a += n4;
        }
    } else {
        for (int y = 0; y < h; y++)
            for (int tx = 0; tx < w; tx += 8) {
                const u32 *q = (const u32 *)obj_vram(sub, (tile + (u32)(y >> 3) * 32 + (u32)(tx >> 3) * (bpp8 ? 2 : 1)) * 32 + (y & 7) * (bpp8 ? 8 : 4));
                MIX(q[0]);
                if (bpp8) MIX(q[1]);
            }
    }
#undef MIX
    return hx ^ (hs * 2654435761u);
}

void obj_ge_begin(int sub, const Gpu2dVram *v) {
    obj_gen++;
    hud_up_init(); /* its switch file read at boot, never in a race */
    if (hud_fast_sw < 0) {
        char path[300];
        snprintf(path, sizeof path, "%s/mkds_hud_fast", plat_game_dir());
        SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        hud_fast_sw = 1; /* on unless the file says 0 (measured on the Go: 0.5 ms of the list build, the same picture) */
        if (fd >= 0) {
            char t[4] = {0};
            sceIoRead(fd, t, 3);
            sceIoClose(fd);
            hud_fast_sw = t[0] != '0';
        }
    }
    eng[sub].v = *v;
    eng[sub].used = 0;
    if (!sub) cache_frame++;
    memo_n = 0;
    const u16 *pal = (const u16 *)(g_pal + (sub ? 0x600 : 0x200));
    u32 *cl = clut[sub];
    cl[0] = 0;
    for (int i = 1; i < 256; i++) cl[i] = c8888(pal[i]);
    sceKernelDcacheWritebackRange(cl, 1024);
    if (hud_fast) clut_hash[sub] = hud_up_clut_hash(cl);
}

typedef struct {
    float u, v;
    float x, y, z;
} TV2;

int obj_ge_draw_prio(int sub, int prio, float ox, float oy, float sx, float sy) {
    u32 io = sub ? 0x1000 : 0;
    u32 dispcnt = IO32(io);
    if (!(dispcnt & 0x1000)) return 0;
    obj_gen++;
    u8 *ar = arena[sub];
    const u16 *oam = (const u16 *)(g_oam + (sub ? 0x400 : 0));
    const u16 *ext = (dispcnt & (1u << 31)) ? eng[sub].v.obj_ext : 0;
    int map1d = dispcnt & 0x10;
    u32 bound = map1d ? 32u << ((dispcnt >> 20) & 3) : 32;
    u16 bldalpha = IO16(io + 0x52);
    int eva = bldalpha & 31, evb = (bldalpha >> 8) & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    int drawn = 0, clut_loaded = 0, state = 0;
    int cur_mode = -1, cur_filter = -1, cur_blend = -1; /* hud_fast: the GE state last sent (blend: 0 off, 1 alpha, 2+ BLDALPHA) */
    const void *cur_tex = 0;
    for (int n = 127; n >= 0; n--) {
        u16 a0 = oam[n * 4], a1 = oam[n * 4 + 1], a2 = oam[n * 4 + 2];
        int affine = a0 & 0x100;
        if (!affine && (a0 & 0x200)) continue;
        if (((a2 >> 10) & 3) != prio) continue;
        int mode = (a0 >> 10) & 3;
        if (mode == 2) continue; /* OBJ window */
        int shape = a0 >> 14, size = a1 >> 14;
        if (shape == 3) continue;
        int w = obj_w[shape][size], h = obj_h[shape][size];
        int oy_ = a0 & 0xFF;
        if (oy_ >= 192) oy_ -= 256;
        int ox_ = a1 & 0x1FF;
        if (ox_ >= 256) ox_ -= 512;
        if (rgn) {
            int span = affine && (a0 & 0x200) ? 2 : 1;
            if (!in_region(ox_, oy_, w * span, h * span)) continue;
        }
        if (hud_fast) { /* wholly off the DS's screen: nothing of it shows (the HUD's anchoring keeps that off ours) */
            int span = affine && (a0 & 0x200) ? 2 : 1;
            if (oy_ + h * span <= 0 || oy_ >= 192 || ox_ + w * span <= 0 || ox_ >= 256) continue;
        }
        int bpp8 = a0 & 0x2000;
        u32 tile = a2 & 0x3FF;
        int palno = a2 >> 12;
        int direct = mode == 3 || (bpp8 && ext);
        int bw = w < 16 ? 16 : w; /* GE buffer width: 16 bytes at least */
        u32 bytes = (u32)bw * h * (direct ? 2 : 1);
        if (eng[sub].used + bytes > g_obj_peak) g_obj_peak = eng[sub].used + bytes;
        if (eng[sub].used + bytes > ARENA) break;
        if (!state) {
            cur_mode = cur_filter = cur_blend = -1, cur_tex = 0;
            sceGuEnable(GU_TEXTURE_2D);
            sceGuEnable(GU_ALPHA_TEST);
            sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
            sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
            sceGuTexFilter(GU_NEAREST, GU_NEAREST);
            sceGuTexWrap(GU_CLAMP, GU_CLAMP);
            state = 1;
        }
        /* where the decoder reads the tile row of sprite row y, tile column tx (paletted) */
#define TILE_ROW(y, tx)                                                                                                \
    ((map1d ? tile * bound + (u32)(((y) >> 3) * (w >> 3) + ((tx) >> 3)) * (bpp8 ? 64 : 32)                              \
            : (tile + (u32)((y) >> 3) * 32 + (u32)((tx) >> 3) * (bpp8 ? 2 : 1)) * 32) +                                   \
     ((y) & 7) * (bpp8 ? 8 : 4))
        u8 *tex = 0;
        int fresh = 1, slot_i = -1;
        u32 slot_key = 0, slot_hash = 0;
        if (mode != 3 && !direct && bytes <= SLOT_BYTES) {
            u32 key = tile | (u32)shape << 10 | (u32)size << 12 | (bpp8 ? 1u << 14 : 0) | (u32)palno << 15 |
                      (map1d ? bound << 19 : 0) | (u32)sub << 31;
            int mi = -1;
            if (hud_fast)
                for (int i = 0; i < memo_n; i++)
                    if (memo[i].key == key) {
                        mi = i;
                        break;
                    }
            if (mi >= 0) { /* the same tiles already hashed this frame (and kept in their slot for it) */
                slot_i = memo[mi].slot, slot_key = key, slot_hash = memo[mi].hash;
                tex = cache_mem[slot_i], fresh = 0, c_hits++;
                goto hashed;
            }
            u32 hh = tile_hash(sub, tile, w, h, bpp8, map1d, bound);
            if (hrec.recording) {
                if (hrec.ntiles < HREC_TILES) hrec.tile_key[hrec.ntiles] = key, hrec.tile_hash[hrec.ntiles++] = hh;
                else hrec.bad = 1;
            }
            /* open hash over the slots; a slot not drawn this frame can be replaced */
            u32 home = ((key ^ hh) * 2654435761u) >> 25; /* 0..127 */
            int found = -1, victim = -1;
            u32 oldest = 0xFFFFFFFFu;
            for (int probe = 0; probe < 8; probe++) {
                int i = (int)((home + probe) % CACHE_SLOTS);
                if (cache[i].used && cache[i].key == key && cache[i].hash == hh) {
                    found = i;
                    break;
                }
                if (cache[i].used != cache_frame && cache[i].used < oldest) oldest = cache[i].used, victim = i;
            }
            if (found >= 0) {
                cache[found].used = cache_frame;
                tex = cache_mem[found];
                fresh = 0;
                slot_i = found;
            } else if (victim >= 0) {
                cache[victim].key = key, cache[victim].hash = hh, cache[victim].used = cache_frame;
                tex = cache_mem[victim];
                slot_i = victim;
            }
            slot_key = key, slot_hash = hh;
            if (fresh) c_misses++;
            else c_hits++;
            if (hud_fast && slot_i >= 0 && memo_n < MEMO_N) memo[memo_n].key = key, memo[memo_n].hash = hh, memo[memo_n++].slot = slot_i;
        }
    hashed:
        if (!tex || slot_i < 0) hrec.bad |= hrec.recording; /* drawn from the arena (or in direct colour): no hash checks it */
        if (!tex) {
            tex = ar + eng[sub].used;
            eng[sub].used += (bytes + 63) & ~63u;
        }
        /* decode: 8 pixels per tile row for the paletted cases */
        if (fresh && mode != 3 && !direct) {
            for (int y = 0; y < h; y++)
                for (int tx = 0; tx < w; tx += 8) {
                    u8 *o = tex + y * bw + tx;
                    if (bpp8) {
                        memcpy(o, obj_vram(sub, TILE_ROW(y, tx)), 8);
                    } else {
                        const u8 *s = obj_vram(sub, TILE_ROW(y, tx));
                        u32 bank = (u32)palno * 16;
                        for (int k = 0; k < 4; k++) {
                            u32 b = s[k], lo = b & 15, hi = b >> 4;
                            o[2 * k] = (u8)(lo ? bank + lo : 0);
                            o[2 * k + 1] = (u8)(hi ? bank + hi : 0);
                        }
                    }
                }
        } else if (fresh)
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    u16 col = 0;
                    if (mode == 3) {
                        u32 mx = (dispcnt & 0x20) ? 0x1F : 0xF; /* 2D: a bitmap 128 dots wide (bit 5: 256) */
                        u32 addr = (dispcnt & 0x40) ? tile * (128u << ((dispcnt >> 22) & 1)) + (u32)(y * w + x) * 2 /* (bitmap 1D: bit 6) */
                                         : (tile & mx) * 0x10 + (tile & ~mx) * 0x80 + (u32)y * ((dispcnt & 0x20) ? 512 : 256) + (u32)x * 2;
                        const u8 *s = obj_vram(sub, addr);
                        u16 c = (u16)(s[0] | s[1] << 8);
                        col = (c & 0x8000) ? c : 0;
                    } else {
                        u32 t;
                        if (map1d) t = tile * bound + (u32)((y >> 3) * (w >> 3) + (x >> 3)) * 64;
                        else t = (tile + (u32)(y >> 3) * 32 + (u32)(x >> 3) * 2) * 32;
                        u32 idx = *obj_vram(sub, t + (y & 7) * 8 + (x & 7));
                        col = idx ? (ext[palno * 256 + idx] | 0x8000) : 0;
                    }
                    ((u16 *)tex)[y * bw + x] = col;
                }
#undef TILE_ROW
        GECHECK(gecheck_obj(sub, n, a0, a1, a2, w, h, bw, tex, direct, clut[sub]));
        if (fresh) sceKernelDcacheWritebackRange(tex, bytes);
        float us = 1; /* texels per sprite pixel */
        int up_rgba = 0;
        if (hud_fast) { /* the state the path below sends, sent only where it changes */
            const u8 *up = 0;
            if (sx > 1.05f || sy > 1.05f) {
                if (direct) up = hud_up_direct(tex, bw, h), up_rgba = 1;
                else if (slot_i >= 0 || bytes > SLOT_BYTES) up = hud_up_texture_ch(tex, bw, h, slot_i, slot_key, slot_hash, clut[sub], clut_hash[sub], &up_rgba);
            }
            if (!direct && !clut_loaded) {
                sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
                sceGuClutLoad(32, clut[sub]);
                clut_loaded = 1;
            }
            int tm = up && up_rgba ? GU_PSM_8888 : direct ? GU_PSM_5551 : GU_PSM_T8;
            if (tm != cur_mode) sceGuTexMode(tm, 0, 0, 0), cur_mode = tm;
            const void *img = up ? (const void *)up : (const void *)tex;
            if (img != cur_tex) {
                if (up) sceGuTexImage(0, bw * 2, h * 2, bw * 2, up);
                else sceGuTexImage(0, bw, h, bw, tex);
                cur_tex = img;
            }
            int fl = up ? GU_LINEAR : GU_NEAREST;
            if (fl != cur_filter) sceGuTexFilter(fl, fl), cur_filter = fl;
            if (up) us = 2;
            int bl = mode == 1 ? 2 : up && up_rgba ? 1 : 0;
            if (bl != cur_blend) {
                if (!bl) sceGuDisable(GU_BLEND);
                else {
                    if (cur_blend <= 0) sceGuEnable(GU_BLEND);
                    if (bl == 1) sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
                    else {
                        u32 fa = (u32)(eva * 255 / 16), fb = (u32)(evb * 255 / 16);
                        sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, fa | fa << 8 | fa << 16, fb | fb << 8 | fb << 16);
                    }
                }
                cur_blend = bl;
            }
            goto geometry;
        }
        if (direct) {
            sceGuTexMode(GU_PSM_5551, 0, 0, 0);
        } else {
            if (!clut_loaded) {
                sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
                sceGuClutLoad(32, clut[sub]);
                clut_loaded = 1;
            }
            sceGuTexMode(GU_PSM_T8, 0, 0, 0);
        }
        /* every sprite drawn larger than the DS drew it gets the smooth copy (hud_up.c) */
        const u8 *up = 0;
        if (sx > 1.05f || sy > 1.05f) {
            if (direct) up = hud_up_direct(tex, bw, h), up_rgba = 1;
            else if (slot_i >= 0 || bytes > SLOT_BYTES) up = hud_up_texture(tex, bw, h, slot_i, slot_key, slot_hash, clut[sub], &up_rgba);
        }
        if (up) {
            GECHECK(gecheck_up(w, h, bw, tex, direct, clut[sub], up, up_rgba));
            if (up_rgba) { /* colours already resolved; its soft edges blend */
                sceGuTexMode(GU_PSM_8888, 0, 0, 0);
                if (mode != 1) {
                    sceGuEnable(GU_BLEND);
                    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
                }
            }
            sceGuTexImage(0, bw * 2, h * 2, bw * 2, up);
            sceGuTexFilter(GU_LINEAR, GU_LINEAR);
            us = 2;
        } else {
            sceGuTexImage(0, bw, h, bw, tex);
            sceGuTexFilter(GU_NEAREST, GU_NEAREST);
        }
        /* geometry */
        if (mode == 1) { /* semi-transparent: blended with what is under it by BLDALPHA */
            u32 fa = (u32)(eva * 255 / 16), fb = (u32)(evb * 255 / 16);
            sceGuEnable(GU_BLEND);
            sceGuBlendFunc(GU_ADD, GU_FIX, GU_FIX, fa | fa << 8 | fa << 16, fb | fb << 8 | fb << 16);
        }
    geometry:
        if (hud_s) {
            int span = affine && (a0 & 0x200) ? 2 : 1;
            ox = hud_origin(ox_, ox_ + w * span, oy_, oy_ + h * span);
            int slot = in_item_slot(ox_, ox_ + w * span, oy_, oy_ + h * span) && !band_banner[0]; /* a banner's letters are not the slot's roulette */
            if (slot != hud_clipped) {
                /* the box's frame runs from 6 to 42 (its right and bottom edges were cut at 40); the
                 * roulette stays inside it */
                if (slot) hud_scissor((int)(6 * hud_s), (int)(6 * hud_s), (int)(37 * hud_s + 0.5f), (int)(37 * hud_s + 0.5f));
                else hud_scissor(0, 0, 480, 272);
                hud_clipped = slot;
            }
        }
        if (!affine) {
            float u0 = (a1 & 0x1000) ? w * us : 0, u1 = (a1 & 0x1000) ? 0 : w * us;
            float v0 = (a1 & 0x2000) ? h * us : 0, v1 = (a1 & 0x2000) ? 0 : h * us;
            TV2 *v = sceGuGetMemory(2 * sizeof(TV2));
            v[0] = (TV2){u0, v0, ox + ox_ * sx, oy + oy_ * sy, 0};
            v[1] = (TV2){u1, v1, ox + (ox_ + w) * sx, oy + (oy_ + h) * sy, 0};
            sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
        } else {
            int g = (a1 >> 9) & 31;
            float pa = (s16)oam[g * 16 + 3] / 256.0f, pb = (s16)oam[g * 16 + 7] / 256.0f;
            float pc = (s16)oam[g * 16 + 11] / 256.0f, pd = (s16)oam[g * 16 + 15] / 256.0f;
            int dbl = a0 & 0x200;
            float bwid = dbl ? 2 * w : w, bhei = dbl ? 2 * h : h;
            float cx = ox_ + bwid / 2, cy = oy_ + bhei / 2;
            /* texture point (tx,ty) = M * (screen - centre) + (w/2,h/2): invert for the corners */
            float det = pa * pd - pb * pc;
            if (det == 0) {
                if (mode == 1 && !hud_fast) sceGuDisable(GU_BLEND);
                continue;
            }
            float ia = pd / det, ib = -pb / det, ic = -pc / det, id = pa / det;
            static const float cu[4] = {0, 1, 0, 1}, cvv[4] = {0, 0, 1, 1};
            TV2 q[4];
            for (int k = 0; k < 4; k++) {
                float tx = cu[k] * w - w / 2.0f, ty = cvv[k] * h - h / 2.0f;
                float px = ia * tx + ib * ty + cx, py = ic * tx + id * ty + cy;
                q[k] = (TV2){cu[k] * w * us, cvv[k] * h * us, ox + px * sx, oy + py * sy, 0};
            }
            TV2 *v = sceGuGetMemory(6 * sizeof(TV2));
            v[0] = q[0], v[1] = q[1], v[2] = q[2], v[3] = q[1], v[4] = q[3], v[5] = q[2];
            sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 6, 0, v);
        }
        if ((mode == 1 || up_rgba) && !hud_fast) sceGuDisable(GU_BLEND);
        drawn++;
    }
    if (cur_blend > 0) sceGuDisable(GU_BLEND);
    if (state) sceGuDisable(GU_ALPHA_TEST);
    return drawn;
}

int obj_ge_draw(float sx, float sy, float ox) {
    Gpu2dVram m, s;
    gpu2d_map_vram(&m, &s);
    obj_ge_begin(0, &m);
    int drawn = 0;
    for (int prio = 3; prio >= 0; prio--) drawn += obj_ge_draw_prio(0, prio, ox, 0, sx, sy);
    return drawn;
}

/* A banner (BALLOON BATTLE, an arena's name) is a row of OBJs across the screen: anchoring its
 * letters to the corners one by one tore it apart, so a band where any OBJ crosses the middle
 * (112..144) is drawn whole, centred, that frame. */
static void find_banners(void) {
    const u16 *oam = (const u16 *)g_oam;
    band_banner[0] = band_banner[1] = 0;
    for (int n = 0; n < 128; n++) {
        u16 a0 = oam[n * 4], a1 = oam[n * 4 + 1];
        int affine = a0 & 0x100;
        if (!affine && (a0 & 0x200)) continue;
        int shape = a0 >> 14, size = a1 >> 14;
        if (shape == 3 || ((a0 >> 10) & 3) == 2) continue;
        int w = obj_w[shape][size] * (affine && (a0 & 0x200) ? 2 : 1), h = obj_h[shape][size];
        int oy_ = a0 & 0xFF, ox_ = a1 & 0x1FF;
        if (oy_ >= 192) oy_ -= 256;
        if (ox_ >= 256) ox_ -= 512;
        int cy = oy_ + h / 2;
        if (ox_ < 144 && ox_ + w > 112 && !in_item_slot(ox_, ox_ + w, oy_, oy_ + h)) {
            if (cy < 48) band_banner[0] = 1;
            if (cy >= 144) band_banner[1] = 1;
        }
    }
}

/* the cheaper path on for the race HUD now (the stats line says which a window ran) */
int obj_ge_hud_fast(void) { return hud_fast_sw > 0 || g_hud_alt; }

/* the last recording still draws this frame's sprites (see hrec) */
static int hrec_holds(const Gpu2dVram *m, float s) {
    if (!hrec.valid || hrec.gen != obj_gen || hrec.s != s || hrec.dispcnt != IO32(0) || hrec.bld != IO16(0x52)) return 0;
    if (memcmp(m, &eng[0].v, sizeof *m)) return 0; /* (eng[0].v: the mapping the recording was drawn with) */
    if (memcmp(hrec.oam, g_oam, sizeof hrec.oam) || memcmp(hrec.pal + 1, g_pal + 0x202, 255 * 2)) return 0;
    for (u32 i = 0; i < hrec.ntiles; i++) {
        u32 key = hrec.tile_key[i], shape = (key >> 10) & 3, size = (key >> 12) & 3, bound = (key >> 19) & 0xFFF;
        if (tile_hash(0, key & 0x3FF, obj_w[shape][size], obj_h[shape][size], (key >> 14) & 1, bound != 0, bound) != hrec.tile_hash[i]) return 0;
    }
    return 1;
}

/* the race HUD drawn (and, on its cheaper path, recorded) */
static int hud_draw(const Gpu2dVram *m, float s, int fast) {
    find_banners();
    hud_fast = fast;
    hud_s = s;
    hud_clipped = 0;
    hrec.valid = 0;
    if (fast) { /* recorded as it is drawn */
        hrec.buf ^= 1;
        sceGuStart(GU_CALL, hrec_list[hrec.buf]);
        hrec.recording = 1, hrec.bad = 0, hrec.ntiles = 0;
    }
    GECHECK(u32 cmds0 = gecheck_cmds; gecheck_cmds = 2166136261u);
    obj_ge_begin(0, m);
    int drawn = 0;
    for (int prio = 3; prio >= 0; prio--) drawn += obj_ge_draw_prio(0, prio, 0, 0, s, s);
    GECHECK(hrec.cmds = gecheck_cmds; gecheck_cmds ^= cmds0);
    if (fast) {
        hrec.recording = 0;
        int len = sceGuFinish();
        sceGuCallList(hrec_list[hrec.buf]);
        hrec_records++;
        memcpy(hrec.oam, g_oam, sizeof hrec.oam);
        memcpy(hrec.pal, g_pal + 0x200, sizeof hrec.pal);
        hrec.dispcnt = IO32(0), hrec.bld = IO16(0x52), hrec.s = s, hrec.gen = obj_gen, hrec.drawn = drawn;
        hrec.valid = !hrec.bad && len > 0 && len <= (int)sizeof hrec_list[0];
        if (len > (int)sizeof hrec_list[0]) plat_log("obj_ge: the HUD's recording ran over its buffer (%d bytes)\n", len);
    }
    hud_s = 0;
    hud_fast = 0;
    sceGuScissor(0, 0, 480, 272);
    return drawn;
}

int obj_ge_draw_hud(float s) {
    int fast = obj_ge_hud_fast();
    Gpu2dVram m, sv;
    gpu2d_map_vram(&m, &sv);
    if (fast && hrec_holds(&m, s)) {
#ifdef GE_CHECK
        /* the checker draws the frame anyway: its calls must be the recording's, call for call */
        u32 want = hrec.cmds;
        int want_n = hrec.drawn;
        int n = hud_draw(&m, s, fast);
        gecheck_hud_replay(hrec.cmds == want && n == want_n);
        return n;
#endif
        sceGuCallList(hrec_list[hrec.buf]);
        sceGuScissor(0, 0, 480, 272);
        hrec_replays++;
        return hrec.drawn;
    }
    GECHECK(gecheck_hud_replay(-1));
    return hud_draw(&m, s, fast);
}

int obj_ge_draw_region(int sub, u32 prio_mask, const ObjRegion *r) {
    rgn = r;
    int drawn = 0;
    for (int prio = 3; prio >= 0; prio--)
        if (prio_mask & (1u << prio)) drawn += obj_ge_draw_prio(sub, prio, r->bx - r->ax * r->s, r->by - r->ay * r->s, r->s, r->s);
    rgn = 0;
    return drawn;
}
