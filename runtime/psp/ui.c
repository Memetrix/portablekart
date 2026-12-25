/* Native one-screen UI (docs/design/SPEC.md): the menus drawn by the PSP instead of the two DS
 * screens. One template for every menu: a 28 px header, a body with the DS top screen's 3D scene
 * on the left (x 8..196) and a native panel on the right (x 208..472), and button prompts in the
 * footer at y 252. The game's own menu code keeps running; the panel reads its cursor and its
 * choices from the game's memory and the game's input is the PSP's buttons. */
#include <pspgu.h>
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <psputility.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ui.h"
#include "net.h"
#include "ui_font.h"
#include "ui_soft_font.h"
#include "radar.h"
#include "hud_up.h"

static int map_dirty;
static int vs_cup_after_race; /* VS: the cup screen came after a race (NEXT COURSE), not from the rules */
static int arena_after_race; /* battle: the arena screen came after a match */
static void cfg_save(void);
extern u32 g_keys;                     /* arm7.c: the frame's keys, as the game gets them */
extern volatile int g_mic_blow;        /* mic.c: somebody blows into the microphone */
int psp_mic_heard(void);
static int cfg_autogas(void);
static void cfg_autogas_toggle(void);
static int last_mode = -1; /* the single player mode last chosen (3 battle) */
static int race_over(void);
static int race_laps(void);
/* Shy Guy for one player (RACES: PLAYABLE). He was out of the build while CHANGE DRIVER with him
 * hung the game (audit, t12/t13): that hang was the loader thread's timing (the runtime's idle and
 * timer fixes); with them, pause and post-race CHANGE DRIVER with him reach the driver screen */
#ifndef SHYGUY_OFFERED
#define SHYGUY_OFFERED 1
#endif
static int sg_hover, sg_chosen, sg_dir; /* Shy Guy for one player (shyguy_keys) */
static int sg_relight; /* CHANGE DRIVER from his race: his tile lit when the driver screen comes on the stand-in */
static int sg_fix_ks;   /* CHANGE DRIVER from his race: the kart select state checked on the driver screen */
static int sg_allowed(void);
static int tt_retry_walking; /* the time trials pause's RETRY walk is on (its down must reach the game) */
static int cfg_shyguy(void);
static int cfg_places(void);
static int cfg_rivals(void);
static int cfg_hitfeed(void);
static int cfg_tt_splits(void);
typedef struct { u8 victim, attacker, item, damage; } HitEvent;
extern HitEvent g_hit_events[8] __attribute__((weak)); /* runtime/src/race_rules.c: the last item hits */
extern u32 g_hit_count __attribute__((weak));
static int page_count(int pg);
static int page_lrow(int pg, int r);
static int cfg_vs_courses_all(void);
static int gp_race_index(void);
static int sw_win_cup; /* test switch mkds_win_cup (cfg_boot) */
static int rec_kind = -1, rec_page; /* records: the table open (0 Grand Prix, 1 time trials) and our page */
static int rec_leaving;
static u32 race_menu_at = 0x80000000u; /* the frame a race's menu (pause, after the finish) was last drawn */ /* ○ on the records list: the object goes because the scene ends, not for a table */
static u16 pokes[256][2]; /* test switch mkds_save_poke (cfg_boot) */
static int n_pokes;
static void cfg_map_from_mode(int mode);

static void lay_flush(void);                                   /* layout log (test runs) */
static void skin_preload_step(void);
#define DS_BOX {208 + (264 - 256 * (194.0f / 192.0f)) / 2, 46, 194.0f / 192.0f, 194.0f / 192.0f} /* a DS screen in the right panel, unstretched */
static void skin_race_trim(void);
static void map_trim(void);
static void vs_items_apply(void);
int plat_net_available(void) __attribute__((weak)); /* net.prx loaded (builds with the net layer) */
static void confirm_card(const char *q);                        /* the "start?" card after a first × */                           /* the look layer's art (ui_look.c) */
static void lay_box(float x, float y, float w, float h); /* layout log (test runs) */

/* --- game state ------------------------------------------------------------------------------ */

/* The top-level scene loop (0x0205DD38) keeps three s16 at 0x021653B8: the previous scene, the
 * current one and the requested next one (-1 when none). Scenes seen: 9 boot, 0 title, 11 name
 * entry, 1 menus, 2 race. */
#define SCENE_IDS 0x021653B8u
/* The menus' screen manager (pointer at 0x0217B41C; screen loader 0x020CB618): +8 the previous
 * screen, +0xC the current one. Grand Prix path: 0 main menu, 1 mode, 3, 2, 4 class, 5 driver,
 * 6 kart, 7 cup, 0x1D leaving for the race. */
#define MENU_MGR 0x0217B41Cu

static int is_ram_ptr(u32 p) { return (p >> 22) == (0x02000000u >> 22); }

int ui_scene(void) { return (s16)rd16(SCENE_IDS + 2); }

int ui_menu_screen(void) {
    u32 m = rd32(MENU_MGR);
    return is_ram_ptr(m) ? (int)rd32(m + 0xC) : -1;
}

/* The screens' cursors, found by stepping them and diffing RAM (menu_explore.txt). */
static int mode_cursor(void) { /* 0 Grand Prix .. 4 Mission Run */
    u32 m = rd32(MENU_MGR);
    return is_ram_ptr(m) ? (int)rd16(m + 0x930) : -1;
}
static u32 select_obj(u32 global) { /* the per-screen object the class and driver screens allocate */
    /* a screen's object is told by its class (its first word, the vtable; host runs): a pointer left
     * in the slot to memory the next screen's object reuses is not taken for it */
    static const u32 kind[][2] = {
        {0x021CA3F8, 0x02304508}, {0x02174DF4, 0x023331C8}, {0x02174E3C, 0x022D3794}, {0x0217D340, 0x022F0784},
        {0x0217D344, 0x022CC794}, {0x0217D348, 0x022C8938}, {0x021A9BC0, 0x022E9984}, {0x021A9BD4, 0x022CC794}};
    u32 p = rd32(global);
    if (!is_ram_ptr(p)) return 0;
    /* VS's and battle's driver screens (8, 15) allocate it with a zero first word (PPSSPP: the cursor
     * frame and Shy Guy's tile were missing there) */
    int vs_driver = global == 0x02174DF4 && rd32(p) == 0 && (ui_menu_screen() == 8 || ui_menu_screen() == 15);
    for (u32 i = 0; i < sizeof kind / sizeof kind[0]; i++)
        if (kind[i][0] == global && rd32(p) != kind[i][1] && !vs_driver) return 0;
    return p;
}
static int class_cursor(void) {
    u32 o = select_obj(0x021CA3F8);
    return o ? (int)rd16(o + 0x34) : -1;
}
static int driver_cursor(void) {
    u32 o = select_obj(0x02174DF4);
    return o ? (int)rd16(o + 0x60) : -1;
}
static const signed char driver_slot_id[8] = {0, 7, 4, 6, 2, 1, 5, 3}; /* driver screen cursor -> character id (DS order) */
static int driver_hovered(void) { /* character id under the cursor: the kart select state's driver */
    u32 st = rd32(0x0217ACE8);
    return is_ram_ptr(st) ? (int)rd32(st + 0x24) : -1;
}

/* --- the game's files, read from the player's image (NitroFS name and allocation tables) ------- */

static u8 *fnt;

/* a file's place in the image by its path ("data/KartModelMenu/kartmenuparam.bin"); 0 if absent */
static u32 rd_le32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u32 rd_le16(const u8 *p) { return p[0] | p[1] << 8; }

/* (byte reads only: the tables' halfwords sit at odd addresses, which the PSP faults on) */
static int romfs_find(const char *path, u32 *off, u32 *size) {
    u32 fnt_off = rd_le32(g_rom_header + 0x40), fnt_size = rd_le32(g_rom_header + 0x44);
    u32 fat_off = rd_le32(g_rom_header + 0x48);
    if (!fnt) {
        if (fnt_size == 0 || fnt_size > (256u << 10)) return 0;
        fnt = malloc(fnt_size);
        if (!fnt || !plat_rom_read(fnt_off, fnt, fnt_size)) return 0;
    }
    u32 dir = 0; /* directory index (id 0xF000 + dir) */
    const char *p = path;
    for (;;) {
        const char *slash = strchr(p, '/');
        u32 len = slash ? (u32)(slash - p) : (u32)strlen(p);
        const u8 *e = fnt + rd_le32(fnt + dir * 8);
        u32 id = rd_le16(fnt + dir * 8 + 4);
        int found = 0;
        while (*e) {
            u32 l = *e & 0x7F, isdir = *e & 0x80;
            if (l == len && !strncasecmp((const char *)e + 1, p, len)) {
                if (slash && isdir) {
                    dir = rd_le16(e + 1 + l) & 0xFFF;
                    found = 1;
                    break;
                }
                if (!slash && !isdir) {
                    u8 fat[8];
                    if (!plat_rom_read(fat_off + id * 8, fat, 8)) return 0;
                    *off = rd_le32(fat), *size = rd_le32(fat + 4) - rd_le32(fat);
                    return 1;
                }
            }
            e += 1 + l + (isdir ? 2 : 0);
            if (!isdir) id++;
        }
        if (!found) return 0;
        p = slash + 1;
    }
}

/* a whole small file into a malloc'd buffer (kept by the caller); NULL if absent */
static void *romfs_load(const char *path, u32 *size) {
    u32 off, n;
    if (!romfs_find(path, &off, &n) || n > (1u << 20)) return 0;
    void *b = malloc(n);
    if (b && !plat_rom_read(off, b, n)) {
        free(b);
        return 0;
    }
    if (size) *size = n;
    return b;
}

static void blend_on(void);

/* --- the game's 2D files: LZ10-compressed NARC archives (.carc) holding NCGR/NCLR/NCER ---------- */

/* LZ77 type 0x10 into a malloc'd buffer */
static u8 *lz10(const u8 *src, u32 n, u32 *out_n) {
    if (n < 4 || src[0] != 0x10) return 0;
    u32 size = (src[1] | src[2] << 8 | src[3] << 16), i = 4, o = 0;
    u8 *out = malloc(size);
    if (!out) return 0;
    while (o < size && i < n) {
        u8 f = src[i++];
        for (int b = 0; b < 8 && o < size && i < n; b++) {
            if (f & (0x80 >> b)) {
                if (i + 1 >= n) break;
                u32 x = (u32)src[i] << 8 | src[i + 1];
                i += 2;
                u32 len = (x >> 12) + 3, back = (x & 0xFFF) + 1;
                if (back > o) break;
                for (u32 k = 0; k < len && o < size; k++, o++) out[o] = out[o - back];
            } else {
                out[o++] = src[i++];
            }
        }
    }
    *out_n = size;
    return out;
}

typedef struct {
    u8 *data; /* the uncompressed NARC */
    u32 size;
} Narc;

static int narc_open(Narc *a, const char *path) {
    u32 n;
    u8 *c = romfs_load(path, &n);
    if (!c) return 0;
    a->data = c[0] == 0x10 ? lz10(c, n, &a->size) : c;
    if (a->data != c) free(c);
    else a->size = n;
    return a->data && a->size > 16 && !memcmp(a->data, "NARC", 4);
}

static u32 le32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u32 le16(const u8 *p) { return p[0] | p[1] << 8; }

/* a file of the archive by its path ("common/cup_mark.nce.ncer"); its bytes and size */
static const u8 *narc_file(const Narc *a, const char *path, u32 *size) {
    const u8 *d = a->data, *fat = d + 16;
    if (memcmp(fat, "BTAF", 4)) return 0;
    u32 nfiles = le32(fat + 8);
    const u8 *fntb = fat + le32(fat + 4), *fnt = fntb + 8;
    const u8 *img = fntb + le32(fntb + 4) + 8;
    u32 dir = 0;
    for (const char *p = path;;) {
        const char *slash = strchr(p, '/');
        u32 len = slash ? (u32)(slash - p) : (u32)strlen(p);
        const u8 *e = fnt + le32(fnt + dir * 8);
        u32 id = le16(fnt + dir * 8 + 4);
        int next = -1;
        while (*e) {
            u32 l = *e & 0x7F, isdir = *e & 0x80;
            if (l == len && !memcmp(e + 1, p, len)) {
                if (slash && isdir) {
                    next = (int)(le16(e + 1 + l) & 0xFFF);
                    break;
                }
                if (!slash && !isdir && id < nfiles) {
                    u32 s0 = le32(fat + 12 + id * 8), s1 = le32(fat + 16 + id * 8);
                    *size = s1 - s0;
                    return img + s0;
                }
            }
            e += 1 + l + (isdir ? 2 : 0);
            if (!isdir) id++;
        }
        if (next < 0) return 0;
        dir = (u32)next, p = slash + 1;
    }
}

/* a section of a Nitro file (NCGR "RAHC", NCLR "TTLP", NCER "KBEC") */
static const u8 *nitro_sect(const u8 *f, u32 size, const char *tag) {
    for (u32 o = le16(f + 12); o + 8 <= size;) {
        if (!memcmp(f + o, tag, 4)) return f + o;
        u32 s = le32(f + o + 4);
        if (!s) break;
        o += s;
    }
    return 0;
}

/* A sprite of the game's own art: cell `cell` of an NCER drawn into a 32-bit texture (one OBJ per
 * cell, 4 bpp, 1D mapping: what the menus' face and icon cells use). */
/* every texture we give the GE: its size declared as powers of two, rounded up (the GE takes a
 * size as a power of two rounded down, so a 40-wide or 80-high picture lost its right or bottom on the
 * Go: I1, faces), the rows tbw texels apart; only the picture's own texels are ever sampled */
static int tex_bad_seen;
static void ge_tex(const void *tex, int w, int h, int tbw) {
    int tw = 1, th = 1;
    while (tw < w) tw <<= 1;
    while (th < h) th <<= 1;
    if ((tbw & 3) && !tex_bad_seen++) plat_log("ge_tex: row width %d not a multiple of 4\n", tbw);
    sceGuTexImage(0, tw > 512 ? 512 : tw, th > 512 ? 512 : th, tbw, tex);
}
typedef struct {
    u32 *tex; /* w x h ABGR, w the GE buffer width */
    int w, h;
    u32 *up;  /* the smooth 2x copy (hud_up.c), made the first time it is drawn larger */
    int cw;   /* the picture's own width when w is padded (w at least 16 for the GE), 0 if w */
} Sprite;

static int sprite_pal_shift; /* added to the cell's palette (the trophies: 0 gold, 1 silver, 2 bronze) */
static int sprite_from_data(Sprite *sp, const u8 *ncer, u32 ncer_n, const u8 *ncgr, u32 ncgr_n, const u8 *nclr, u32 nclr_n, int cell);
static int sprite_from(Sprite *sp, const Narc *a, const char *stem, const char *pal_name, int cell) {
    char n[64];
    u32 ncer_n, ncgr_n, nclr_n;
    snprintf(n, sizeof n, "%s.nce.ncer", stem);
    const u8 *ncer = narc_file(a, n, &ncer_n);
    snprintf(n, sizeof n, "%s.nce.ncgr", stem);
    const u8 *ncgr = narc_file(a, n, &ncgr_n);
    const u8 *nclr = narc_file(a, pal_name, &nclr_n);
    if (!ncer || !ncgr || !nclr) return 0;
    return sprite_from_data(sp, ncer, ncer_n, ncgr, ncgr_n, nclr, nclr_n, cell);
}
/* one cell of a cell bank (its first OBJ) as an RGBA sprite, from the three files' data */
static int sprite_from_data_c(Sprite *sp, const u8 *ncer, u32 ncer_n, const u8 *ncgr, u32 ncgr_n, const u8 *nclr, u32 nclr_n, int cell, int centre);
static int sprite_from_data(Sprite *sp, const u8 *ncer, u32 ncer_n, const u8 *ncgr, u32 ncgr_n, const u8 *nclr, u32 nclr_n, int cell) {
    return sprite_from_data_c(sp, ncer, ncer_n, ncgr, ncgr_n, nclr, nclr_n, cell, 0);
}
/* the extent of a cell's OBJs around its origin (x0, y0 inclusive, x1, y1 exclusive); 0 if none or
 * one is not a plain OBJ */
static int cell_extent(const u8 *ncer, u32 ncer_n, int cell, int *x0, int *y0, int *x1, int *y1) {
    static const u8 ow[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
    static const u8 oh[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
    const u8 *kbec = nitro_sect(ncer, ncer_n, "KBEC");
    if (!kbec) return 0;
    u32 ncells = le16(kbec + 8), esz = le16(kbec + 10) == 1 ? 16 : 8;
    const u8 *cells = kbec + 8 + le32(kbec + 12);
    if ((u32)cell >= ncells) return 0;
    const u8 *ce = cells + (u32)cell * esz, *oam = cells + ncells * esz + le32(ce + 4);
    int nobj = le16(ce);
    *x0 = *y0 = 9999, *x1 = *y1 = -9999;
    for (int j = 0; j < nobj; j++) {
        u32 a0 = le16(oam + j * 6), a1 = le16(oam + j * 6 + 2);
        int shape = a0 >> 14, size = a1 >> 14;
        if (shape > 2 || (a0 & 0x2000)) return 0;
        int y = a0 & 0xFF, x = a1 & 0x1FF;
        if (y >= 128) y -= 256;
        if (x >= 256) x -= 512;
        if (x < *x0) *x0 = x;
        if (y < *y0) *y0 = y;
        if (x + ow[shape][size] > *x1) *x1 = x + ow[shape][size];
        if (y + oh[shape][size] > *y1) *y1 = y + oh[shape][size];
    }
    return nobj > 0;
}
/* every OBJ of the cell, composed into its whole extent, the first OBJ on top as the DS draws them
 * (the race HUD's large portraits are four OBJs: the first alone cut the face off at the right and
 * bottom, seen by the user). centre: the picture centred on the cell's origin in a square at least
 * 32 wide (the item icons, drawn in 32 x 32 boxes). 1D and 2D (mapping 4: rows of 32 tiles) layouts */
static int sprite_from_data_c(Sprite *sp, const u8 *ncer, u32 ncer_n, const u8 *ncgr, u32 ncgr_n, const u8 *nclr, u32 nclr_n, int cell, int centre) {
    const u8 *kbec = nitro_sect(ncer, ncer_n, "KBEC"), *rahc = nitro_sect(ncgr, ncgr_n, "RAHC"),
             *ttlp = nitro_sect(nclr, nclr_n, "TTLP");
    if (!kbec || !rahc || !ttlp || le32(rahc + 12) != 3) return 0; /* 4 bpp */
    int x0, y0, x1, y1;
    if (!cell_extent(ncer, ncer_n, cell, &x0, &y0, &x1, &y1)) return 0;
    if (centre) {
        int r = 16;
        if (-x0 > r) r = -x0;
        if (-y0 > r) r = -y0;
        if (x1 > r) r = x1;
        if (y1 > r) r = y1;
        x0 = y0 = -r, x1 = y1 = r;
    }
    u32 ncells = le16(kbec + 8), esz = le16(kbec + 10) == 1 ? 16 : 8, mapping = le32(kbec + 16);
    const u8 *cells = kbec + 8 + le32(kbec + 12);
    const u8 *ce = cells + (u32)cell * esz, *oam = cells + ncells * esz + le32(ce + 4);
    int nobj = le16(ce);
    static const u8 ow[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
    static const u8 oh[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
    int w = x1 - x0, h = y1 - y0;
    u32 shift = mapping == 4 ? 0 : mapping >> 20; /* 1D boundary: 32 << shift bytes per tile number */
    const u8 *chr = rahc + 8 + le32(rahc + 28), *pal = ttlp + 8 + le32(ttlp + 20);
    u32 chr_n = le32(rahc + 24);
    sp->w = w < 16 ? 16 : (w + 3) & ~3, sp->h = h, sp->cw = w; /* an 8-wide map icon sat in the left half of 16, drawn squeezed */
    sp->tex = memalign(16, (u32)sp->w * h * 4);
    if (!sp->tex) return 0;
    memset(sp->tex, 0, (u32)sp->w * h * 4);
    for (int j = nobj - 1; j >= 0; j--) {
        u32 a0 = le16(oam + j * 6), a1 = le16(oam + j * 6 + 2), a2 = le16(oam + j * 6 + 4);
        int shape = a0 >> 14, size = a1 >> 14, ox = (int)(a1 & 0x1FF), oy = (int)(a0 & 0xFF);
        if (oy >= 128) oy -= 256;
        if (ox >= 256) ox -= 512;
        int bw = ow[shape][size], bh = oh[shape][size];
        u32 base = (a2 & 0x3FF) * (32u << shift), palno = (a2 >> 12) + (u32)sprite_pal_shift;
        for (int y = 0; y < bh; y++)
            for (int x = 0; x < bw; x++) {
                u32 t = (u32)(y / 8) * (mapping == 4 ? 32u : (u32)bw / 8) + (u32)x / 8;
                u32 at = base + t * 32 + (u32)(y & 7) * 4 + (u32)(x & 7) / 2;
                if (at >= chr_n) continue;
                u32 c = (x & 1) ? chr[at] >> 4 : chr[at] & 15;
                if (!c) continue;
                u32 col = le16(pal + (palno * 16 + c) * 2);
                u32 r = col & 31, g = (col >> 5) & 31, b = (col >> 10) & 31;
                sp->tex[(oy - y0 + y) * sp->w + (ox - x0 + x)] = 0xFF000000u | (b << 3 | b >> 2) << 16 | (g << 3 | g >> 2) << 8 | (r << 3 | r >> 2);
            }
    }
    sceKernelDcacheWritebackRange(sp->tex, (u32)sp->w * h * 4);
    return 1;
}

static void sprite_draw_uv(const Sprite *sp, float uw, float vh, float x, float y, float w, float h);
static Sprite course_pic, arena_pic; /* photos: not smoothed */
static void sprite_draw(const Sprite *sp, float x, float y, float w, float h) { sprite_draw_uv(sp, (float)(sp->cw ? sp->cw : sp->w), (float)sp->h, x, y, w, h); }

/* a sprite's top-left uw x vh texels at (x, y), w x h on screen */
static void sprite_draw_uv(const Sprite *sp, float uw, float vh, float x, float y, float w, float h) {
    if (!sp->tex) return;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(GU_PSM_8888, 0, 0, 0);
    if ((w > uw * 1.05f || h > vh * 1.05f) && sp->w <= 64 && sp->h <= 64 && sp != &course_pic && sp != &arena_pic) {
        /* drawn larger than the game's art: the smooth copy, as for the game's own sprites */
        Sprite *m = (Sprite *)sp;
        if (!m->up && (m->up = memalign(16, (u32)m->w * m->h * 16)) != 0 && !hud_up_rgba(m->tex, m->w, m->h, m->up)) {
            free(m->up);
            m->up = 0;
        }
    }
    if (sp->up && (w > uw * 1.05f || h > vh * 1.05f)) {
        ge_tex(sp->up, sp->w * 2, sp->h * 2, sp->w * 2);
        uw *= 2, vh *= 2;
    } else {
        /* the GE takes the height as a power of two, rounded down: an 80-row picture was read as 64
         * rows and the rest clamped into streaks on the Go (I1); declared rounded up, only the
         * picture's own rows are sampled */
        ge_tex(sp->tex, sp->w, sp->h, sp->w);
    }
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    blend_on();
    typedef struct {
        float u, v, x, y, z;
    } TV5;
    TV5 *v = sceGuGetMemory(2 * sizeof(TV5));
    v[0] = (TV5){0, 0, x, y, 0};
    v[1] = (TV5){uw, vh, x + w, y + h, 0};
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_TEXTURE_2D);
}

/* The race HUD's item icons (data/Scene/Race.carc race_m.NCER and race_m_o.NCLR, the characters in
 * Race_us.carc race_m_o.NCGR, 2D-mapped 32 tiles wide): one 32x32 OBJ per cell, cells 13-30. They
 * stand for the 16 symbols of a multiplayer room key. */
static Sprite key_icons[16];
static const u8 key_icon_cell[16] = {13, 30, 16, 17, 18, 19, 27, 23, 24, 26, 25, 21, 22, 28, 29, 20};

static int sprite_2d(Sprite *sp, const u8 *ncer, u32 ncer_n, const u8 *ncgr, u32 ncgr_n, const u8 *nclr, u32 nclr_n, int cell) {
    const u8 *kbec = nitro_sect(ncer, ncer_n, "KBEC"), *rahc = nitro_sect(ncgr, ncgr_n, "RAHC"),
             *ttlp = nitro_sect(nclr, nclr_n, "TTLP");
    if (!kbec || !rahc || !ttlp) return 0;
    u32 ncells = le16(kbec + 8), ext = le16(kbec + 10), esz = ext == 1 ? 16 : 8;
    const u8 *cells = kbec + 8 + le32(kbec + 12);
    if ((u32)cell >= ncells) return 0;
    const u8 *ce = cells + (u32)cell * esz;
    const u8 *oam = cells + ncells * esz + le32(ce + 4);
    u32 a0 = le16(oam), a1 = le16(oam + 2), a2 = le16(oam + 4);
    if ((a0 >> 14) != 0 || (a1 >> 14) != 2 || (a0 & 0x2000)) return 0; /* a square 32x32 OBJ, 4 bpp */
    u32 tw = le16(rahc + 10); /* the character sheet's width in tiles */
    if (tw == 0xFFFF || !tw) return 0;
    const u8 *chr = rahc + 8 + le32(rahc + 28), *pal = ttlp + 8 + le32(ttlp + 20);
    u32 chr_n = le32(rahc + 24), tile = a2 & 0x3FF, palno = a2 >> 12;
    sp->w = 32, sp->h = 32;
    sp->tex = memalign(16, 32 * 32 * 4);
    if (!sp->tex) return 0;
    memset(sp->tex, 0, 32 * 32 * 4);
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 32; x++) {
            u32 t = tile + (u32)(y / 8) * tw + (u32)x / 8, at = t * 32 + (u32)(y & 7) * 4 + (u32)(x & 7) / 2;
            if (at >= chr_n) continue;
            u32 c = (x & 1) ? chr[at] >> 4 : chr[at] & 15;
            if (!c) continue;
            u32 col = le16(pal + (palno * 16 + c) * 2);
            u32 r = col & 31, g = (col >> 5) & 31, b = (col >> 10) & 31;
            sp->tex[y * 32 + x] = 0xFF000000u | (b << 3 | b >> 2) << 16 | (g << 3 | g >> 2) << 8 | (r << 3 | r >> 2);
        }
    sceKernelDcacheWritebackRange(sp->tex, 32 * 32 * 4);
    return 1;
}

static void key_icons_load(void) {
    static int done;
    if (done) return;
    done = 1;
    Narc a, u;
    if (!narc_open(&a, "data/Scene/Race.carc")) return;
    if (!narc_open(&u, "data/Scene/Race_us.carc")) {
        free(a.data);
        return;
    }
    u32 ncer_n, ncgr_n, nclr_n;
    const u8 *ncer = narc_file(&a, "race_m.NCER", &ncer_n), *nclr = narc_file(&a, "race_m_o.NCLR", &nclr_n);
    const u8 *ncgr = narc_file(&u, "race_m_o.NCGR", &ncgr_n);
    if (ncer && nclr && ncgr)
        for (int i = 0; i < 16; i++) sprite_2d(&key_icons[i], ncer, ncer_n, ncgr, ncgr_n, nclr, nclr_n, key_icon_cell[i]);
    free(a.data);
    free(u.data);
}

/* the drivers' faces, from the select screen's touch grid (cells 0..11 in the DS menu order) */
static Sprite faces[13];
/* the cups' marks (Mushroom .. Lightning) from the menus' archive */
static Sprite cup_marks[8];
/* the cups' trophies (the records screen's icons): per cup, gold, silver and bronze */
static Sprite trophies[8][3];
static void cups_load(void) {
    static int done;
    if (done) return;
    done = 1;
    Narc a;
    if (!narc_open(&a, "data/Scene/Menu.carc")) return;
    for (int i = 0; i < 8; i++) sprite_from(&cup_marks[i], &a, "common/cup_mark", "common/cup_mark_o.NCLR", i);
    for (int i = 0; i < 8; i++)
        for (int m = 0; m < 3; m++) {
            sprite_pal_shift = m;
            sprite_from(&trophies[i][m], &a, "common/trophy_icon", "common/trophy_icon_o.NCLR", i);
        }
    sprite_pal_shift = 0;
    free(a.data);
}

/* A course's picture (data/CupPicture/select_cup_{nitro,retro}NN_m: a 4 bpp BG whose non-zero
 * tiles in the screen file are the photo, about 80x88), decoded on demand; the last one is kept. */
static int course_pic_id = -1, course_pic_w; /* the photo's own width (the texture is wider) */
static int course_picture(int course) { /* 0..15 Nitro, 16..31 Retro in cup order */
    if (course == course_pic_id) return course_pic.tex != 0;
    course_pic_id = course;
    free(course_pic.tex);
    free(course_pic.up);
    course_pic.tex = course_pic.up = 0;
    char base[80], path[96];
    snprintf(base, sizeof base, "data/CupPicture/select_cup_%s%02d_m", course < 16 ? "nitro" : "retro", course % 16 + 1);
    u32 gn, cn, nn;
    snprintf(path, sizeof path, "%s_b.NCGR", base);
    u8 *g = romfs_load(path, &gn);
    snprintf(path, sizeof path, "%s_b.NCLR", base);
    u8 *c = romfs_load(path, &cn);
    snprintf(path, sizeof path, "%s_picture.NSCR", base);
    u8 *n = romfs_load(path, &nn);
    const u8 *rahc = g ? nitro_sect(g, gn, "RAHC") : 0, *ttlp = c ? nitro_sect(c, cn, "TTLP") : 0, *scrn = n ? nitro_sect(n, nn, "NRCS") : 0;
    if (rahc && ttlp && scrn && le32(rahc + 12) == 3) {
        const u8 *chr = rahc + 8 + le32(rahc + 28), *pal = ttlp + 8 + le32(ttlp + 20);
        u32 chr_n = le32(rahc + 24), tw = le16(scrn + 8) / 8, th = le16(scrn + 10) / 8;
        const u8 *map = scrn + 20;
        int x0 = 99, y0 = 99, x1 = -1, y1 = -1;
        for (u32 ty = 0; ty < th && ty < 32; ty++)
            for (u32 tx = 0; tx < tw && tx < 32; tx++)
                if (le16(map + (ty * tw + tx) * 2) & 0x3FF) {
                    if ((int)tx < x0) x0 = (int)tx;
                    if ((int)tx > x1) x1 = (int)tx;
                    if ((int)ty < y0) y0 = (int)ty;
                    if ((int)ty > y1) y1 = (int)ty;
                }
        if (x1 >= x0) {
            int w = (x1 - x0 + 1) * 8, h = (y1 - y0 + 1) * 8, bw = 16;
            while (bw < w) bw <<= 1;
            course_pic.w = bw, course_pic.h = h, course_pic_w = w > 64 ? 64 : w; /* the photo is 8 tiles wide; the columns after it are its frame */
            course_pic.tex = memalign(16, (u32)bw * (u32)h * 4);
            if (course_pic.tex) {
                memset(course_pic.tex, 0, (u32)bw * (u32)h * 4);
                for (int ty = y0; ty <= y1; ty++)
                    for (int tx = x0; tx <= x1; tx++) {
                        u32 e = le16(map + ((u32)ty * tw + (u32)tx) * 2), t = e & 0x3FF, pn = e >> 12;
                        for (int y = 0; y < 8; y++)
                            for (int x = 0; x < 8; x++) {
                                int sx = (e & 0x400) ? 7 - x : x, sy = (e & 0x800) ? 7 - y : y;
                                u32 at = t * 32 + (u32)sy * 4 + (u32)sx / 2;
                                if (at >= chr_n) continue;
                                u32 ci = (sx & 1) ? chr[at] >> 4 : chr[at] & 15;
                                if (!ci) continue;
                                u32 col = le16(pal + (pn * 16 + ci) * 2), r = col & 31, gg = (col >> 5) & 31, b = (col >> 10) & 31;
                                course_pic.tex[((ty - y0) * 8 + y) * bw + (tx - x0) * 8 + x] =
                                    0xFF000000u | (b << 3 | b >> 2) << 16 | (gg << 3 | gg >> 2) << 8 | (r << 3 | r >> 2);
                            }
                    }
                sceKernelDcacheWritebackRange(course_pic.tex, (u32)bw * (u32)h * 4);
                if (course_pic.h > 64) course_pic.h = 64; /* under row 8 the DS covers the BG with its name plate: those tiles are not photo */
            }
        }
    }
    free(g), free(c), free(n);
    return course_pic.tex != 0;
}

/* A battle arena's picture: two to a screen in Menu.carc mg/select_battle_stage_m_0N.NSCR (the DS
 * list order: Nintendo DS, Twilight House, Palm Shore, Tart Top, Block Fort, Pipe Plaza), each a
 * 106x80 photo inside its frame at x 18 or 130, y 56 of the 256-wide screen; 4 bpp. */
static int arena_pic_id = -1;
static int arena_picture(int i) {
    if (i == arena_pic_id) return arena_pic.tex != 0;
    arena_pic_id = i;
    free(arena_pic.tex);
    free(arena_pic.up);
    arena_pic.tex = arena_pic.up = 0;
    Narc a;
    if (i < 0 || i > 5 || !narc_open(&a, "data/Scene/Menu.carc")) return 0;
    char path[48];
    snprintf(path, sizeof path, "mg/select_battle_stage_m_%02d.NSCR", i / 2);
    u32 gn, cn, nn;
    const u8 *g = narc_file(&a, "mg/select_battle_stage_m_b.NCGR", &gn), *c = narc_file(&a, "mg/select_battle_stage_m_b.NCLR", &cn);
    const u8 *n = narc_file(&a, path, &nn);
    const u8 *rahc = g ? nitro_sect(g, gn, "RAHC") : 0, *ttlp = c ? nitro_sect(c, cn, "TTLP") : 0, *scrn = n ? nitro_sect(n, nn, "NRCS") : 0;
    if (rahc && ttlp && scrn && le32(rahc + 12) == 3) {
        const u8 *chr = rahc + 8 + le32(rahc + 28), *pal = ttlp + 8 + le32(ttlp + 20), *map = scrn + 20;
        u32 chr_n = le32(rahc + 24), tw = le16(scrn + 8) / 8;
        const int W = 106, H = 80, X0 = i & 1 ? 130 : 18, Y0 = 56;
        arena_pic.w = 128, arena_pic.h = 128; /* the GE takes power-of-two sizes: an 80-row texture is read as 64 rows, the rest clamped into streaks */
        arena_pic.tex = memalign(16, 128 * 128 * 4);
        if (arena_pic.tex) {
            memset(arena_pic.tex, 0, 128 * 128 * 4);
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    int px = X0 + x, py = Y0 + y;
                    u32 e = le16(map + ((u32)(py / 8) * tw + (u32)(px / 8)) * 2), t = e & 0x3FF, pn = e >> 12;
                    int sx = (e & 0x400) ? 7 - (px & 7) : px & 7, sy = (e & 0x800) ? 7 - (py & 7) : py & 7;
                    u32 at = t * 32 + (u32)sy * 4 + (u32)sx / 2;
                    if (at >= chr_n) continue;
                    u32 ci = (sx & 1) ? chr[at] >> 4 : chr[at] & 15;
                    u32 col = le16(pal + (pn * 16 + ci) * 2), r = col & 31, gg = (col >> 5) & 31, b = (col >> 10) & 31;
                    arena_pic.tex[y * 128 + x] = 0xFF000000u | (b << 3 | b >> 2) << 16 | (gg << 3 | gg >> 2) << 8 | (r << 3 | r >> 2);
                }
            sceKernelDcacheWritebackRange(arena_pic.tex, 128 * 128 * 4);
        }
    }
    free(a.data);
    return arena_pic.tex != 0;
}

/* A whole NCER cell (every OBJ of it, 4 bpp, 1D or 2D mapping) into a 32x32 texture centred on
 * the cell's origin: the race HUD's item icons (data/Scene/Race.carc race_m, 2D mapping). */
static int sprite_from_data_c(Sprite *sp, const u8 *ncer, u32 ncer_n, const u8 *ncgr, u32 ncgr_n, const u8 *nclr, u32 nclr_n, int cell, int centre);
/* the race HUD's item icons: centred on their cell's origin in a square at least 32 wide (a fixed
 * 32 x 32 window cut anything past it) */
static int cell_sprite(Sprite *sp, const u8 *ncer, u32 ncer_n, const u8 *ncgr, u32 ncgr_n, const u8 *nclr, u32 nclr_n, int cell) {
    return sprite_from_data_c(sp, ncer, ncer_n, ncgr, ncgr_n, nclr, nclr_n, cell, 1);
}

/* the item icons, race_m cells 13..30: mushroom, two, three; red shell, three; green shell, three;
 * fake box, boo, bob-omb, banana, three, lightning, star, blue shell, bullet bill, blooper, golden
 * mushroom (cell = 13 + index) */
static Sprite item_icons[18];
static void item_icons_load(void) {
    static int done;
    if (done) return;
    done = 1;
    Narc a, b;
    if (!narc_open(&a, "data/Scene/Race.carc")) return;
    static const char *const lang[] = {"data/Scene/Race_us.carc", "data/Scene/Race_ge.carc", "data/Scene/Race_fr.carc",
                                       "data/Scene/Race_es.carc", "data/Scene/Race_it.carc"};
    int ok = 0;
    for (int i = 0; i < 5 && !ok; i++) ok = narc_open(&b, lang[i]);
    if (ok) {
        u32 en, gn, ln;
        const u8 *e = narc_file(&a, "race_m.NCER", &en), *g = narc_file(&b, "race_m_o.NCGR", &gn), *l = narc_file(&a, "race_m_o.NCLR", &ln);
        if (e && g && l)
            for (int i = 0; i < 18; i++) cell_sprite(&item_icons[i], e, en, g, gn, l, ln, 13 + i);
        free(b.data);
    }
    free(a.data);
}

/* a racer's held item as an icon index (item_icons), -1 none. The item slots: *0x0217BC2C + 0x4C +
 * 0x210 i: the item (u32; 19 none), +8 how many are left (the triples count down). Item ids in the
 * game's order: 0 green shell, 1 red shell, 2 banana, 3 fake box, 4 mushroom, 5 three mushrooms,
 * 6 bob-omb, 7 blue shell, 8 lightning, 9 three green, 10 three red, 11 three bananas, 12 star,
 * 13 golden mushroom, 14 bullet bill, 15 blooper, 16 boo. */
static int racer_item_icon(int i) {
    u32 b = rd32(0x0217BC2Cu);
    if (!is_ram_ptr(b)) return -1;
    u32 id = rd32(b + 0x4C + (u32)i * 0x210), n = rd32(b + 0x54 + (u32)i * 0x210);
    static const signed char icon[17] = {5, 3, 10, 7, 0, 2, 9, 14, 12, 6, 4, 11, 13, 17, 15, 16, 8};
    if (id > 16) return -1;
    if (id == 5) return n >= 3 ? 2 : n == 2 ? 1 : 0;     /* the mushrooms left */
    if (id >= 9 && id <= 11 && n == 1) return icon[id] - 1; /* one of three left: the single icon */
    return icon[id];
}

/* Shy Guy in a race wears one of his eight colours (the model's HH_color.NCLR rows: green, blue,
 * yellow, red, black, light blue, pink, white); the game picks it by the racer's slot, so the one
 * player (racer 0) is green in every mode (PPSSPP: time trials, Grand Prix, VS). His faces have the
 * same eight in the game's player_character_L/M_shyguy_o.NCLR (Main2D), row for row, while the
 * faces' own palette gives him red (row 12). In the race scenes his faces take the racer's colour
 * from that file; the menus keep the red they have. */
static Sprite face_sg, head_sg;
static int sg_face_from(Sprite *sp, const Narc *a, const char *stem, const char *pal_name, const char *sg_pal, int row) {
    char n[64];
    u32 en, gn, ln, sn;
    snprintf(n, sizeof n, "%s.nce.ncer", stem);
    const u8 *e = narc_file(a, n, &en);
    snprintf(n, sizeof n, "%s.nce.ncgr", stem);
    const u8 *gr = narc_file(a, n, &gn);
    const u8 *l = narc_file(a, pal_name, &ln);
    Narc b;
    if (!e || !gr || !l || !narc_open(&b, "data/Main2D.carc")) return 0;
    const u8 *sg = narc_file(&b, sg_pal, &sn);
    u8 *pal = sg ? malloc(ln) : 0;
    int ok = 0;
    if (pal) {
        memcpy(pal, l, ln);
        const u8 *t = nitro_sect(pal, ln, "TTLP"), *ts = nitro_sect(sg, sn, "TTLP");
        if (t && ts) {
            u8 *dst = (u8 *)t + 8 + le32(t + 20) + 12 * 32; /* his cell's palette row */
            const u8 *src = ts + 8 + le32(ts + 20) + (u32)row * 32;
            memcpy(dst + 2, src + 2, 30); /* colour 0 stays the transparent one */
            ok = sprite_from_data(sp, e, en, gr, gn, pal, ln, 12);
        }
        free(pal);
    }
    free(b.data);
    return ok;
}
/* built in the menus (archives are not read during a race: a read there hung the boot's demo race) */
static void sg_faces_load(void) {
    static int done;
    if (done || !SHYGUY_OFFERED) return;
    done = 1;
    Narc a;
    if (!narc_open(&a, "data/Main2D_us.carc")) return;
    if (sg_face_from(&face_sg, &a, "player_character_L", "player_character_L_o.NCLR", "player_character_L_shyguy_o.NCLR", 0))
        sceKernelDcacheWritebackRange(face_sg.tex, (u32)face_sg.w * face_sg.h * 4);
    if (sg_face_from(&head_sg, &a, "player_character_M", "player_character_M_o.NCLR", "player_character_M_shyguy_o.NCLR", 0))
        sceKernelDcacheWritebackRange(head_sg.tex, (u32)head_sg.w * head_sg.h * 4);
    free(a.data);
}
static int race_scene_faces(void) { int sc = ui_scene(); return sc != 1 && sc != 8; } /* not the menus, not Records */
static Sprite *face_of(int ch) { return ch == 12 && face_sg.tex && race_scene_faces() ? &face_sg : &faces[ch]; }
static Sprite *head_of(int ch);

static void faces_load(void) {
    static int done;
    if (done) return;
    done = 1;
    /* the race HUD's large faces (Main2D: one 32x32 cell per character id, whole): the character
     * select's small ones carry a badge in their corner tile, and clearing it cut the face's corner
     * off (seen on the Go) */
    Narc a;
    if (!narc_open(&a, "data/Main2D_us.carc")) return;
    for (int i = 0; i < 13; i++) { /* 12: Shy Guy */
        Sprite *f = &faces[i];
        if (!sprite_from(f, &a, "player_character_L", "player_character_L_o.NCLR", i)) continue;
        sceKernelDcacheWritebackRange(f->tex, (u32)f->w * f->h * 4);
    }
    free(a.data);
}

/* the racers' heads on the race map, as the DS bottom screen's map draws them (the medium
 * portraits, Main2D player_character_M: one 32x32 cell per character id, the head ~24 px in it) */
static Sprite heads[13];
static void heads_load(void) {
    static int done;
    if (done) return;
    done = 1;
    Narc a;
    if (!narc_open(&a, "data/Main2D_us.carc")) return;
    for (int i = 0; i < 13; i++) /* 12: Shy Guy */
        if (sprite_from(&heads[i], &a, "player_character_M", "player_character_M_o.NCLR", i))
            sceKernelDcacheWritebackRange(heads[i].tex, (u32)heads[i].w * heads[i].h * 4);
    free(a.data);
}
static Sprite *head_of(int ch) { return ch == 12 && head_sg.tex && race_scene_faces() ? &head_sg : &heads[ch]; }
/* --- the game's text: its BMG message files, found in RAM where the menus loaded them --------- */

typedef struct {
    u32 base; /* guest address of the "MESGbmg1" header, 0 if not found */
    u32 n;    /* messages */
    u32 seq;  /* the scene visit its bytes were last checked in (bmg_scan) */
} Bmg;
static u32 scene_seq = 1; /* counts scene changes (ui_frame_begin): RAM is reused across them */

static u32 bmg_inf(u32 b) { return b + 32; }
static int bmg_valid(u32 b) { return b && rd32(b) == 0x4753454Du && rd32(b + 4) == 0x31676D62u; }

/* message i as ASCII (upper case kept; control codes and line breaks dropped) */
static const char *bmg_text(const Bmg *m, u32 i, char *out, int max) {
    out[0] = 0;
    if (!bmg_valid(m->base) || i >= m->n) return out;
    u32 inf = bmg_inf(m->base), es = rd16(inf + 10);
    u32 dat = inf + rd32(inf + 4);
    u32 a = dat + 8 + rd32(inf + 16 + i * es);
    int k = 0;
    for (int guard = 0; guard < 200 && k < max - 1; guard++, a += 2) {
        u32 c = rd16(a);
        if (!c) break;
        if (c == 0x1A) { /* escape: its length is the next byte */
            a += (rd8(a + 2) & ~1u) - 2;
            continue;
        }
        out[k++] = c == 10 ? ' ' : c >= 32 && c < 127 ? (char)c : ' ';
    }
    out[k] = 0;
    return out;
}

/* message i as lines (split at the game's line breaks), each escape replaced by fill (the
 * player's name in the first-run questions); returns the number of lines */
static int bmg_lines(const Bmg *m, u32 i, const char *fill, char lines[][48], int max_lines) {
    int nl = 0, k = 0;
    for (int l = 0; l < max_lines; l++) lines[l][0] = 0;
    if (!bmg_valid(m->base) || i >= m->n) return 0;
    u32 inf = bmg_inf(m->base), es = rd16(inf + 10);
    u32 dat = inf + rd32(inf + 4);
    u32 a = dat + 8 + rd32(inf + 16 + i * es);
    for (int guard = 0; guard < 300 && nl < max_lines; guard++, a += 2) {
        u32 c = rd16(a);
        if (!c) break;
        if (c == 0x1A) { /* escape: length byte, group byte (0xFF: colour and format; else a value) */
            if (rd8(a + 3) != 0xFF)
                for (const char *f = fill; *f && k < 46; f++) lines[nl][k++] = *f;
            a += (rd8(a + 2) & ~1u) - 2;
            continue;
        }
        if (c == 10) {
            lines[nl][k] = 0, nl++, k = 0;
            continue;
        }
        if (k < 46) lines[nl][k++] = c >= 32 && c < 127 ? (char)c : ' ';
    }
    if (nl < max_lines) lines[nl][k] = 0, nl++;
    return nl;
}

/* A message file as the game loaded it: found in main RAM by its bytes, which must be the file's in
 * the image (its size and FNV-1a hash, taken from the image's US files: common.bmg of Main2D_us,
 * kart_select.bmg, rule.bmg of Menu_us; no file read at run time); checked when found and once per
 * scene visit after that (memory is reused only across scenes), otherwise only its header. A file
 * of another image (another language or release) is taken by its message count. */
static u32 fnv_guest(u32 a, u32 n) {
    u32 h = 0x811C9DC5u;
    for (u32 i = 0; i < n; i++) h = (h ^ g_main[(a + i) & 0x3FFFFF]) * 0x01000193u;
    return h;
}
static int bmg_scan(Bmg *m, u32 count, u32 size, u32 hash) {
    if (bmg_valid(m->base) && m->n == count && rd16(bmg_inf(m->base) + 8) == count) {
        if (m->seq == scene_seq) return 1;
        if (rd32(m->base + 8) == size ? fnv_guest(m->base, size) == hash : !m->seq) return m->seq = scene_seq, 1;
    }
    m->base = 0;
    /* a scan reads all 4 MB of main RAM: while the file is not there (a scene being loaded, a screen
     * whose file comes later) it runs at most every half second per file, not every frame (the grey
     * transitions on the Go) */
    static struct { const Bmg *m; u32 at; } tried[8];
    int slot = -1;
    for (int k = 0; k < 8 && slot < 0; k++)
        if (tried[k].m == m) slot = k;
    if (slot < 0)
        for (int k = 0; k < 8 && slot < 0; k++)
            if (!tried[k].m) slot = k, tried[k].m = m, tried[k].at = g_frame - 1000;
    if (slot >= 0) {
        if (g_frame - tried[slot].at < 30) return 0;
        tried[slot].at = g_frame;
    }
    const u32 *w = (const u32 *)g_main;
    u32 changed = 0; /* a copy of the right size whose bytes differ from the expected ones */
    for (u32 i = 0; i < (4u << 20) / 4 - 16; i++) {
        if (w[i] != 0x4753454Du || w[i + 1] != 0x31676D62u) continue;
        Bmg t = *m;
        t.base = 0x02000000u + i * 4, t.n = rd16(bmg_inf(t.base) + 8);
        if (t.n != count) continue;
        if (rd32(t.base + 8) == size && fnv_guest(t.base, size) != hash) { /* another copy, changed */
            if (!changed) changed = t.base;
            continue;
        }
        int same = rd32(t.base + 8) == size;
        t.seq = same ? scene_seq : 0; /* a file of another image: by its count */
        *m = t;
        return 1;
    }
    /* Only changed copies (the game had written into the one it uses: seen in a PPSSPP run, where the
     * cup and course names went missing): that one, rather than no text at all, for this scene (looked
     * for again in the next) */
    if (changed) {
        static u32 said;
        if (said != changed) said = changed, plat_log("bmg: only a changed copy of a %u-message file at %08X: used\n", (unsigned)count, (unsigned)changed);
        m->base = changed, m->n = count, m->seq = scene_seq;
        return 1;
    }
    return 0;
}

/* The wireless screens' words for the PSP, written into the game's own messages in RAM (shorter
 * than the DS text, so each still ends where it did): × instead of the A Button, no touching, and
 * the DS-only download play marked not available. English only: other languages keep the DS text. */
static int bmg_starts(u32 base, u32 i, const char *pre) {
    u32 inf = bmg_inf(base), es = rd16(inf + 10), dat = inf + rd32(inf + 4);
    u32 a = dat + 8 + rd32(inf + 16 + i * es);
    for (; *pre; pre++, a += 2)
        if (rd16(a) != (u8)*pre) return 0;
    return 1;
}

static void bmg_put(u32 base, u32 i, const u16 *t) {
    u32 inf = bmg_inf(base), es = rd16(inf + 10), dat = inf + rd32(inf + 4);
    u32 a = dat + 8 + rd32(inf + 16 + i * es);
    for (; *t; t++, a += 2) wr16(a, *t);
    wr16(a, 0);
}

static void psp_wording(void) {
    static const struct {
        u16 count, msg;
        const char *was;
        const u16 *now;
    } fix[] = {
        {140, 130, "Communication error.", u"Communication error.\nPress \u00D7."},
        {12, 9, "Up to 7 other racers can", u"Up to 7 other racers can\njoin your group. Pick\nCut Off to stop accepting\nentries and begin racing."},
        {12, 4, "Compete with players", u"Not available."},
    };
    /* the files' places, kept: the full scan of main RAM (~4 MB) runs only on the group screens,
     * at most once a second and only while one of them is missing; elsewhere the kept ones are
     * checked and patched again (cheap), so a race never pays for a scan */
    static u32 base[3];
    int sc = ui_scene();
    if (g_frame % 30) return;
    int missing = 0;
    for (u32 k = 0; k < 3; k++) {
        if (base[k] && (!bmg_valid(base[k]) || rd16(bmg_inf(base[k]) + 8) != fix[k].count)) base[k] = 0;
        missing |= !base[k];
    }
    if (missing && sc == 6 && g_frame % 60 == 0) {
        const u32 *w = (const u32 *)g_main;
        for (u32 i = 0; i < (4u << 20) / 4 - 16; i++) {
            if (w[i] != 0x4753454Du || w[i + 1] != 0x31676D62u) continue;
            u32 b = 0x02000000u + i * 4, n = rd16(bmg_inf(b) + 8);
            for (u32 k = 0; k < 3; k++)
                if (!base[k] && n == fix[k].count && bmg_starts(b, fix[k].msg, fix[k].was)) base[k] = b;
        }
    }
    for (u32 k = 0; k < 3; k++)
        if (base[k] && bmg_starts(base[k], fix[k].msg, fix[k].was)) bmg_put(base[k], fix[k].msg, fix[k].now);
}

/* --- exploration switches -------------------------------------------------------------------- */

const char *plat_game_dir(void);

/* mkds_ramdump (frame numbers, comma-separated): main RAM written at those frames, for finding
 * menu state by diffing. File I/O: emulator runs only, never on the Go during play. */
static void ram_dumps(void) {
    static int loaded, n;
    static u32 at[64];
    if (!loaded) {
        loaded = 1;
        char path[300], t[1024] = {0};
        snprintf(path, sizeof path, "%s/mkds_ramdump", plat_game_dir());
        SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        if (fd < 0) return;
        sceIoRead(fd, t, sizeof t - 1);
        sceIoClose(fd);
        for (char *p = t; *p && n < 64;) {
            at[n++] = (u32)strtoul(p, &p, 10);
            while (*p == ',' || *p == ' ' || *p == '\n') p++;
        }
    }
    /* a value of 1000 + s dumps once when scene s opens, 60 frames in (mkds_ramdump=1010 for the cup end) */
    static int scene_since = -1, prev_scene = -2;
    int sc = ui_scene();
    if (sc != prev_scene) prev_scene = sc, scene_since = (int)g_frame;
    for (int i = 0; i < n; i++)
        if (at[i] >= 1000 && at[i] < 1100 && (int)at[i] - 1000 == sc && (int)g_frame - scene_since == 60) at[i] = g_frame;
    for (int i = 0; i < n; i++)
        if (at[i] == g_frame) {
            char path[300];
            snprintf(path, sizeof path, "%s/ram_%05u.bin", plat_game_dir(), g_frame);
            SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
            if (fd >= 0) {
                sceIoWrite(fd, g_main, 4 << 20);
                sceIoClose(fd);
            }
        }
}

static void main_menu_skip(void);
/* the save's unlock bits (*(*0x0217A9E8) + 32) as the menus last saw them: the cup's result tells
 * a new unlock (a cup, Mirror, a driver, karts: the Result scene's secret.bmg notices) by a change */
static u8 unlock_seen[16];
static int unlock_seen_ok;
static int unlock_changed(void) {
    u32 sv = rd32(0x0217A9E8);
    if (!unlock_seen_ok || !is_ram_ptr(sv) || !is_ram_ptr(rd32(sv))) return 0;
    for (u32 i = 0; i < 16; i++)
        if (rd8(rd32(sv) + 32 + i) != unlock_seen[i]) return 1;
    return 0;
}
static u32 quit_cover_until; /* after YES: the menu's template over the race until the menu comes */
static int tt_course;
static u32 tt_rows_before[5]; /* the course's five best times as the save had them while the race ran */
static int tt_rows_ok;
static u32 tt_row_word(int r) { /* a best time's first word (its flag and time), from the save */
    u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0;
    return is_ram_ptr(sb) && tt_course >= 0 ? rd32(sb + 0x804 + (u32)(r * 32 + tt_course) * 28) : 0;
}
static int cover_menu; /* scene 0 entered from elsewhere than the boot: the main menu's cover (ui_menu_draw) */
static u32 race_scene_at; /* the frame the race scene came (ui_frame_begin) */
void ui_frame_begin(void) {
    {
        static int scene_was = -1;
        int sc = ui_scene();
        if (sc != scene_was) {
            cover_menu = sc == 0 && (s16)rd16(SCENE_IDS) != 9, scene_was = sc, scene_seq++;
            if (sc == 2) race_scene_at = g_frame;
        }
        if (sc != 2) quit_cover_until = 0; /* the quit's cover ends with the race scene, not after a time */
    }
    /* in a race the mode is the game's (race config +0x1F0: 0 GP, 1 time trials, 2 battle, 3 VS,
     * 4 missions), not the one last hovered on the mode screen, which another path can skip */
    if (ui_scene() == 2) {
        u32 c = rd32(0x021759A0u);
        static const signed char ours[5] = {0, 1, 3, 2, 4};
        u32 kind = is_ram_ptr(c) ? rd32(c + 0x1F0) : 99;
        if (kind < 5) last_mode = ours[kind];
    }
    vs_items_apply();
    if (ui_scene() == 2 && last_mode == 1 && !race_over() && tt_course >= 0) { /* time trials: the best times before the finish */
        for (int r = 0; r < 5; r++) tt_rows_before[r] = tt_row_word(r);
        tt_rows_ok = 1;
    } else if (ui_scene() != 2) tt_rows_ok = 0;
    if (n_pokes && ui_scene() != 2) { /* mkds_save_poke: in the menus, every frame */
        u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0;
        if (is_ram_ptr(sb))
            for (int i = 0; i < n_pokes; i++) wr8(sb + pokes[i][0], (u8)pokes[i][1]);
    }
    if (ui_scene() == 1) { /* menus: the unlock bits before a Grand Prix */
        u32 sv = rd32(0x0217A9E8);
        if (is_ram_ptr(sv) && is_ram_ptr(rd32(sv))) {
            for (u32 i = 0; i < 16; i++) unlock_seen[i] = (u8)rd8(rd32(sv) + 32 + i);
            unlock_seen_ok = 1;
        }
    }
    lay_flush();
    if (ui_scene() == 1 && ui_menu_screen() == 1) last_mode = mode_cursor();
    { /* VS's cup screen after a race (NEXT COURSE) or from the rules */
        int sc = ui_scene(), scr = sc == 1 ? ui_menu_screen() : -1;
        if (sc == 2) vs_cup_after_race = 1;
        else if (sc == 1 && scr >= 0 && scr != 11 && scr != 12 && scr != 13 && scr != 29 && scr != 31) vs_cup_after_race = 0;
        if (sc == 2) arena_after_race = 1; /* (the battle's arena screen the same) */
        else if (sc == 1 && scr >= 0 && scr != 17 && scr != 29 && scr != 31) arena_after_race = 0;
    }
    {   /* the map chosen with SELECT is written once the race is over (never during one) */
        static int prev_sc = -1;
        int sc = ui_scene();
        if (prev_sc == 2 && sc != 2 && map_dirty) map_dirty = 0, cfg_save();
        prev_sc = sc;
    }
    {   /* the look layer's art: from the boot logos (the game's own load) until all of it is read; the
         * menus and races never open an archive for it */
        static int was_race;
        int sc = ui_scene();
        if (sc == 2 && !was_race) skin_race_trim(); /* the race peaks the heap: the art it does not draw is given back */
        was_race = sc == 2;
        if ((sc == 9 && g_frame >= 60) || (sc != 9 && sc != 2)) skin_preload_step(); /* and read again behind the loads after */
        map_trim(); /* the track maps' pictures, two frames after they were last drawn */
    }
    ram_dumps();
    psp_wording();
    main_menu_skip();
    ui_radar_mode(); /* reads its switch file on the first frame (boot), never during play */
    static int prev_scene = -1000, prev_screen = -1000;
    int sc = ui_scene(), scr = sc == 1 ? ui_menu_screen() : -1;
    if (sc != prev_scene || scr != prev_screen) {
        plat_log("scene %d screen %d at frame %u\n", sc, scr, g_frame);
        prev_scene = sc, prev_screen = scr;
    }
}

/* --- drawing primitives ---------------------------------------------------------------------- */

typedef struct {
    u32 c;
    float x, y, z;
} CV;
typedef struct {
    float u, v;
    u32 c;
    float x, y, z;
} TCV;

static float map_mx = 1.0f; /* -1 in a Mirror race: map x is the course's mirrored x (track_map_at) */
#include "ui_look.c" /* the look layer: colours, shapes, fonts, text, the screens' template */

/* --- screens ----------------------------------------------------------------------------------- */

static const Prompt pr_select_back[] = {{B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
static const Prompt pr_cup_select_back[] = {{B_LR, "CUP"}, {B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}}; /* course lists: L/R the cup before or after (random_course_keys) */
static const Prompt pr_back[] = {{B_CIRCLE, "BACK"}}; /* screens where × does nothing (the records' tables) */

/* 03: Grand Prix, Time Trials, VS, Battle, Mission Run */
static void screen_mode(void) {
    static const char *const name[5] = {"GRAND PRIX", "TIME TRIALS", "VS", "BATTLE", "MISSIONS"};
    static const char *const desc[5][2] = {
        {"RACE A CUP OF FOUR COURSES AGAINST 7 RIVALS.", "FINISH IN THE TOP 3 FOR A TROPHY."},
        {"RACE ALONE FOR THE BEST TIME.", "YOUR GHOST IS SAVED TO RACE AGAIN."},
        {"ONE RACE OR A SERIES WITH YOUR OWN RULES.", "CHOOSE THE COURSES AND THE CPU."},
        {"POP THE RIVALS' BALLOONS OR HOLD THE SHINES.", ""},
        {"SHORT CHALLENGES ON THE COURSES,", "A BOSS AT THE END OF EVERY LEVEL."},
    };
    int cur = mode_cursor();
    header("SINGLE PLAYER", 0);
    /* the game's own mode bars down the right, as on its bottom screen; the lit one slides out */
    for (int i = 0; i < 5; i++) {
        float y = 44 + i * 41;
        if (!mode_bar(i, i == cur, y)) { /* without the image's art: our tile and the name */
            tile(250, y, 222, 34, i == cur);
            text(268, y + 12, 2, name[i], i == cur ? C_YEL : C_WHT, AL_LEFT, 1);
        }
    }
    if (cur >= 0 && cur < 5) {
        info_box(10, 44, 216, 104);
        text(118, 58, 2, name[cur], C_YEL, AL_CENTER, 1);
        char d[96];
        snprintf(d, sizeof d, "%s %s", desc[cur][0], desc[cur][1]);
        text_wrap(22, 84, 192, 1, d, C_WHT, 16);
    }
    footer(pr_select_back, 2);
}

/* 04: engine class; Mirror joins once unlocked (its unlock flag is not read yet) */
static int mirror_open(void) { /* the save's Mirror bit (byte +34 bit 0): the class screen's fourth choice */
    u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0;
    return is_ram_ptr(sb) && (rd8(sb + 34) & 1);
}
static void screen_class(void) {
    static const char *const name[4] = {"50CC", "100CC", "150CC", "150CC"};
    static const char *const sub[4] = {"RELAXED", "STANDARD", "FAST", "MIRROR"};
    int cur = class_cursor();
    header("GRAND PRIX", "ENGINE CLASS");
    /* three in a row; with Mirror open, the game's own two by two (50 100 / 150 MIRROR), the
     * d-pad then moving as the game has it */
    const int n = mirror_open() ? 4 : 3;
    if (class_art(n, cur)) { /* the game's own class bars and laurel */
        footer(pr_select_back, 2);
        return;
    }
    const float w = n == 4 ? 180 : 128, h = n == 4 ? 92 : 160, gap = 20;
    const float x0 = 240 - (n == 4 ? 2 * w + gap : n * w + (n - 1) * gap) / 2;
    for (int i = 0; i < n; i++) {
        int col = n == 4 ? i & 1 : i, row = n == 4 ? i >> 1 : 0, sp = i < 3 ? i : 2;
        float x = x0 + col * (w + gap), y = n == 4 ? 44 + row * (h + 12) : 56;
        int on = i == cur;
        tile(x, y, w, h, on);
        float ty = n == 4 ? y + 14 : y + 36, cy = n == 4 ? y + 50 : y + 80, sy = n == 4 ? y + 72 : y + 124;
        text(x + w / 2, ty, 3, name[i], on ? C_YEL : C_WHT, AL_CENTER, 1);
        for (int k = 0; k <= sp; k++) { /* speed chevrons */
            float cx = x + w / 2 - sp * 9 + k * 18;
            for (int t = 0; t < 7; t++) {
                rect(cx - 4 + t, cy + t, 3, 3, C_RED);
                rect(cx - 4 + t, cy + 12 - t, 3, 3, C_RED);
            }
        }
        text(x + w / 2, sy, 1, sub[i], i == 3 ? (on ? C_YEL : C_WHT) : C_DIM, AL_CENTER, 0);
    }
    footer(pr_select_back, 2);
}

static Bmg common_bmg;
/* our own settings page, reached from the options menu (a fourth row the game doesn't have) */
static int vs_mirror_pick; /* VS COURSES ALL, Mirror locked: MIRROR chosen on the VS rules (ui_filter_keys2) */
static int rules_ok;   /* VS/battle rules: the game's cursor is on OK (after x on TEAM) */
static int ours_row;   /* the options cursor is on our row */
static int page_open;  /* the settings page is up: the game gets no input */
static int page_row;

/* 05: driver. The DS lays the faces out in rows of 3, 2 and 3 (cursor 0..7); the scene on the
 * left is the game's own 3D preview of the hovered driver, the faces are the game's (faces_load).
 * Names come from the game's text (char_label); this table is only the fallback. */
static const char *const char_name[13] = {"MARIO", "DONKEY KONG", "TOAD", "BOWSER", "PEACH", "WARIO", "YOSHI",
                                          "LUIGI", "DRY BONES", "DAISY", "WALUIGI", "R.O.B.", "SHY GUY"};
static const char *const char_tag[13] = {"M", "DK", "T", "B", "P", "W", "Y", "L", "DB", "D", "WL", "R", "SG"};
static const u32 char_col[13] = {RGB(0xE5, 0x39, 0x35), RGB(0x8A, 0x5A, 0x2B), RGB(0xF2, 0xF2, 0xF2), RGB(0xE0, 0x86, 0x1F),
                                 RGB(0xFF, 0x7E, 0xB6), RGB(0xF2, 0xC4, 0x00), RGB(0x6F, 0xD0, 0x4A), RGB(0x2E, 0x9E, 0x3E),
                                 RGB(0xCF, 0xC6, 0xB0), RGB(0xFF, 0x9F, 0x1C), RGB(0x7B, 0x3F, 0xC4), RGB(0x8C, 0x93, 0xA8),
                                 RGB(0xD0, 0x30, 0x30)};

static const signed char char_menu_slot[13] = {0, 5, 4, 7, 2, 6, 3, 1, 9, 8, 10, 11, 12}; /* id -> DS menu slot */
/* a driver's name from the game's common BMG (20 + menu slot; 33 is Donkey Kong in full) */
static const char *char_label(int id, char *out, int n) {
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    if (id < 0 || id > 12) return "";
    bmg_text(&common_bmg, id == 1 ? 33u : 20u + (u32)char_menu_slot[id], out, n);
    return out[0] ? out : char_name[id];
}

static void face(float cx, float cy, float r, int id) {
    if (id < 0 || id > 12) return;
    faces_load();
    if (faces[id].tex) {
        sprite_draw(&faces[id], cx - r * 1.25f, cy - r * 1.25f, r * 2.5f, r * 2.5f);
        return;
    }
    disc(cx, cy, r + 1, C_DEEP);
    disc(cx, cy, r, char_col[id]);
    int light = id == 2 || id == 4 || id == 5 || id == 6 || id == 8 || id == 9;
    float sc = r >= 12 ? 2 : 1;
    text(cx, cy - 3.5f * sc, sc, char_tag[id], light ? C_DEEP : C_WHT, AL_CENTER, 0);
}

static void screen_driver(void (*draw3d)(const Place *)) {
    int cur = driver_cursor(), hov = driver_hovered();
    int sg = sg_allowed(), sg_on = sg && (sg_hover || sg_chosen);
    if (sg_on) cur = -1, hov = 12; /* Shy Guy's tile lit: the game's cursor (on Toad) not shown */
    header("SELECT DRIVER", "1P");
    stage();
    if (!sg_on) scene_box(draw3d);
    else if (!shyguy_preview(0)) { /* his face where the game's 3D preview is (the menus have no model of him) */
        faces_load();
        if (faces[12].tex) sprite_draw(&faces[12], 62, 110, 80, 80);
    }
    if (hov >= 0 && hov <= 12) {
        char nm[48];
        if (hov == 12 || !driver_name(10, 60, hov)) text(20, 46, 2, char_label(hov, nm, sizeof nm), C_YEL, AL_LEFT, 1);
        /* the driver's weight as the game's menu data has it (charmenuparam.bin, one u16 each) */
        static u16 *cparam;
        static u32 cn;
        if (!cparam && (cparam = romfs_load("data/KartModelMenu/charmenuparam.bin", &cn))) cn /= 2;
        if (cparam && (u32)hov < cn) {
            text(20, 84, 1, "WEIGHT", C_WHT, AL_LEFT, 1);
            /* the bar's whole length, light at the left and heavy at the right (audit L8): one of the
             * kart panel's own stat slots under the label (the plain framed bar without the art) */
            int wv = cparam[hov] > 50 ? 100 : cparam[hov] * 2;
            if (weight_slot(16, 96, wv)) {
                text(20, 114, 1, "LIGHT", C_DIM, AL_LEFT, 0);
                text(144, 114, 1, "HEAVY", C_DIM, AL_RIGHT, 0);
            } else {
                rect(82, 84, 100, 8, C_NAVY);
                rect(82, 84, wv, 8, C_YEL);
                frame_rect(81, 83, 102, 10, 1, C_WHT);
                text(82, 96, 1, "LIGHT", C_DIM, AL_LEFT, 0);
                text(182, 96, 1, "HEAVY", C_DIM, AL_RIGHT, 0);
            }
        }
    }
    for (int i = 0; i < (sg ? 9 : 8); i++) { /* rows of 3, 2, 3 (3, 3, 3 with Shy Guy, his tile after Toad) */
        int row = i == 8 ? 1 : i < 3 ? 0 : i < 5 ? 1 : 2, col = i == 8 ? 2 : i < 3 ? i : i < 5 ? i - 3 : i - 5;
        const float w = 76, gap = 9;
        float rowx = 340 - (row == 1 && !sg ? 2 * w + gap : 3 * w + 2 * gap) / 2;
        float x = rowx + col * (w + gap), y = 48 + row * 68; /* the top row's frames from y 48: clear of the title's line */
        int on = i == 8 ? sg_on : i == cur, id = i == 8 ? 12 : driver_slot_id[i];
        if (driver_tile(x + w / 2, y + 30, id, on)) continue; /* the game's framed face, no label (as the game) */
        tile(x, y, w, 60, on);
        float yy = y;
        face(x + w / 2, yy + 23, 15, id);
        text_fit(x + w / 2, yy + 45, 1, id == 1 ? "D. KONG" : char_name[id], on ? C_YEL : C_WHT, AL_CENTER, 0, w - 6);
    }
    footer(pr_select_back, 2);
}

/* 06: kart. The kart and character select state (pointer at 0x0217ACE8): +0x24 the driver, +0x28
 * the kart; kart id = character id * 3 + 0..2 (standard, then the two of its own). Names from the
 * game's kart BMG (42 messages: the six stat names, then the karts in the DS menu's character
 * order), stats from data/KartModelMenu/kartmenuparam.bin (six u16 per kart, 0..100) with the
 * driver's weight from charmenuparam.bin (one u16 per character). */
#define KART_SEL 0x0217ACE8u
static const signed char char_menu_order[13] = {0, 5, 4, 7, 2, 6, 3, 1, 9, 8, 10, 11, 12}; /* id -> DS menu slot */

/* the kart select's right side in the game's panel (ui_look.c kart_panel): the dots for the karts
 * the driver has above it, the stats as the bars below compute them; 0 without the image's art */
static int kart_panel_shown(const char *nm, const int have[3], int nhave, int slot, int kart, int ch, int drv, const Bmg *kb,
                            const u16 *kparam, u32 kparam_n, const u16 *cparam, u32 cparam_n) {
    static char lab[6][16];
    const char *labels[6];
    int v[6] = {0}, ref[6] = {0};
    for (int i = 0; i < 6; i++) {
        bmg_text(kb, (u32)i, lab[i], sizeof lab[i]);
        labels[i] = lab[i];
    }
    if (kart >= 0 && (u32)kart < kparam_n && kparam && ch < 12) {
        const u16 *k = kparam + kart * 6, *b = kparam + ch * 3 * 6;
        int w = cparam && drv >= 0 && (u32)drv < cparam_n ? cparam[drv] : 0;
        for (int i = 0; i < 6; i++) {
            v[i] = k[i] + (i == 2 ? w : 0), ref[i] = b[i] + (i == 2 ? w : 0);
            if (v[i] > 100) v[i] = 100;
            if (ref[i] > 100) ref[i] = 100;
        }
    }
    if (!kart_panel(216, 86, nm, labels, v, ref)) return 0;
    for (int i = 0, d = 0; i < 3; i++) {
        if (!have[i]) continue;
        disc(344 - (nhave - 1) * 8 + d * 16, 74, 4, i == slot ? C_YEL : C_DIM);
        d++;
    }
    return 1;
}

static void screen_kart(void (*draw3d)(const Place *)) {
    static Bmg kb;
    static u16 *kparam, *cparam;
    static u32 kparam_n, cparam_n;
    static int loaded;
    if (!loaded) {
        loaded = 1;
        kparam = romfs_load("data/KartModelMenu/kartmenuparam.bin", &kparam_n);
        cparam = romfs_load("data/KartModelMenu/charmenuparam.bin", &cparam_n);
        kparam_n /= 12, cparam_n /= 2;
    }
    bmg_scan(&kb, 42, 1120, 0x0FF62C28u);
    u32 st = rd32(KART_SEL);
    int drv = is_ram_ptr(st) ? (int)rd32(st + 0x24) : -1, kart = is_ram_ptr(st) ? (int)rd32(st + 0x28) : -1;
    char nm[48], buf[48];
    header("SELECT KART", drv >= 0 && drv <= 12 ? char_name[drv] : 0);
    stage();
    scene_box(draw3d);
    int ch = kart >= 0 ? kart / 3 : -1, slot = kart >= 0 ? kart % 3 : 0;
    /* the karts the driver has: the game's kart_appear.ktbl (data/Main2D.carc: 6 bytes, then 13
     * bytes per kart, one per driver: the unlock level needed, 0 never) against the save's level
     * (4, 3 or 2 by unlock bits 19, 18, 17, else 1), as 0x0205FC98 decides */
    static u8 *ktbl;
    static u32 ktbl_n;
    if (!ktbl) {
        Narc a;
        if (narc_open(&a, "data/Main2D.carc")) {
            u32 n;
            const u8 *f = narc_file(&a, "kart_appear.ktbl", &n);
            if (f && (ktbl = malloc(n))) memcpy(ktbl, f, n), ktbl_n = n;
            free(a.data);
        }
    }
    int level = 1;
    u32 sv = rd32(0x0217A9E8);
    if (is_ram_ptr(sv) && is_ram_ptr(rd32(sv))) {
        u32 bits = rd32(sv) + 32;
        level = (rd8(bits + 2) >> 3) & 1 ? 4 : (rd8(bits + 2) >> 2) & 1 ? 3 : (rd8(bits + 2) >> 1) & 1 ? 2 : 1;
    }
    int have[3] = {1, 1, 1}, nhave = 0, my_n = 0;
    for (int i = 0; ch >= 0 && ch < 12 && i < 3; i++) {
        u32 at = 6 + (u32)(ch * 3 + i) * 13 + (u32)(drv >= 0 && drv < 13 ? drv : ch);
        if (ktbl && at < ktbl_n) have[i] = ktbl[at] != 0 && ktbl[at] <= level;
        if (have[i]) nhave++;
        if (have[i] && i <= slot) my_n = nhave;
    }
    if (ch >= 0 && ch < 12) {
        bmg_text(&kb, 6 + 3 * char_menu_order[ch] + slot, nm, sizeof nm);
        text(20, 48, strlen(nm) > 12 ? 1.5f : 2, nm, C_YEL, AL_LEFT, 1);
        snprintf(buf, sizeof buf, "%s - KART %d OF %d", char_name[ch], my_n, nhave);
        text(20, 70, 1, buf, C_DIM, AL_LEFT, 0);
        if (kart_panel_shown(nm, have, nhave, slot, kart, ch, drv, &kb, kparam, kparam_n, cparam, cparam_n)) {
            static const Prompt p_on[] = {{B_TRIANGLE, "AUTO GAS: ON"}, {B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
            static const Prompt p_off[] = {{B_TRIANGLE, "AUTO GAS: OFF"}, {B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
            footer(cfg_autogas() ? p_on : p_off, 3);
            arrows_hint("KART");
            return;
        }
        /* the DS's own layout: < kart name > with a dot per kart the driver has */
        tile(214, 44, 252, 36, 1); /* always lit: inset so its glow stays inside the panel 208..472 */
        text(340, 55, 1.5f, nm, C_YEL, AL_CENTER, 1);
        for (int t = 0; t < 7; t++) {
            rect(222 + t, 62 - t * 0.9f, 1, t * 1.8f + 1, C_YEL);
            rect(452 - t, 62 - t * 0.9f, 1, t * 1.8f + 1, C_YEL);
        }
        for (int i = 0, d = 0; i < 3; i++) {
            if (!have[i]) continue;
            disc(340 - (nhave - 1) * 8 + d * 16, 96, 4, i == slot ? C_YEL : C_DIM);
            d++;
        }
    }
    info_box(208, 116, 264, 122);
    /* stats, compared with the character's standard kart (grey part: what this kart lacks;
     * green outline: what it adds) */
    if (kart >= 0 && (u32)kart < kparam_n && kparam && ch < 12) {
        const u16 *k = kparam + kart * 6, *b = kparam + ch * 3 * 6;
        int w = cparam && drv >= 0 && (u32)drv < cparam_n ? cparam[drv] : 0;
        for (int i = 0; i < 6; i++) {
            float y = 124 + i * 19;
            int v = k[i] + (i == 2 ? w : 0), ref = b[i] + (i == 2 ? w : 0);
            if (v > 100) v = 100;
            if (ref > 100) ref = 100;
            bmg_text(&kb, (u32)i, nm, sizeof nm);
            if (!strcmp(nm, "ACCELERATION")) snprintf(nm, sizeof nm, "ACCEL."); /* the column's size, not squeezed */
            text_fit(212, y + 2, 1, nm, C_WHT, AL_LEFT, 0, 82); /* clear of the bar (audit L8) */
            const float x0 = 300, len = 136;
            rect(x0, y, len, 11, C_NAVY);
            int lo = v < ref ? v : ref;
            rect(x0, y, len * lo / 100, 11, C_YEL);
            if (v > ref) rect(x0 + len * ref / 100, y, len * (v - ref) / 100, 11, RGB(0x5E, 0xE0, 0x7A));
            if (v < ref) rect(x0 + len * v / 100, y, len * (ref - v) / 100, 11, RGB(0x55, 0x62, 0x8F));
            snprintf(buf, sizeof buf, v > ref ? "+%d" : v < ref ? "-%d" : "=", v > ref ? v - ref : ref - v);
            text(462, y + 2, 1, buf, v > ref ? RGB(0x5E, 0xE0, 0x7A) : v < ref ? RGB(0xFF, 0x8A, 0x7A) : C_DIM, AL_RIGHT, 0);
        }
    }
    /* auto gas on/off here too (△), as later Mario Karts offer it on kart select */
    static const Prompt p_on[] = {{B_TRIANGLE, "AUTO GAS: ON"}, {B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
    static const Prompt p_off[] = {{B_TRIANGLE, "AUTO GAS: OFF"}, {B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
    footer(cfg_autogas() ? p_on : p_off, 3);
    arrows_hint("KART");
}

/* 07: cup. Cursor at +0x44 of the screen's object (pointer at 0x0217D340): 0..3 the Nitro cups,
 * 4..7 the Retro ones. Names from the menus' common BMG (140 messages: cups at 37, their courses
 * four by four from 45). A cup is open as the game decides it (0x02046648): Mushroom, Flower,
 * Shell and Banana always, the others by the save's unlock bits (*(*0x0217A9E8) + 32) for the
 * race's class (race_class). */
#define RACE_CFG 0x021759A0u
/* main.c: 1 when there was a save file at boot; asked once by the WELCOME card (which the game
 * shows only for a save it starts afresh), it also marks that file to be kept as mkds.sav.bad */
int plat_save_recovered(void) __attribute__((weak));

/* pause -> QUIT in the Grand Prix asks first (audit X4): 1 while our card is up, the choice 0 NO, 1 YES */
static int quit_ask, quit_yes;
static int vsq_ask, vsq_yes; /* VS: the cup screen after a race, our QUIT VS? card (ui_filter_keys2) */
static u32 post_panel_frame; /* the last frame ui_race_post showed its panel (the HUD keeps clear of it) */
/* the cup screen (7) after × on an open cup: the game waits for a second × to start (its own question
 * is on the DS's bottom screen, which our panel covers), ○ goes back to the cups */
static int cup_chosen;
static int confirm_scr; /* likewise for a course (25), an arena (17), a mission (19): the screen whose × waits for a second ×, 0 none */
static void loading_mark(float x, float y, u32 c);
static int welcome_ok; /* the WELCOME card's OK was pressed: our code answers the game behind it */
static int dlg_step; /* which first-run question is up (0 name, 1 its use, 2 emblem) */
static int multiplayer_on(void);
static int tt_retry_offered(void);
static int last_cup; /* the cup the cup screen last pointed at (the course list follows it) */
static int tt_course = -1; /* time trials: the course last pointed at in the list (cup order 0..31) */

/* in the menus the class chosen so far lives in the menu state (*0x02174DFC: +0xD4 class, +0xD8
 * mirror); the game copies it into the race config (0x020CC744) only when the race starts, so
 * the config holds the previous race's class until then (N11) */
#define MENU_STATE 0x02174DFCu
static int race_class(void) { /* 0 50cc, 1 100cc, 2 150cc, 3 mirror; -1 unknown */
    u32 m = rd32(MENU_STATE);
    if (ui_scene() == 1 && is_ram_ptr(m)) return rd32(m + 0xD8) & 0xFF ? 3 : (int)(rd32(m + 0xD4) & 0xFF);
    u32 c = rd32(RACE_CFG);
    if (!is_ram_ptr(c)) return -1;
    return (s8)rd8(c + 0x23F) ? 3 : (int)(rd32(c + 0x1F8) & 0xFF);
}

static int cup_open(int cup) {
    /* on the cup screens (GP, time trials, VS) the game's own answer: its cup object keeps a flag
     * per cup at +0x48 (one word each), as the game drew its locks */
    u32 co = select_obj(0x0217D340);
    if (co && cup >= 0 && cup < 8) return rd32(co + 0x48 + (u32)cup * 4) & 1;
    if (cup == 0 || cup == 1 || cup == 4 || cup == 5) return 1;
    int cls = race_class();
    u32 sv = rd32(0x0217A9E8);
    if (cls < 0 || !is_ram_ptr(sv) || !is_ram_ptr(rd32(sv))) return 0;
    static const signed char add[8] = {0, 0, 0, 4, 0, 0, 8, 12};
    int bit = cls + add[cup];
    return (rd8(rd32(sv) + 32 + (u32)(bit >> 3)) >> (bit & 7)) & 1;
}

static void screen_cup(int mode) { /* 0 Grand Prix, 1 time trials, 2 VS */
    static const u32 cup_col[8] = {RGB(0xE8, 0x30, 0x2A), RGB(0xFF, 0x7A, 0x2A), RGB(0xFF, 0xD2, 0x3F), RGB(0xC8, 0x9B, 0x2A),
                                   RGB(0x2F, 0xAE, 0x3C), RGB(0xFF, 0xD9, 0x3B), RGB(0x4F, 0xD0, 0x4F), RGB(0xF0, 0xC0, 0x20)};
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    u32 o = select_obj(0x0217D340);
    int cur = o ? (int)rd16(o + 0x44) : -1;
    if (cur >= 0 && cur < 8) last_cup = cur;
    else if (mode == 2) cur = last_cup; /* the wireless screen makes its object a few frames late */
    int cls = race_class();
    char t[48], hd[48];
    static const char *const cls_name[4] = {"50CC", "100CC", "150CC", "MIRROR"};
    if (mode == 1) snprintf(hd, sizeof hd, "TIME TRIALS");
    else if (mode == 2) snprintf(hd, sizeof hd, "VS");
    else snprintf(hd, sizeof hd, "GRAND PRIX - %s", cls >= 0 && cls < 4 ? cls_name[cls] : "");
    header(hd, "SELECT CUP");
    {   /* the game's cup screen art (ui_look.c cup_art) */
        int open[8];
        char cn[4][48];
        const char *course[4] = {0, 0, 0, 0};
        for (int i = 0; i < 8; i++) open[i] = cup_open(i);
        for (int i = 0; cur >= 0 && cur < 8 && i < 4; i++) {
            const char *c = open[cur] ? bmg_text(&common_bmg, 45 + cur * 4 + i, cn[i], sizeof cn[i]) : "?????";
            while (*c == ' ') c++; /* the Retro names start with a console mark */
            course[i] = c;
        }
        if (cup_art(cur, open, course)) {
            if (mode == 0 && cls >= 0 && cls < 4) text(468, 12, 1, cls_name[cls], C_WHT, AL_RIGHT, 1);
            if (cur >= 0 && cur < 8 && open[cur] && course_picture(cur * 4)) {
                const float *f = cup_pic_frame;
                float k = f[2] / course_pic_w < f[3] / course_pic.h ? f[2] / course_pic_w : f[3] / course_pic.h;
                float w = course_pic_w * k, h = course_pic.h * k;
                sprite_draw_uv(&course_pic, (float)course_pic_w, (float)course_pic.h, f[0] + (f[2] - w) / 2, f[1] + (f[3] - h) / 2, w, h);
            }
            if (cup_chosen && mode == 0) {
                confirm_card("START THIS CUP?");
            } else {
                static const Prompt p[] = {{B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
                static const Prompt pr[] = {{B_SELECT, "RANDOM"}, {B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}}; /* time trials, VS: a random course */
                /* VS's cup screen after NEXT COURSE: B asks CONTINUE / QUIT THIS GAME on the DS; our card asks
                 * it (vsq_ask), so the circle is QUIT there */
                static const Prompt pq[] = {{B_SELECT, "RANDOM"}, {B_CROSS, "SELECT"}, {B_CIRCLE, "QUIT"}}; /* after a race: our QUIT VS? card */
                int n = mode && !multiplayer_on() ? 3 : 2;
                if (mode == 2 && vs_cup_after_race && n == 3) footer(pq, 3);
                else {
                    if (mode == 2 && vs_cup_after_race) n--;
                    footer(n == 3 || (n == 2 && mode && !multiplayer_on()) ? pr : p, n);
                }
            }
            return;
        }
    }
    /* left: the hovered cup, its four courses and the first one's picture */
    stage();
    if (cur >= 0 && cur < 8) {
        int open = cup_open(cur);
        text(18, 44, 2, open ? bmg_text(&common_bmg, 37 + cur, t, sizeof t) : "?????", C_YEL, AL_LEFT, 1);
        text(18, 64, 1, cur < 4 ? "NITRO GRAND PRIX" : "RETRO GRAND PRIX", C_DIM, AL_LEFT, 0);
        for (int i = 0; i < 4; i++) {
            float y = 78 + i * 23;
            rrect(14, y, 176, 20, 3, C_ROW, C_ROW);
            char n[4] = {(char)('1' + i), 0};
            text(24, y + 6, 1.5f, n, C_YEL, AL_LEFT, 0);
            const char *cn = open ? bmg_text(&common_bmg, 45 + cur * 4 + i, t, sizeof t) : "?????";
            while (*cn == ' ') cn++; /* the Retro names start with a console mark */
            text(40, y + 7, 1, cn, C_WHT, AL_LEFT, 0);
        }
        if (open && course_picture(cur * 4)) {
            float w = course_pic_w * 0.8f, h = course_pic.h * 0.8f;
            if (!pic_frame(102 - w / 2, 172, w, h)) rrect(102 - w / 2 - 3, 172 - 3, w + 6, h + 6, 3, C_EDGE, C_EDGE); /* the cup screen's picture frame */
            sprite_draw_uv(&course_pic, (float)course_pic_w, (float)course_pic.h, 102 - w / 2, 172, w, h);
        }
    }
    /* right: Nitro and Retro rows of four cups; the names at one scale for the whole grid */
    float name_k = 1;
    for (int cup = 0; cup < 8; cup++) {
        if (!cup_open(cup)) continue;
        bmg_text(&common_bmg, 37 + (u32)cup, t, sizeof t);
        char *sp = strchr(t, ' ');
        if (sp) *sp = 0;
        float w = text_w(t, 1);
        if (w > 52 && 52 / w < name_k) name_k = 52 / w;
    }
    for (int row = 0; row < 2; row++) {
        float y = 38 + row * 106;
        text(214, y - 3, 1, row ? "RETRO" : "NITRO", C_NAVY, AL_LEFT, 0);
        for (int i = 0; i < 4; i++) {
            int cup = row * 4 + i, on = cup == cur, open = cup_open(cup);
            float x = 215 + i * 64; /* centred in the panel 208..472 */
            float yy = y + 17;
            tile(x, yy, 58, 80, on);
            if (open) {
                cups_load();
                if (cup_marks[cup].tex) {
                    disc(x + 29, yy + 30, 22, on ? C_ON0 : C_TILE1);
                    sprite_draw(&cup_marks[cup], x + 9, yy + 10, 40, 40);
                } else {
                    disc(x + 29, yy + 30, 20, cup_col[cup]);
                }
                bmg_text(&common_bmg, 37 + cup, t, sizeof t);
                char *sp = strchr(t, ' ');
                if (sp) *sp = 0; /* "MUSHROOM CUP" -> "MUSHROOM" */
                (void)name_k; /* the hovered cup is named in the box on the left */
            } else {
                disc(x + 29, yy + 30, 20, C_NAVY);
                text(x + 29, yy + 23, 2, "?", C_DIM, AL_CENTER, 0);
            }
        }
    }
    if (cup_chosen && mode == 0) { /* the game's "start this cup?" in our words, over the cups */
        info_box(222, 204, 236, 34);
        frame_rect(222, 204, 236, 34, 2, C_YEL);
        text(340, 214, 1.5f, "START THIS CUP?", C_YEL, AL_CENTER, 1);
        static const Prompt pc[] = {{B_CROSS, "START"}, {B_CIRCLE, "BACK"}};
        footer(pc, 2);
    } else {
        static const Prompt p[] = {{B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
        footer(mode ? pr_select_back : p, 2);
    }
}

/* 16: VS rules. The screen's object (pointer at 0x0217D348): +0x60 the row (0 class, 1 CPU,
 * 2 course, 3 rules, 4 team, 5 OK), then the values: +0x68 class, +0x6C CPU (1 easy .. 3 hard),
 * +0x70 course order (0 in order, 1 random, 2 choose), +0x74 rules (2 free), +0x78 team (1 on).
 * Labels from the screen's BMG (24 messages: CLASS .. TEAM, then the values). */
static void screen_vs_rules(int battle) {
    static Bmg rb;
    bmg_scan(&rb, 24, 576, 0xDA162124u);
    u32 o = select_obj(0x0217D348);
    int row = o ? (int)rd32(o + 0x60) : -1;
    if (row == 4 && rules_ok) row = 5; /* × on TEAM: the game's cursor went to OK */
    int cls = o ? (int)rd32(o + 0x68) : 0, cpu = o ? (int)rd32(o + 0x6C) : 2, crs = o ? (int)rd32(o + 0x70) : 2;
    if (!battle && vs_mirror_pick && cls == 2) cls = 3; /* our MIRROR over the game's 150 (ui_filter_keys2) */
    int rules = o ? (int)rd32(o + 0x74) : 2, team = o ? (int)rd32(o + 0x78) : 0;
    header(battle ? "BATTLE" : "VS", "RULES");
    char lab[32], val[32];
    /* rules: 0 a number of wins, 1 a number of races (the number at +0x88, L/R), 2 free */
    int count = o ? (int)rd8(o + 0x88) : 0;
    u32 vmsg[5] = {5u + (u32)(cls & 3), 10u + (u32)(cpu >= 1 && cpu <= 3 ? cpu : 2), 14u + (u32)(crs >= 0 && crs <= 2 ? crs : 2),
                   rules == 2 ? 19u : rules == 0 ? 17u : 18u, team ? 9u : 10u};
    for (int i = battle ? 1 : 0; i < 5; i++) { /* battle has no class row */
        float y = 42 + (i - (battle ? 1 : 0)) * 34;
        int on = i == row;
        tile(16, y, 284, 28, on);
        float yy = y;
        const char *lb = battle && i == 2 ? "ARENA" : bmg_text(&rb, (u32)i, lab, sizeof lab); /* battle picks arenas */
        text(30, yy + 9, 1.5f, lb, on ? C_YEL : C_WHT, AL_LEFT, 1); /* 11 px capitals in the 28 px bar */
        const char *v = bmg_text(&rb, vmsg[i], val, sizeof val);
        while (*v == ' ') v++;
        char vv[48];
        if (i == 3 && rules != 2) { /* "WIN(S)" / "RACE(S)": the plural the number asks for */
            char w[40];
            int k = 0;
            for (const char *q = v; *q && k < (int)sizeof w - 1; q++) {
                if (q[0] == '(' && (q[1] == 's' || q[1] == 'S') && q[2] == ')') {
                    if (count != 1) w[k++] = q[1];
                    q += 2;
                } else w[k++] = *q;
            }
            w[k] = 0;
            snprintf(vv, sizeof vv, "%d %s", count, w), v = vv;
        }
        for (char *q = (char *)v; *q; q++) if (*q >= 'a' && *q <= 'z') *q -= 32; /* "50cc" as on the class screen */
        float vx = picker_arrows(186, 16 + 284, yy + 14, on); /* both arrows inside the bar */
        text(vx, yy + 9, 1.5f, v, on ? C_WHT : C_DIM, AL_CENTER, 0); /* centred between the arrows */
    }
    if (!small_button(110, 216, 96, 26, row == 5)) tile(110, 216, 96, 26, row == 5);
    text(158, 224, 1.5f, "OK", row == 5 ? C_YEL : C_WHT, AL_CENTER, 1);
    /* what the row does */
    static const char *const help_battle[6][3] = {
        {"", "", ""},
        {"CPU KART", "HOW HARD THE CPU RIVALS", "FIGHT."},
        {"ARENA", "THE ARENAS IN ORDER, A RANDOM", "ONE, OR CHOOSE EACH ARENA."},
        {"RULES", "PLAY TO A NUMBER OF WINS OR", "BATTLES, OR FREELY."},
        {"TEAM", "TWO TEAMS SHARE THEIR SCORE.", ""},
        {"OK", "TO THE ARENA SELECTION.", ""},
    };
    static const char *const help[6][3] = {
        {"ENGINE CLASS", "HOW FAST EVERY KART GOES.", ""},
        {"CPU KART", "HOW FAST AND HOW AGGRESSIVE", "THE CPU RIVALS DRIVE."},
        {"COURSE", "THE CUP ORDER, A RANDOM ONE,", "OR CHOOSE EACH COURSE."},
        {"RULES", "PLAY TO A NUMBER OF WINS OR", "RACES, OR FREELY."},
        {"TEAM", "TWO TEAMS SHARE THEIR POINTS.", ""},
        {"OK", "TO THE COURSE SELECTION.", ""},
    };
    info_box(312, 42, 152, 200);
    if (row >= 0 && row <= 5) {
        const char *const *h = battle ? help_battle[row] : help[row];
        text(324, 54, 1.5f, h[0], C_YEL, AL_LEFT, 1);
        /* the help as one text in one size, wrapped by words to the box (each line fitted on its
         * own came out in two sizes inside one sentence) */
        char all[160];
        snprintf(all, sizeof all, "%s %s%s", h[1], h[2], row == 3 && rules != 2 ? "  HOW MANY: L OR R CHANGES IT." : "");
        float y = 80;
        const char *q = all;
        while (*q && y < 230) {
            while (*q == ' ') q++;
            char line[64];
            int n = 0, cut = 0;
            for (int i = 0; q[i] && n < 63; i++) {
                line[n++] = q[i], line[n] = 0;
                if (q[i + 1] == ' ' || !q[i + 1]) {
                    if (text_w(line, 1.25f) > 130 && cut) break;
                    cut = n;
                }
            }
            if (!cut) cut = n;
            line[cut] = 0;
            text(324, y, 1.25f, line, C_WHT, AL_LEFT, 0);
            q += cut, y += 18;
        }
    }
    static const Prompt p[] = {{B_CROSS, "NEXT"}, {B_CIRCLE, "BACK"}};
    footer(p, 2);
    arrows_hint("CHANGE");
}

/* 17: battle mode. Cursor at +0x44 of the screen's object (pointer at 0x02174E3C): 0 balloon
 * battle, 1 shine runners; names from the menus' common BMG (84, 85). */
/* the wireless game select (menu screen 14 on the multiplayer path): VS, balloon battle, shine
 * runners, the cursor where the battle select keeps it */
int wm_session_active(void);
int wm_is_host(void);
static void screen_mp_game(void) {
    u32 o = select_obj(0x02174E3C);
    int cur = o ? (int)rd16(o + 0x44) : -1;
    static const char *const name[3] = {"VS", "BALLOON BATTLE", "SHINE RUNNERS"};
    static const Prompt p_guest[] = {{B_CIRCLE, "LEAVE"}};
    const int guest = !wm_is_host();
    static const char *const sub[3] = {"RACE EACH OTHER", "POP THE RIVALS' BALLOONS", "HOLD THE MOST SHINES"};
    header("MULTIPLAYER", "SELECT GAME");
    /* the game's own bars (VS from the mode bars, the two battles from the battle screen's), what the
     * hovered one is in the text window at the left, as the battle screen has it */
    int bars = 1; /* all or nothing: every bar's piece in before any is drawn */
    for (int i = 0; i < 2; i++) bars &= piece(P_MODE0 + 4 + i) != 0 && piece(P_BATTLE + i) != 0 && piece(P_BATTLE + 2 + i) != 0;
    if (bars) {
        mode_bar(2, cur == 0, 64), battle_bar(0, cur == 1, 116), battle_bar(1, cur == 2, 168);
        if (cur >= 0 && cur < 3) {
            info_box(10, 44, 206, 104);
            text(113, 58, 2, name[cur], C_YEL, AL_CENTER, 1);
            text(113, 88, 1, sub[cur], C_WHT, AL_CENTER, 0);
            if (guest) text(113, 122, 1, "THE HOST CHOOSES", C_YEL, AL_CENTER, 0);
        }
        guest ? footer(p_guest, 1) : footer(pr_select_back, 2);
        return;
    }
    for (int i = 0; i < 3; i++) {
        float y = 50 + i * 64;
        int on = i == cur;
        tile(112, y, 256, 52, on);
        text_fit(126, y + 8, 2, name[i], on ? C_YEL : C_WHT, AL_LEFT, 1, 228);
        text_fit(126, y + 32, 1, sub[i], C_DIM, AL_LEFT, 0, 228);
    }
    guest ? footer(p_guest, 1) : footer(pr_select_back, 2);
}

static void screen_battle_mode(void) {
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    u32 o = select_obj(0x02174E3C);
    int cur = o ? (int)rd16(o + 0x44) : -1;
    static const char *const desc[2][2] = {{"POP THE RIVALS' BALLOONS.", "THE LAST ONE WITH BALLOONS WINS."},
                                          {"COLLECT THE SHINES AND HOLD", "THE MOST WHEN THE TIME RUNS OUT."}};
    header("BATTLE", 0);
    char t[48];
    if (battle_bar(0, cur == 0, 70)) { /* the game's own bars at the right, what they do in its window */
        battle_bar(1, cur == 1, 120);
        if (cur >= 0 && cur < 2) {
            info_box(10, 44, 206, 104);
            text(113, 58, 2, bmg_text(&common_bmg, 84 + (u32)cur, t, sizeof t), C_YEL, AL_CENTER, 1);
            char d[96];
            snprintf(d, sizeof d, "%s %s", desc[cur][0], desc[cur][1]);
            text_wrap(22, 84, 182, 1, d, C_WHT, 16);
        }
        footer(pr_select_back, 2);
        return;
    }
    for (int i = 0; i < 2; i++) {
        float x = 24 + i * 222, y = 60;
        int on = i == cur;
        tile(x, y, 210, 130, on);
        float yy = y;
        if (i == 0) { /* balloons */
            disc(x + 90, yy + 46, 18, C_RED);
            disc(x + 118, yy + 52, 18, RGB(0x30, 0x80, 0xFF));
        } else {
            CV *v = sceGuGetMemory(12 * sizeof(CV)); /* a star for the shine */
            v[0] = (CV){C_YEL, x + 105, yy + 48, 0};
            for (int k = 0; k <= 10; k++) {
                float a = -1.5708f + k * 0.6283f, r = (k & 1) ? 9 : 22;
                v[k + 1] = (CV){C_YEL, x + 105 + r * cosf(a), yy + 48 + r * sinf(a), 0};
            }
            colored(GU_TRIANGLE_FAN, v, 12);
        }
        text(x + 105, yy + 84, 2, bmg_text(&common_bmg, 84 + (u32)i, t, sizeof t), on ? C_YEL : C_WHT, AL_CENTER, 1);
        text_fit(x + 105, yy + 104, 1, desc[i][0], C_DIM, AL_CENTER, 0, 196);
        text_fit(x + 105, yy + 116, 1, desc[i][1], C_DIM, AL_CENTER, 0, 196);
    }
    footer(pr_select_back, 2);
}

/* 08 (time trials): the courses of the chosen cup. Cursor at +0x50 of the screen's object
 * (pointer at 0x0217D344): 0..3 the courses, 4 back. */
/* A time trials record in the save (the RAM copy at *(*0x0217A9E8)): 28-byte entries, byte 0 set
 * when used, bytes 1..3 the time (minutes 7 bits, seconds 7 bits, milliseconds 10 bits), the
 * player's character at +4, the name (10 UTF-16 letters) at +8. Best times: 5 ranks x 32 courses
 * from +0x804 (rank-major, courses in cup order); best laps: 32 from +0x1984. Read from host runs
 * (a time trial finished on Figure-8 Circuit and on SNES Mario Circuit 1). */
static const char *tt_record(u32 off, char *out) {
    u32 sv = rd32(0x0217A9E8);
    u32 base = is_ram_ptr(sv) ? rd32(sv) : 0;
    if (!is_ram_ptr(base) || !rd8(base + off)) return "--:--.---";
    u32 t = rd8(base + off + 1) | rd8(base + off + 2) << 8 | rd8(base + off + 3) << 16;
    snprintf(out, 16, "%u:%02u.%03u", t & 0x7F, (t >> 7) & 0x7F, (t >> 14) % 1000);
    return out;
}

/* a cup's course list: time trials' (screen 25: four courses and BACK) and VS's (12/13: the four,
 * the cursor wrapping) */
static void screen_course_list(int vs) {
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    u32 o = select_obj(0x0217D344);
    int cur = o ? (int)rd16(o + 0x50) : -1;
    char t[48];
    header(vs ? "VS" : "TIME TRIALS", "SELECT COURSE");
    {   /* the game's course choice: its cup panel with the hovered course's slot lit (ui_look.c) */
        char cn[4][48];
        const char *course[4];
        for (int i = 0; i < 4; i++) {
            const char *c = bmg_text(&common_bmg, 45 + (u32)last_cup * 4 + (u32)i, cn[i], sizeof cn[i]);
            while (*c == ' ') c++;
            course[i] = c;
        }
        if (cur >= 0 && cur < 4 && !vs) tt_course = last_cup * 4 + cur;
        if (course_panel(last_cup, 1, course, cur < 4 ? cur : -1)) {
            int pc = cur >= 0 && cur < 4 ? last_cup * 4 + cur : last_cup * 4;
            if (course_picture(pc)) {
                const float *f = cup_pic_frame;
                float k = f[2] / course_pic_w < f[3] / course_pic.h ? f[2] / course_pic_w : f[3] / course_pic.h;
                float w = course_pic_w * k, h = course_pic.h * k;
                sprite_draw_uv(&course_pic, (float)course_pic_w, (float)course_pic.h, f[0] + (f[2] - w) / 2, f[1] + (f[3] - h) / 2, w, h);
            }
            if (!vs && cur >= 0 && cur < 4) { /* BEST TIME and BEST LAP, as the game shows them on its top screen (A17) */
                char bt[16], bl[16];
                info_box(272, 44, 196, 120);
                text(370, 58, 1, "BEST TIME", C_DIM, AL_CENTER, 0);
                text(370, 74, 2, tt_record(0x804 + (u32)pc * 28, bt), C_WHT, AL_CENTER, 1);
                text(370, 112, 1, "BEST LAP", C_DIM, AL_CENTER, 0);
                text(370, 128, 2, tt_record(0x1984 + (u32)pc * 28, bl), C_WHT, AL_CENTER, 1);
            }
            /* (the game's touch BACK, the list's fifth row, is not offered: ○ is back, as the strip says) */
            multiplayer_on() ? footer(pr_select_back, 2) : footer(pr_cup_select_back, 3);
            return;
        }
    }
    stage();
    text(102, 46, 2, bmg_text(&common_bmg, 37 + (u32)last_cup, t, sizeof t), C_YEL, AL_CENTER, 1);
    text(102, 68, 1, last_cup < 4 ? "NITRO GRAND PRIX" : "RETRO GRAND PRIX", C_DIM, AL_CENTER, 0);
    if (cur >= 0 && cur < 4 && !vs) tt_course = last_cup * 4 + cur;
    if (cur >= 0 && cur < 4 && course_picture(last_cup * 4 + cur)) { /* the hovered course's picture */
        float w = course_pic_w * 1.1f, h = course_pic.h * 1.1f;
        if (!pic_frame(102 - w / 2, 86, w, h)) rrect(102 - w / 2 - 3, 86 - 3, w + 6, h + 6, 3, C_EDGE, C_EDGE); /* the cup screen's picture frame */
        sprite_draw_uv(&course_pic, (float)course_pic_w, (float)course_pic.h, 102 - w / 2, 86, w, h);
        /* BEST TIME and BEST LAP, as the game shows them on its top screen (A17; time trials only:
         * the wireless VS list uses this screen too) */
        char bt[16], bl[16];
        if (vs) goto list;
        int course = last_cup * 4 + cur;
        if (!vs) {
            text(102, 172, 1, "BEST TIME", C_DIM, AL_CENTER, 0);
            text(102, 186, 1.5f, tt_record(0x804 + (u32)course * 28, bt), C_WHT, AL_CENTER, 1);
            text(102, 208, 1, "BEST LAP", C_DIM, AL_CENTER, 0);
            text(102, 222, 1.5f, tt_record(0x1984 + (u32)course * 28, bl), C_WHT, AL_CENTER, 1);
        }
    } else {
        cups_load();
        if (cup_marks[last_cup].tex) sprite_draw(&cup_marks[last_cup], 62, 100, 80, 80);
    }
list:
    for (int i = 0; i < 4; i++) { /* (time trials' fifth row, the touch BACK, is not offered: ○ is back) */
        float y = (vs ? 64 : 44) + i * 40;
        int on = i == cur;
        tile(212, y, 256, 32, on);
        float yy = y;
        if (i < 4) {
            char n[4] = {(char)('1' + i), 0};
            text(226, yy + 11, 2, n, C_YEL, AL_LEFT, 1); /* 11 px digits and capitals in the 32 px bar */
            const char *cn = bmg_text(&common_bmg, 45 + (u32)last_cup * 4 + (u32)i, t, sizeof t);
            while (*cn == ' ') cn++;
            text_fit(250, yy + 11, 1.5f, cn, on ? C_YEL : C_WHT, AL_LEFT, 1, 206);
        } else {
            text(339, yy + 11, 1.5f, "BACK", on ? C_YEL : C_WHT, AL_CENTER, 1);
        }
    }
    multiplayer_on() ? footer(pr_select_back, 2) : footer(pr_cup_select_back, 3);
}

/* 26: time trials' ghost, after the course. The screen's object (pointer at 0x021A9BD4, read only on
 * this screen): +0x60 the ghost raced, as ◀▶ step through them: 0 none, 1 the player's own, 3 the
 * staff's (2, a received one, not on the PSP). Each ghost's header ("NKPG" own, "NKDG" staff) at
 * *(*0x0217D354 + 4 (choice - 1)): +9 the time (as the records), +0xC the name (UTF-16, 10).
 * × asks the game's OK/BACK, our card. */
static u32 ghost_header(int choice) {
    u32 gm = rd32(0x0217D354);
    if (choice < 1 || choice > 3 || !is_ram_ptr(gm)) return 0;
    u32 h = rd32(gm + (u32)(choice - 1) * 4);
    return is_ram_ptr(h) && rd8(h) == 'N' && rd8(h + 1) == 'K' && rd8(h + 3) == 'G' ? h : 0;
}
static void screen_ghost(void) {
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    u32 o = select_obj(0x021A9BD4);
    int choice = o ? (int)rd32(o + 0x60) : -1;
    char t[48];
    header("TIME TRIALS", "GHOST");
    stage();
    int course = tt_course >= 0 ? tt_course : last_cup * 4;
    text(102, 46, 2, bmg_text(&common_bmg, 37 + (u32)(course / 4), t, sizeof t), C_YEL, AL_CENTER, 1);
    const char *cn = bmg_text(&common_bmg, 45 + (u32)course, t, sizeof t);
    while (*cn == ' ') cn++;
    text_fit(102, 68, 1, cn, C_WHT, AL_CENTER, 0, 180);
    if (course_picture(course)) {
        float w = course_pic_w * 1.1f, h = course_pic.h * 1.1f;
        if (!pic_frame(102 - w / 2, 86, w, h)) rrect(102 - w / 2 - 3, 86 - 3, w + 6, h + 6, 3, C_EDGE, C_EDGE); /* the cup screen's picture frame */
        sprite_draw_uv(&course_pic, (float)course_pic_w, (float)course_pic.h, 102 - w / 2, 86, w, h);
    }
    char bt[16], bl[16];
    text(102, 172, 1, "BEST TIME", C_DIM, AL_CENTER, 0);
    text(102, 186, 1.5f, tt_record(0x804 + (u32)course * 28, bt), C_WHT, AL_CENTER, 1);
    text(102, 208, 1, "BEST LAP", C_DIM, AL_CENTER, 0);
    text(102, 222, 1.5f, tt_record(0x1984 + (u32)course * 28, bl), C_WHT, AL_CENTER, 1);
    /* right: the ghost to race, ◀▶ as the game's, and its time and driver */
    static const char *const label[4] = {"NO GHOST", "YOUR GHOST", "RECEIVED GHOST", "STAFF GHOST"};
    tile(222, 60, 236, 44, 1);
    float gx = picker_arrows(238, 222 + 236, 82, 1); /* the game's arrows either side, inside the bar */
    text(gx, 72, 2, choice >= 0 && choice < 4 ? label[choice] : "", C_YEL, AL_CENTER, 1);
    u32 h = ghost_header(choice);
    /* MY GHOST DATA: the game shows the course's own best record there (time, driver, kart, name:
     * the save's time trials entry, rank 0), not the ghost buffer, which holds the last ghost saved
     * on any course (py-desmume, the audit's save on Yoshi Falls: 1:06.352 Toad "mke" where the
     * buffer read Figure-8's 1:58.713 Mario, audit t15) */
    u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0;
    u32 rec = choice == 1 && is_ram_ptr(sb) && rd8(sb + 0x804 + (u32)course * 28) ? sb + 0x804 + (u32)course * 28 : 0;
    if (choice == 1) h = 0;
    if (h || rec) {
        /* the ghost's driver and kart: the header's u16 at +4, driver in bits 0..3, kart id in 4..9
         * (docs/design/NATIVE_UI.md, host runs); a record: the kart id at +4, its driver id * 3 + 0..2 */
        u32 dk = h ? (rd8(h + 4) | rd8(h + 5) << 8) : 0;
        int gk = h ? (int)((dk >> 4) & 0x3F) : (int)rd8(rec + 4), gd = h ? (int)(dk & 15) : gk / 3;
        info_box(222, 110, 236, 90); /* 110..200: the START THIS RUN? card (204..238) under it, 4 px clear */
        u32 v = h ? (rd8(h + 9) | rd8(h + 10) << 8 | rd8(h + 11) << 16) : (rd8(rec + 1) | rd8(rec + 2) << 8 | rd8(rec + 3) << 16);
        char tm[16], nm[12];
        snprintf(tm, sizeof tm, "%u:%02u.%03u", v & 0x7F, (v >> 7) & 0x7F, (v >> 14) % 1000);
        text(240, 122, 1, "TIME", C_DIM, AL_LEFT, 0);
        text(440, 118, 2, tm, C_WHT, AL_RIGHT, 1);
        if (choice == 1) { /* the player's own: their name (the staff's are in Japanese) */
            int n = 0;
            for (; n < 10; n++) {
                u32 c = rd16(rec + 8 + (u32)n * 2);
                if (!c) break;
                nm[n] = c >= 0x20 && c < 0x7F ? (char)c : '?';
            }
            nm[n] = 0;
            text(240, 150, 1, "DRIVER", C_DIM, AL_LEFT, 0);
            text_fit(440, 146, 1.5f, nm, C_WHT, AL_RIGHT, 0, 130);
        } else {
            text(240, 150, 1, "SET BY", C_DIM, AL_LEFT, 0);
            text(440, 146, 1.5f, "NINTENDO", C_WHT, AL_RIGHT, 0);
        }
        /* KART: its icon as the Records screen draws it, with the driver's face before it */
        text(240, 178, 1, "KART", C_DIM, AL_LEFT, 0);
        if (gk <= 36 && kart_icon(424, 182, gk, 1)) { /* (36: Shy Guy's, his face 12) */
            faces_load();
            if (gd <= 12 && faces[gd].tex && !draw_shrunk(faces[gd].tex, faces[gd].cw ? faces[gd].cw : faces[gd].w, faces[gd].h, faces[gd].w, 386, 182, 26))
                sprite_draw(&faces[gd], 373, 169, 26, 26);
        }
    } else if (choice == 0) {
        text(340, 156, 1, "RACE ALONE", C_DIM, AL_CENTER, 0);
    }
    footer(pr_select_back, 2);
    arrows_hint("GHOST");
}

/* time trials menu. Cursor at +0x28 of the screen's object (pointer at 0x021A9BC0): 0 time
 * trials, 1 send ghost, 2 receive ghost (DS wireless; not on the PSP). */
static void screen_tt_menu(void) {
    u32 o = select_obj(0x021A9BC0);
    int cur = o ? (int)rd16(o + 0x28) : -1;
    static const char *const name[3] = {"TIME TRIALS", "SEND GHOST", "RECEIVE GHOST"};
    static const char *const sub[3] = {"RACE YOUR BEST TIME AND GHOSTS", "NOT AVAILABLE", "NOT AVAILABLE"};
    header("TIME TRIALS", 0);
    for (int i = 0; i < 1; i++) { /* ghost exchange is DS wireless: only TIME TRIALS (T2; the cursor stays) */
        float y = 117;
        int on = i == cur || cur > 0;
        if (tt_menu_bar(100, 100, on)) { /* the game's bar and lettering, what it does under it */
            text(240, 150, 1, sub[i], C_WHT, AL_CENTER, 1);
            continue;
        }
        tile(80, y, 320, 50, on);
        float yy = y;
        text(100, yy + 12, 2, name[i], i ? C_DIM : on ? C_YEL : C_WHT, AL_LEFT, 1);
        text(100, yy + 34, 1, sub[i], C_DIM, AL_LEFT, 0);
    }
    footer(pr_select_back, 2);
}

static void fit_screen(int sub, float x, float y, float w, float h, void (*draw3d)(const Place *));

/* 19: mission grid. Cursor at +0x9E of the screen's object (pointer at 0x021CA3F4): mission 0..7,
 * 8 the boss, laid out as on the DS (rows 1 2 3 / 4 boss 5 / 6 7 8). The briefing is the game's own
 * top screen in the scene box (the chosen level is not read yet). */
static int mr_level = -1; /* the level last lit on the level screen (the grid's goal text) */
static void screen_mission_grid(int main_top, void (*draw3d)(const Place *)) {
    u32 o = select_obj(0x021CA3F4);
    int cur = o ? (int)rd16(o + 0x9E) : -1;
    header("MISSIONS", 0);
    stage();
    /* the lit mission's goal in the game's own words (Menu_us mission.bmg: level * 9 + mission, the
     * boss ninth) in our text window, as the other screens' panels; the game's top screen (its small
     * DS font in a yellow box) only when the level or the file is not known */
    static Bmg mb;
    bmg_scan(&mb, 63, 7136, 0xF2FB3FF4u);
    char gl[5][48];
    int ngl = mr_level >= 0 && cur >= 0 && cur < 9 ? bmg_lines(&mb, (u32)(mr_level * 9 + cur), "", gl, 5) : 0;
    if (ngl > 0 && gl[0][0]) {
        char t[24];
        if (cur == 8) snprintf(t, sizeof t, "LEVEL %d BOSS", mr_level + 1);
        else snprintf(t, sizeof t, "MISSION %d-%d", mr_level + 1, cur + 1);
        text(102, 56, 2, t, C_YEL, AL_CENTER, 1);
        info_box(14, 84, 176, 24 + ngl * 17);
        const char *lp[5];
        for (int i = 0; i < ngl; i++) lp[i] = gl[i];
        text_lines(26, 96, 17, lp, ngl, 152, C_WHT);
    } else fit_screen(main_top ? 0 : 1, 12, 40, 180, 204, draw3d);
    static const signed char at[9] = {0, 1, 2, 3, 5, 6, 7, 8, 4}; /* mission -> grid cell */
    for (int m = 0; m < 9; m++) {
        int cell = at[m], col = cell % 3, row = cell / 3;
        float x = 214 + col * 84, y = 42 + row * 68;
        int on = m == cur;
        char t[12];
        snprintf(t, sizeof t, "%d", m + 1);
        if (!mission_box(x, y, on, m == 8, m == 8 ? 0 : t)) tile(x, y, 78, 60, on);
        else if (m != 8) continue;
        float yy = y;
        if (m == 8) { /* the game's own boss cell (centre (128,80) of the touch screen): a dark
                       * silhouette while the eight missions are not all done, the boss once open (U5) */
            const float s = 1.1f;
            Place p = {x + 39 - 128 * s, y + 30 - 80 * s, s, s};
            sceGuScissor((int)x + 3, (int)y + 3, 72, 54);
            bg_ge_draw(main_top ? 1 : 0, &p, 0);
            sceGuScissor(0, 0, 480, 272);
            if (on) frame_rect(x, y, 78, 60, 2, C_YEL);
            continue;
        }
        else snprintf(t, sizeof t, "%d", m + 1);
        text(x + 39, yy + 22, 2, t, m == 8 ? C_RED : on ? C_YEL : C_WHT, AL_CENTER, 1);
    }
    footer(pr_select_back, 2);
}

/* 17: battle arena. Cursor at +8 of the screen's object (pointer at 0x021A9BD8): the DS list order,
 * four Nitro arenas then two Retro ones; names from the common BMG (77 Block Fort .. 82 Tart Top). */
static void screen_arena(void) {
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    u32 o = select_obj(0x021A9BD8);
    int cur = o ? (int)rd32(o + 8) : -1;
    static const u8 msg[6] = {79, 80, 81, 82, 77, 78};
    char t[48];
    header("BATTLE", "SELECT ARENA");
    stage();
    if (cur >= 0 && cur < 6) {
        if (arena_picture(cur)) { /* the arena's picture, as the DS shows it, over its name */
            info_box(19, 44, 166, 126); /* the picture in the game's window */
            sprite_draw_uv(&arena_pic, 106, 80, 22.5f, 47, 159, 120);
            text_fit(102, 182, 2, bmg_text(&common_bmg, msg[cur], t, sizeof t), C_YEL, AL_CENTER, 1, 176);
            text(102, 206, 1, cur < 4 ? "NITRO ARENA" : "RETRO ARENA", C_DIM, AL_CENTER, 0);
        } else {
            text_fit(102, 100, 2, bmg_text(&common_bmg, msg[cur], t, sizeof t), C_YEL, AL_CENTER, 1, 176);
            text(102, 126, 1, cur < 4 ? "NITRO ARENA" : "RETRO ARENA", C_DIM, AL_CENTER, 0);
        }
    }
    for (int i = 0; i < 6; i++) {
        float y = 40 + i * 35;
        int on = i == cur;
        if (arena_bar(i, on, y)) continue; /* the game's own arena bars */
        tile(212, y, 256, 29, on);
        text(226, y + 10, 1.5f, bmg_text(&common_bmg, msg[i], t, sizeof t), on ? C_YEL : C_WHT, AL_LEFT, 1);
        text(456, y + 11, 1, i < 4 ? "NITRO" : "RETRO", C_DIM, AL_RIGHT, 0);
    }
    static const Prompt pr[] = {{B_SELECT, "RANDOM"}, {B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}}; /* a random arena (random_course_keys) */
    static const Prompt prq[] = {{B_SELECT, "RANDOM"}, {B_CROSS, "SELECT"}, {B_CIRCLE, "QUIT"}}; /* after a match: our QUIT BATTLE? card */
    if (multiplayer_on()) footer(pr_select_back, 2);
    else footer(arena_after_race ? prq : pr, 3);
}

/* 18: mission levels (MS2). Cursor at +0x4C of the screen's object (pointer at 0x021CA3F0): level
 * 0..6, laid out as on the DS (three, three, the seventh under the middle). A level's nine missions
 * (eight and the boss) are bytes of the save's NKMR block (*(*0x0217A9E8) + 0x1E04 + level * 9): 0 not
 * done, else bit 0 done and the rank above it (E D C B A, stars). A level opens when the one before is
 * all done, the seventh shows once the sixth is; found on host runs with the save's bytes set. */
static int mission_level_state(int lv, int *rank) { /* 0 locked, 1 open, 2 all done (rank set) */
    u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0;
    if (!is_ram_ptr(sb)) return lv == 0;
    int done = 1, low = 7;
    for (int m = 0; m < 9; m++) {
        int v = rd8(sb + 0x1E04 + (u32)(lv * 9 + m));
        if (!(v & 1) || v > 15) done = 0;
        else if ((v >> 1) < low) low = v >> 1;
    }
    *rank = done ? low : -1;
    if (done) return 2;
    if (lv == 0) return 1;
    int r;
    return mission_level_state(lv - 1, &r) == 2;
}

static void screen_mission_levels(void) {
    u32 o = select_obj(0x021CA3F0);
    int cur = o ? (int)rd8(o + 0x4C) : -1;
    if (cur >= 0 && cur < 7) mr_level = cur;
    header("MISSIONS", "SELECT LEVEL");
    stage();
    text(102, 100, 2, "MISSION RUN", C_YEL, AL_CENTER, 1);
    text(102, 132, 1, "EACH LEVEL HAS EIGHT", C_WHT, AL_CENTER, 0);
    text(102, 146, 1, "MISSIONS AND A BOSS.", C_WHT, AL_CENTER, 0);
    static const char *const rk[8] = {"E", "D", "C", "B", "A", "*", "**", "***"};
    int r6;
    int seventh = mission_level_state(5, &r6) == 2;
    for (int lv = 0; lv < (seventh ? 7 : 6); lv++) {
        int col = lv < 6 ? lv % 3 : 1, row = lv < 6 ? lv / 3 : 2;
        float x = 214 + col * 84, y = 46 + row * 64;
        int rank, st = mission_level_state(lv, &rank), on = lv == cur;
        if (mission_level_box(x, y, lv, st, on, rank)) continue;
        tile(x, y, 78, 56, on && st);
        if (!st) rrect(x, y, 78, 56, 4, 0xB0606060, 0xB0606060); /* locked: as the DS greys it */
        char t[16];
        snprintf(t, sizeof t, "LEVEL %d", lv + 1);
        text(x + 39, y + 12, 1.5f, t, !st ? C_DIM : on ? C_YEL : C_WHT, AL_CENTER, 1);
        if (st == 2) {
            if (rank < 5) {
                snprintf(t, sizeof t, "RANK  %s", rk[rank]);
                text(x + 39, y + 34, 1, t, C_WHT, AL_CENTER, 0);
            } else {
                /* RANK and its stars as one centred group, laid out from the word's own width */
                int ns = rank - 4;
                if (ns == 3) { /* three stars and RANK do not fit on one line of the tile: RANK above */
                    text(x + 39, y + 29, 1, "RANK", C_WHT, AL_CENTER, 0);
                    if (!font_stars(x + 27, y + 46, 3, 12)) for (int k = 0; k < 3; k++) star5(x + 39 + (k - 1) * 12, y + 46, 5.5f, C_YEL);
                    continue;
                }
                float tw = text_w("RANK", 1), gw = tw + 7 + ns * 12 - 2, gx = x + 39 - gw / 2;
                text(gx, y + 34, 1, "RANK", C_WHT, AL_LEFT, 0);
                if (!font_stars(gx + tw + 12, y + 39, ns, 12)) for (int k = 0; k < ns; k++) star5(gx + tw + 7 + 5 + k * 12, y + 39, 5.5f, C_YEL);
            }
        }
    }
    footer(pr_select_back, 2);
}

/* Records tables (R1b), drawn from the save: the Grand Prix per cup (each class: trophy, total time,
 * points, rank; the record at +0x404 + (class * 8 + cup) * 28) and time trials per course (five best
 * times and the best lap: +0x804 + (rank * 32 + course) * 28, +0x1984 + course * 28). Left/right page
 * them (ours: the game's own table is not shown, its touch arrows were the only way to page it). */
static void screen_records_table(int kind) {
    u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0;
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    char t[48], v[24];
    int n = kind == 0 ? 8 : 32;
    if (rec_page < 0) rec_page += n;
    rec_page %= n;
    header("RECORDS", kind == 0 ? "GRAND PRIX" : "TIME TRIALS");
    stage();
    /* the page: cup or course name, and its place among the others */
    const char *nm = bmg_text(&common_bmg, kind == 0 ? 37 + (u32)rec_page : 45 + (u32)rec_page, t, sizeof t);
    while (*nm == ' ') nm++;
    text_fit(102, 60, 2, nm, C_YEL, AL_CENTER, 1, 148);
    float nw = text_w(nm, 2);
    if (nw > 148) nw = 148;
    snprintf(v, sizeof v, "%d / %d", rec_page + 1, n);
    text(102, 86, 1, v, C_DIM, AL_CENTER, 0);
    if (kind == 0) {
        cups_load();
        if (cup_marks[rec_page].tex) sprite_draw(&cup_marks[rec_page], 70, 110, 64, 64);
    } else if (course_picture(rec_page)) {
        float w = course_pic_w * 1.2f, h = course_pic.h * 1.2f;
        if (!pic_frame(102 - w / 2, 106, w, h)) rrect(102 - w / 2 - 3, 106 - 3, w + 6, h + 6, 3, C_EDGE, C_EDGE); /* the cup screen's picture frame */
        sprite_draw_uv(&course_pic, (float)course_pic_w, (float)course_pic.h, 102 - w / 2, 106, w, h);
    }
    if (!rec_arrows(102 - nw / 2 - 11, 102 + nw / 2 + 11, 65)) /* the game's arrows either side of the name, clear of it */
        for (int d = 0; d < 6; d++) {
            float lx = 102 - nw / 2 - 14, rx = 102 + nw / 2 + 13;
            rect(lx + d, 64 - d * 0.8f, 1, d * 1.6f + 1, C_YEL);
            rect(rx - d, 64 - d * 0.8f, 1, d * 1.6f + 1, C_YEL);
        }
    info_box(208, 38, 264, 210);
    if (kind == 0) {
        static const char *const cls[4] = {"50CC", "100CC", "150CC", "MIRROR"};
        static const char *const rk[5] = {"E", "D", "C", "B", "A"};
        int mirror = is_ram_ptr(sb) && (rd8(sb + 34) & 1);
        for (int c = 0; c < (mirror ? 4 : 3); c++) {
            float y = 48 + c * 48;
            tile(214, y, 252, 42, 0);
            if (!rec_label(P_RECCLS + c, 224, y + 11, 1.25f)) text(224, y + 6, 1.5f, cls[c], C_WHT, AL_LEFT, 1); /* the game's class lettering */
            u32 e = is_ram_ptr(sb) ? sb + 0x404 + (u32)(c * 8 + rec_page) * 28 : 0;
            if (!e || !rd8(e)) { /* no result in this class yet: said so, not a time placeholder (the row is a result) */
                text(456, y + 15, 1, "NOT RACED YET", C_DIM, AL_RIGHT, 0);
                continue;
            }
            int tr = rd8(e + 4), rank = rd8(e + 3), pts = rd8(e + 2);
            if (tr <= 2 && trophies[rec_page][tr].tex) sprite_draw(&trophies[rec_page][tr], 298, y + 5, 16, 32); /* (16 x 32 art: drawn 32 wide it was squashed) */
            u32 tm = rd8(e + 5) | rd8(e + 6) << 8 | rd8(e + 7) << 16; /* the cup's total time, time trials' packing */
            snprintf(v, sizeof v, "%u:%02u.%03u", tm & 0x7F, (tm >> 7) & 0x7F, (tm >> 14) % 1000);
            text(456, y + 6, 1.5f, v, C_WHT, AL_RIGHT, 0);
            snprintf(v, sizeof v, "%d PTS", pts);
            text(312, y + 26, 1, v, C_DIM, AL_LEFT, 0);
            if (rank >= 5 && rank <= 7 && rank_stars(420, y + 30, rank - 4, 1)) { /* the game's RANK and stars */
            } else {
                text(392, y + 26, 1, "RANK", C_DIM, AL_LEFT, 0);
                if (rank < 5) text(426, y + 26, 1, rk[rank], C_YEL, AL_LEFT, 0); /* same font and line as RANK */
                else if (rank <= 7)
                    if (!font_stars(436, y + 30, rank - 4, 11)) for (int k = 0; k < rank - 4; k++) star5(436 + k * 11, y + 30, 5, C_YEL);
            }
        }
    } else {
        static const char *const pl[5] = {"1ST", "2ND", "3RD", "4TH", "5TH"};
        for (int r = 0; r < 5; r++) {
            float y = 50 + r * 30;
            if (!rec_label(P_RECPL + r, 226, y + 5.5f, 1)) text(226, y, 1.5f, pl[r], r ? C_WHT : C_YEL, AL_LEFT, 1); /* the game's 1st .. 5th */
            text(456, y, 1.5f, tt_record(0x804 + (u32)(r * 32 + rec_page) * 28, t), C_WHT, AL_RIGHT, 0);
        }
        rect(222, 202, 236, 1, C_EDGE);
        if (!rec_label(P_RECBL, 226, 219.5f, 1.25f)) text(226, 214, 1.5f, "BEST LAP", C_DIM, AL_LEFT, 1);
        text(456, 214, 1.5f, tt_record(0x1984 + (u32)rec_page * 28, t), C_WHT, AL_RIGHT, 0);
    }
    footer(pr_back, 1);
    arrows_hint("CHANGE");
}

/* The emblem editor (scene 3): the game's paints by touch only, and only on a new touch (a held,
 * moving pen paints nothing there). Ours walks a cursor over the 32x32 canvas with the pad and
 * gives the game taps with a virtual stylus (plat_pen, arm7.c: one frame down, one up), where a
 * finger would go on the DS screen: its tools (x 14: pen 1/2/3 px at y 26/48/74, fill at 104; x 38:
 * eraser 1/2/3 at y 26/48/74), its colours (x 240: 1-8, x 214: 9-15, at y 24 + 22 i) and the canvas
 * (cell cx, cy at 66 + 4 cx, 18 + 4 cy). The game paints its own canvas (*0x021CA3FC + 0x87C: 32x32,
 * 4 bpp, 16 bytes a row, the left pixel in the low nibble; 1-15 fixed colours, 0 empty), which is
 * what is drawn here, and its SAVE & QUIT keeps it (all host runs: the disc with a P painted by
 * taps, saved, read back the same after a reload). × paints (held: as the cursor moves), □ erases,
 * △ fills, L/R change the colour; START offers the game's own START menu, answered by a tap. */
static const u32 emb_rgb[16] = {0, RGB(0, 0, 0), RGB(255, 255, 255), RGB(132, 132, 132), RGB(115, 74, 33),
                                RGB(255, 0, 0), RGB(247, 148, 24), RGB(255, 206, 156), RGB(255, 255, 0),
                                RGB(0, 255, 0), RGB(0, 90, 33), RGB(0, 255, 255), RGB(0, 0, 255),
                                RGB(140, 33, 255), RGB(206, 0, 148), RGB(255, 90, 255)};
static int emb_x = 16, emb_y = 16, emb_col = 1, emb_card, emb_card_row, emb_seq_at = -1, emb_seq_kind;
static int emb_tool, emb_gcol; /* what the game's editor has selected, as our taps left it (0: not known) */
static u32 emb_canvas(void) {
    u32 o = rd32(0x021CA3FC);
    return is_ram_ptr(o) && is_ram_ptr(o + 0x87C + 511) ? o + 0x87C : 0;
}
static int emb_get(u32 c, int x, int y) {
    u8 b = (u8)rd8(c + (u32)(y * 16 + x / 2));
    return x & 1 ? b >> 4 : b & 15;
}
/* the virtual stylus: taps queued here, given to the game one frame down, one frame up */
static struct { short x, y; } tq[64];
static int tq_h, tq_t, tq_down;
static void emb_tap(int x, int y) {
    if (((tq_h + 1) & 63) == tq_t) return;
    tq[tq_h].x = (short)x, tq[tq_h].y = (short)y;
    tq_h = (tq_h + 1) & 63;
}
int plat_pen(int *x, int *y) {
    if (ui_scene() != 3 || !emb_canvas()) { /* nowhere else: the pen stays up */
        tq_h = tq_t = tq_down = 0;
        emb_tool = emb_gcol = 0;
        return 0;
    }
    if (tq_down) {
        tq_down = 0;
        tq_t = (tq_t + 1) & 63;
        return 0;
    }
    if (tq_t == tq_h) return 0;
    *x = tq[tq_t].x, *y = tq[tq_t].y;
    tq_down = 1;
    return 1;
}
enum { T_PEN = 1, T_ERASE, T_FILL };
static void emb_use(int tool, int col) {
    if (col && emb_gcol != col) { /* a colour first: picking one may change the tool, so the tool follows */
        emb_tap(col <= 8 ? 240 : 214, 24 + 22 * ((col - 1) % 8));
        emb_gcol = col, emb_tool = 0;
    }
    if (emb_tool != tool) {
        emb_tap(tool == T_ERASE ? 38 : 14, tool == T_FILL ? 104 : 26);
        emb_tool = tool;
    }
    emb_tap(66 + 4 * emb_x, 18 + 4 * emb_y);
}
static u32 paint_keys(u32 k, u32 edge) {
    u32 c = emb_canvas();
    if (!c) return 0xFFFFFFFFu;
    /* the game's START menu answered for the player: START, then a tap on its row (CONTINUE,
     * SAVE & QUIT, QUIT WITHOUT SAVING at y 64, 96, 128) */
    if (emb_seq_at >= 0) {
        int t = (int)g_frame - emb_seq_at;
        if (t < 4) return 8; /* START */
        if (t == 50) emb_tap(128, 64 + 32 * emb_seq_kind);
        if (t > 90) emb_seq_at = -1;
        return 0;
    }
    if (emb_card) {
        if (edge & 0x40) emb_card_row = (emb_card_row + 2) % 3;
        if (edge & 0x80) emb_card_row = (emb_card_row + 1) % 3;
        if (edge & 2) emb_card = 0;
        if (edge & 1) {
            emb_card = 0;
            if (emb_card_row > 0) emb_seq_at = (int)g_frame, emb_seq_kind = emb_card_row; /* 1 save & quit, 2 quit */
        }
        return 0;
    }
    static int held;
    u32 dir = k & 0xF0;
    held = dir ? held + 1 : 0;
    int moved = 0;
    if ((edge & 0xF0) || (held > 16 && held % 3 == 0)) {
        int ox = emb_x, oy = emb_y;
        if (dir & 0x10) emb_x = emb_x < 31 ? emb_x + 1 : 31;
        if (dir & 0x20) emb_x = emb_x > 0 ? emb_x - 1 : 0;
        if (dir & 0x40) emb_y = emb_y > 0 ? emb_y - 1 : 0;
        if (dir & 0x80) emb_y = emb_y < 31 ? emb_y + 1 : 31;
        moved = emb_x != ox || emb_y != oy;
    }
    if ((edge & 1) || ((k & 1) && moved)) emb_use(T_PEN, emb_col);          /* held: paints as it moves */
    if ((edge & 0x800) || ((k & 0x800) && moved)) emb_use(T_ERASE, 0);      /* □ (Y): erase */
    if (edge & 0x400) emb_use(T_FILL, emb_col);                             /* △ (X): fill */
    if (edge & 0x100) emb_col = emb_col % 15 + 1;       /* R: next colour */
    if (edge & 0x200) emb_col = (emb_col + 13) % 15 + 1; /* L: the one before */
    if (edge & 8) emb_card = 1, emb_card_row = 1;
    return 0; /* the game's editor sees no keys: our taps only */
}
static void screen_emblem_editor(void) {
    u32 c = emb_canvas();
    header("EMBLEM", "PAINT");
    stage();
    /* the emblem as it goes on the kart: 2x, and the colours */
    text(102, 50, 1, "YOUR EMBLEM", C_DIM, AL_CENTER, 0);
    info_box(66, 62, 72, 72);
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 32; x++) {
            int v = emb_get(c, x, y);
            if (v) rect(70 + x * 2, 66 + y * 2, 2, 2, emb_rgb[v] | 0xFF000000u);
        }
    for (int i = 1; i < 16; i++) { /* the colours: L/R walk them */
        float x = 24 + ((i - 1) % 5) * 32, y = 150 + ((i - 1) / 5) * 26;
        if (i == emb_col) rect(x - 2, y - 2, 28, 20, C_WHT); /* the chosen colour: a white rim, as the game's cursor frames */
        rect(x, y, 24, 16, emb_rgb[i] | 0xFF000000u);
    }
    /* the canvas: 6 px a pixel, the empty ones a soft checker */
    const float X0 = 216, Y0 = 40, P = 6.25f;
    info_box(X0 - 4, Y0 - 4, 32 * P + 8, 32 * P + 8); /* the canvas in the game's window */
    for (int y = 0; y < 32; y++)
        for (int x = 0; x < 32; x++) {
            int v = emb_get(c, x, y);
            u32 col = v ? emb_rgb[v] | 0xFF000000u : ((x ^ y) & 1 ? RGB(0xC8, 0xD0, 0xE8) : RGB(0xB0, 0xB8, 0xD8));
            rect(X0 + x * P, Y0 + y * P, P, P, col);
        }
    float cx = X0 + emb_x * P, cy = Y0 + emb_y * P;
    frame_rect(cx - 1, cy - 1, P + 2, P + 2, 1, C_WHT);
    frame_rect(cx - 2, cy - 2, P + 4, P + 4, 1, C_DEEP);
    if (emb_card) {
        static const char *const row[3] = {"CONTINUE", "SAVE & QUIT", "QUIT WITHOUT SAVING"};
        rect(0, 34, 480, 218, 0xA0201008); /* the editor dimmed behind the card (its corners showed the canvas) */
        info_box(120, 80, 240, 120);
        for (int i = 0; i < 3; i++) {
            tile(136, 92 + i * 34, 208, 28, i == emb_card_row);
            text(240, 101 + i * 34, 1.5f, row[i], i == emb_card_row ? C_YEL : C_WHT, AL_CENTER, 1);
        }
        static const Prompt pq[] = {{B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
        footer(pq, 2);
        return;
    }
    static const Prompt pp[] = {{B_CROSS, "PAINT"}, {B_SQUARE, "ERASE"}, {B_TRIANGLE, "FILL"}, {B_LR, "COLOUR"}, {B_START, "DONE"}};
    footer(pp, 5);
}

/* screens without a native panel yet: the DS touch screen sits in the panel's place */
static void screen_fallback(int scr, int main_top, void (*draw3d)(const Place *)) {
    static const char *const title[32] = {[0] = "MAIN MENU", [6] = "SELECT KART", [7] = "SELECT CUP", [18] = "MISSIONS"};
    header(scr >= 0 && scr < 32 && title[scr] ? title[scr] : "PORTABLEKART", scr == 18 ? "SELECT LEVEL" : 0);
    stage();
    if (scr == 18) { /* the level grid is the game's own screen on the right; the box says what a level is */
        text(102, 100, 2, "MISSION RUN", C_YEL, AL_CENTER, 1);
        text(102, 132, 1, "EACH LEVEL HAS EIGHT", C_WHT, AL_CENTER, 0);
        text(102, 146, 1, "MISSIONS AND A BOSS.", C_WHT, AL_CENTER, 0);
    } else if (main_top) scene_box(draw3d);
    const Place pb = DS_BOX; /* the DS screen at one scale: it filled 264 x 194, 3% wider than tall */
    /* the mission level grid: its touch back arrow (the DS screen's bottom rows) stays outside the
     * panel; ○ goes back (audit MS2) */
    sceGuScissor(208, 46, 264, scr == 18 ? 156 : 194);
    bg_ge_draw(main_top ? 1 : 0, &pb, main_top ? 0 : draw3d);
    sceGuScissor(0, 0, 480, 272);
    footer(pr_select_back, 2);
}

int ui_radar_mode(void);

/* The race HUD's fixed rectangles (PSP pixels, x0 y0 x1 y1). Every element is placed from this table
 * and none may overlap any other in any place, map mode or preset: hud_layout_check() verifies it
 * once and logs any pair that does (the guard against nudging one element into another). */
enum { HR_ITEM, HR_LAP, HR_TIME, HR_PLACES, HR_MAP, HR_RADAR, HR_PLACE_BIG, HR_SPEED, HR_WARN, HR_WARN_BLUE, HR_N };
static const short hud_rect[HR_N][4] = {
    [HR_ITEM] = {8, 8, 58, 58},         /* the game's item slot */
    [HR_LAP] = {360, 4, 472, 34},       /* the game's lap counter */
    [HR_TIME] = {380, 36, 472, 53},     /* race time (the game's title font) */
    [HR_PLACES] = {412, 56, 478, 172},  /* five chips of 20, gaps 2, a gap of 6 after the leader; rivals' items left of them */
    [HR_MAP] = {346, 178, 472, 264},    /* whole track */
    [HR_RADAR] = {374, 174, 470, 270},  /* radar disc (r 48 at 422,222) */
    [HR_PLACE_BIG] = {8, 214, 110, 266}, /* the game's place number */
    [HR_SPEED] = {8, 192, 110, 211},     /* the speedometer (off unless chosen) */
    [HR_WARN] = {214, 222, 266, 262},    /* an incoming red shell (bottom centre: from behind) */
    [HR_WARN_BLUE] = {214, 6, 266, 46}   /* a blue shell while leading (top centre) */
};
static void hud_layout_check(void) {
    static int done;
    if (done) return;
    done = 1;
    for (int a = 0; a < HR_N; a++)
        for (int b = a + 1; b < HR_N; b++) {
            if ((a == HR_MAP && b == HR_RADAR) || (a == HR_RADAR && b == HR_MAP)) continue; /* never both */
            const short *p = hud_rect[a], *q = hud_rect[b];
            if (p[0] < q[2] && q[0] < p[2] && p[1] < q[3] && q[1] < p[3])
                plat_log("HUD layout: rectangles %d and %d overlap\n", a, b);
        }
}

/* --- race HUD from the game's state (09) ---------------------------------------------------------
 * The parts of the DS bottom screen that move to the main screen, read from the game's structures
 * instead of the sub engine's sprites (so the game's ranking list and map marker code can stop):
 *   results object (pointer at 0x021755FC): race time at +8 (u16 ms, u8 min, u8 s); per racer
 *     i a 0x8C-byte record, its place in the low 4 bits of the u16 at +0x50 + i * 0x8C;
 *   karts (pointer at 0x0217ACF8, 0x5A8 bytes each): position (fx32 x, y, z) at +0x80;
 *   race setup (0x021759A0): character of racer i at +0x68 + i * 48;
 *   map state (pointer at 0x0217B3A0): world to map pixels, x' = (x - [+0x4C]) * [+0x5C, s64] >> 35,
 *     z' = (z - [+0x50]) * [+0x64, s64] >> 35 (as the game's 0x020B5FE4). */
#define RESULTS 0x021755FCu
#define KARTS 0x0217ACF8u
#define MAP_STATE 0x0217B3A0u

static int racer_char(u32 cfg, int i) {
    int c = (int)rd32(cfg + 0x68 + (u32)i * 48);
    return c >= 0 && c <= 12 ? c : -1;
}

/* each racer's character as the last race had it: the cup's result (scene 10) runs after the award
 * ceremony has rearranged the race setup's table for its podium */
static signed char race_char_seen[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
static int raced_char(u32 cfg, int i) { return i >= 0 && i < 8 && race_char_seen[i] >= 0 ? race_char_seen[i] : racer_char(cfg, i); }

static void map_world(u32 mp, s32 wx, s32 wz, float *x, float *z) {
    s64 sx = (s64)((u64)rd32(mp + 0x60) << 32 | rd32(mp + 0x5C)), sz = (s64)((u64)rd32(mp + 0x68) << 32 | rd32(mp + 0x64));
    *x = (float)(((s64)(wx - (s32)rd32(mp + 0x4C)) * sx) >> 32) / 8.0f;
    *z = (float)(((s64)(wz - (s32)rd32(mp + 0x50)) * sz) >> 32) / 8.0f;
}

/* The course's bounds in map pixels from its CPU route points (EPOI of the course file; the course
 * data at *0x02175600: +0x64 the points, 24 bytes each, position first, +0x68 their count);
 * without a route (battle arenas) the map layers' own bounds are used. */
static int course_bounds(u32 mp, float b[4]) {
    u32 c = rd32(0x02175600);
    if (!is_ram_ptr(c)) return 0;
    u32 pts = rd32(c + 0x64), n = rd32(c + 0x68), stride = 24;
    if (!is_ram_ptr(pts) || n == 0 || n > 512) return 0;
    b[0] = b[1] = 1e9f, b[2] = b[3] = -1e9f;
    for (u32 i = 0; i < n; i++) {
        float x, z;
        map_world(mp, (s32)rd32(pts + i * stride), (s32)rd32(pts + i * stride + 8), &x, &z);
        if (x < b[0]) b[0] = x;
        if (z < b[1]) b[1] = z;
        if (x > b[2]) b[2] = x;
        if (z > b[3]) b[3] = z;
    }
    float mx = (b[2] - b[0]) * 0.08f + 6, mz = (b[3] - b[1]) * 0.08f + 6;
    b[0] -= mx, b[1] -= mz, b[2] += mx, b[3] += mz;
    return 1;
}

static void map_pos_w(u32 mp, s32 wx, s32 wz, float *x, float *z);
static void map_pos(u32 mp, u32 kart, float *x, float *z) { map_pos_w(mp, (s32)rd32(kart + 0x80), (s32)rd32(kart + 0x88), x, z); }
/* a course position (20.12) on the map, as the game's 0x020B5FE4 */
static void map_pos_w(u32 mp, s32 wx, s32 wz, float *x, float *z) {
    s64 sx = (s64)((u64)rd32(mp + 0x60) << 32 | rd32(mp + 0x5C)), sz = (s64)((u64)rd32(mp + 0x68) << 32 | rd32(mp + 0x64));
    *x = (float)(((s64)(wx - (s32)rd32(mp + 0x4C)) * sx) >> 32) / 8.0f;
    *z = (float)(((s64)(wz - (s32)rd32(mp + 0x50)) * sz) >> 32) / 8.0f;
}

/* the items on the course as the DS map draws them (Scene/Race.carc race_s.NCER over Race_us.carc
 * race_s_o.NCGR, palette race_s_o.NCLR): cells 76 green shell, 77 red shell, 75 banana, 84 fake item
 * box, 85 bob-omb, 86 blue shell. Their item manager pools (host: the pool whose objects come into
 * use as a racer uses each item): 0 green, 1 red, 2 banana, 7 fake box, 9 bob-omb, 5 blue; pools 3
 * and 4 never take an item a racer uses */
static const signed char map_item_pool[6] = {0, 1, 2, 7, 9, 5};
static Sprite map_items[6];
static void map_items_load(void) {
    static int done;
    if (done) return;
    done = 1;
    Narc a, b;
    if (!narc_open(&a, "data/Scene/Race.carc")) return;
    if (!narc_open(&b, "data/Scene/Race_us.carc")) { free(a.data); return; }
    u32 n1, n2, n3;
    const u8 *ncer = narc_file(&a, "race_s.NCER", &n1), *ncgr = narc_file(&b, "race_s_o.NCGR", &n2), *nclr = narc_file(&a, "race_s_o.NCLR", &n3);
    static const short cell[6] = {76, 77, 75, 84, 85, 86};
    for (int i = 0; ncer && ncgr && nclr && i < 6; i++) sprite_from_data(&map_items[i], ncer, n1, ncgr, n2, nclr, n3, cell[i]);
    free(a.data), free(b.data);
}
/* A network race has people only: as many racers as consoles, in the same order on each, so the player is not
 * racer 0 on a console that joined (race setup +0x62). The slots past them hold place values and stale karts,
 * which showed as six CPU racers that were nowhere (24.12.2026). Kept while the race's scene is up: the results
 * come after the exchange has ended. */
static int net_n;
static int net_race(void) {
    int sc = ui_scene(), w = sc == 2 ? wm_racers() : 0;
    if (sc != 2 && sc != 10) net_n = 0; /* (10: a set's or cup's result) */
    else if (w > net_n) net_n = w;
    return net_n;
}
static int race_place(u32 res, int i) {
    int p = wfc_place(i);
    return p ? p : rd16(res + 0x50 + (u32)i * 0x8C) & 15;
}
static int my_racer(void) {
    u32 c = rd32(0x021759A0u);
    int m = net_race() && is_ram_ptr(c) ? (s8)rd8(c + 0x62) : 0;
    return m >= 0 && m < 8 ? m : 0;
}
/* the people only, in an order of all eight; how many */
static int only_people(int *order, int n) {
    int k = 0;
    if (!net_race()) return n;
    for (int i = 0; i < n; i++)
        if (order[i] < net_n) order[k++] = order[i];
    return k;
}
/* how many racers there are to show, from what the place values say */
static int racers_shown(int n) { return last_mode == 1 || last_mode == 4 ? 1 : net_race() && n > net_n ? net_n : n; }

static u32 item_pool(int kind, u32 *n);
/* the i-th live item object of every pool: its kind and course position (x, z); 0 past the last */
/* the items on the map, gathered once a frame (each lookup walked the pools from the start: 64
 * lookups a frame, twice with the radar) */
static int map_item(int idx, int *kind, float *x, float *z) {
    static u32 at = ~0u;
    static int n, kd[64];
    static float ix[64], iz[64];
    if (at != g_frame) {
        at = g_frame;
        n = 0; /* one pass, in the order the lookups found them */
        for (int k = 0; k < 6 && n < 64; k++) {
            u32 cnt, p = item_pool(map_item_pool[k], &cnt);
            for (u32 i = 0; p && i < cnt && n < 64; i++) {
                u32 o = rd32(p + i * 4);
                /* on the course or attached to a kart, as the DS map draws them (host: its OBJs while the
                 * viewed kart trails and drops each item): the state (+0x34) is set once it is out (1-3;
                 * +0x14 bit 0, the moving flag, stays clear on a lying banana or fake box); while trailing
                 * or circling a kart the state is 0 and +0x114's low half 5 (0 unused, 0 or 6 after) */
                u32 st = rd32(o + 0x34); /* 5: done with (seen in PPSSPP after shells broke on walls, +0x114 0x60006) */
                if (!is_ram_ptr(o) || !((st >= 1 && st <= 3) || (rd32(o + 0x114) & 0xFFFF) == 5)) continue;
                kd[n] = k, ix[n] = (float)(s32)rd32(o + 0x50) / 4096, iz[n] = (float)(s32)rd32(o + 0x58) / 4096;
                n++;
            }
        }
    }
    if (idx < 0 || idx >= n) return 0;
    *kind = kd[idx], *x = ix[idx], *z = iz[idx];
    return 1;
}
static void map_item_icon(int kind, float cx, float cy, float size) {
    map_items_load();
    if (kind < 0 || kind > 5 || !map_items[kind].tex) return;
    float w = size * map_items[kind].cw / 8.0f, h = size * map_items[kind].h / 8.0f; /* the map icons are 8 x 8 */
    sprite_draw(&map_items[kind], cx - w / 2, cy - h / 2, w, h);
}

/* a racer's head centred at (cx, cy), about `size` px high */
static void map_head(float cx, float cy, float size, int ch) {
    heads_load();
    if (ch < 0 || ch > 12 || !head_of(ch)->tex) { disc(cx, cy, size * 0.3f, C_WHT); return; }
    float s = size * 32.0f / 24.0f; /* the cell is 32, the head in it ~24 */
    /* shrunk once to its size and drawn on whole pixels (sampled anew each frame it shimmered as it moved) */
    const Sprite *hd = head_of(ch);
    if (draw_shrunk(hd->tex, hd->cw ? hd->cw : hd->w, hd->h, hd->w, cx, cy, (int)(s + 0.5f))) return;
    sprite_draw(hd, cx - s / 2, cy - s / 2, s, s);
}

static void small_face(float cx, float cy, float r, int ch, int me) {
    faces_load();
    if (ch >= 0 && (*face_of(ch)).tex && r >= 6) {
        if (me) disc(cx, cy, r + 2.5f, C_YEL);
        if (!draw_shrunk((*face_of(ch)).tex, (*face_of(ch)).cw ? (*face_of(ch)).cw : (*face_of(ch)).w, (*face_of(ch)).h, (*face_of(ch)).w, cx, cy, (int)(r * 2.6f + 0.5f)))
            sprite_draw(&(*face_of(ch)), cx - r * 1.3f, cy - r * 1.3f, r * 2.6f, r * 2.6f);
        return;
    }
    disc(cx, cy, r + (me ? 2 : 1), me ? C_YEL : C_DEEP);
    if (ch >= 0) disc(cx, cy, r, char_col[ch]);
    if (ch >= 0 && r >= 6) {
        int light = ch == 2 || ch == 4 || ch == 5 || ch == 6 || ch == 8 || ch == 9;
        char t[2] = {char_tag[ch][0], 0};
        text_raw(cx - 2, cy - 3, 1, t, light ? C_DEEP : C_WHT);
    }
}

/* The whole track (the default map, research H1): north up and static, fitted to a box in the
 * bottom-right corner, drawn as the course's CPU route (the course data's points, in race order) in
 * a light 3 px line on a dark backing; every racer a dot, the player a bigger yellow-ringed face on
 * top. The route is the game's own data, so every course draws without per-course art. */
static int map_plate;
static void track_map_at(u32 karts, u32 cfg, const int *place, int n, int me, float bx, float by, float bw, float bh) {
    u32 c = rd32(0x02175600);
    u32 pts = is_ram_ptr(c) ? rd32(c + 0x64) : 0, np = is_ram_ptr(c) ? rd32(c + 0x68) : 0;
    { /* a Mirror race: the course is the DS's mirror image, and so is its map (py-desmume: the bottom
       * screen's map flipped east-west); north stays up, the tall course still turns a quarter */
        u32 rc = rd32(RACE_CFG);
        map_mx = is_ram_ptr(rc) && (s8)rd8(rc + 0x23F) ? -1.0f : 1.0f;
    }
    if (map_plate) { /* only where it sits on a panel (the pause); in the race the line carries its own contrast */
        if (!map_frame(bx, by, bw, bh)) { /* the game's frame (look layer); the plain plate without the art */
            rrect(bx, by, bw, bh, 6, 0xB0301008, 0xB0301008);
            frame_rect(bx, by, bw, bh, 1, 0x80F0E0D0);
        }
    }
    if (!is_ram_ptr(pts) || np < 3 || np > 512) return;
    /* The map's frame and its segments depend only on the course data and the box: worked out once
     * per course and box, not every frame (the same numbers: the HUD is drawn as before) */
    static struct {
        u32 c, pts, np, sig;
        float bx, by, bw, bh;
        int rot, ns;
        float k, ox, oz;
    } tm;
    static u16 sa[640], sb[640];
    const u32 sig = rd32(pts) ^ rd32(pts + 8) * 3u ^ rd32(pts + (np - 1) * 24) * 5u ^ rd32(pts + (np - 1) * 24 + 8) * 7u ^
                    rd32(pts + (np / 2) * 24) * 11u ^ rd32(c + 0x6C) * 13u ^ rd32(c + 0x70) * 17u;
    int rot, ns;
    float k, ox, oz;
    if (tm.c == c && tm.pts == pts && tm.np == np && tm.sig == sig && tm.bx == bx && tm.by == by && tm.bw == bw && tm.bh == bh) {
        rot = tm.rot, ns = tm.ns, k = tm.k, ox = tm.ox, oz = tm.oz;
    } else {
        float x0 = 1e30f, z0 = 1e30f, x1 = -1e30f, z1 = -1e30f;
        for (u32 i = 0; i < np; i++) {
            float x = map_mx * (float)(s32)rd32(pts + i * 24) / 4096, z = (float)(s32)rd32(pts + i * 24 + 8) / 4096;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (z < z0) z0 = z;
            if (z > z1) z1 = z;
        }
        /* a course much taller than wide (Waluigi Pinball) turns a quarter so it fills the wide box
         * (audit M2): x on screen from the course's z, y from its -x */
        rot = (z1 - z0) > 1.4f * (x1 - x0) && bw > bh; /* not in the pause's tall box: size before sameness (audit P2) */
        if (rot) {
            float t0 = x0, t1 = x1;
            x0 = z0, x1 = z1, z0 = -t1, z1 = -t0;
        }
        k = (bw - 16) / (x1 - x0 + 1);
        if ((bh - 16) / (z1 - z0 + 1) < k) k = (bh - 16) / (z1 - z0 + 1);
        ox = bx + bw / 2 - (x0 + x1) / 2 * k, oz = by + bh / 2 - (z0 + z1) / 2 * k;
        /* the route points are the CPU's path in race order with branches and shortcuts among them: a
         * jump between two far-apart points is not road (audit M1), so a segment much longer than the
         * typical one is left out */
        float seg_sum = 0;
        for (u32 i = 0; i < np; i++) {
            u32 b2 = (i + 1) % np;
            float dx = (float)((s32)rd32(pts + b2 * 24) - (s32)rd32(pts + i * 24)) / 4096;
            float dz = (float)((s32)rd32(pts + b2 * 24 + 8) - (s32)rd32(pts + i * 24 + 8)) / 4096;
            seg_sum += sqrtf(dx * dx + dz * dz);
        }
        float seg_max = 5 * seg_sum / (float)np;
        /* The segments: from the CPU paths (course data +0x6C, count +0x70; 12 bytes each: u16 first
         * point, u16 points, s8 next[3], s8 prev[3]): within a path point to point, and from a path's
         * last point to the first of each path it leads to, so branches join where they really do and
         * no line jumps between unrelated points (audit M1). Without valid paths: consecutive points,
         * the long jumps left out. */
        ns = 0;
        u32 epat = rd32(c + 0x6C), npath = rd32(c + 0x70), total = 0;
        int paths_ok = is_ram_ptr(epat) && npath >= 1 && npath <= 32;
        for (u32 q = 0; paths_ok && q < npath; q++) total += rd16(epat + q * 12 + 2);
        paths_ok = paths_ok && total == np;
        if (paths_ok) {
            for (u32 q = 0; q < npath && ns < 640; q++) {
                u32 st = rd16(epat + q * 12), len = rd16(epat + q * 12 + 2);
                for (u32 k = st; k + 1 < st + len && ns < 640; k++) sa[ns] = (u16)k, sb[ns++] = (u16)(k + 1);
                for (u32 t = 0; t < 3 && len && ns < 640; t++) {
                    s32 nx = (s8)rd8(epat + q * 12 + 4 + t);
                    if (nx >= 0 && (u32)nx < npath) sa[ns] = (u16)(st + len - 1), sb[ns++] = (u16)rd16(epat + (u32)nx * 12);
                }
            }
        } else {
            for (u32 i = 0; i < np && ns < 640; i++) {
                u32 b2 = (i + 1) % np;
                float dx = (float)((s32)rd32(pts + b2 * 24) - (s32)rd32(pts + i * 24)) / 4096;
                float dz = (float)((s32)rd32(pts + b2 * 24 + 8) - (s32)rd32(pts + i * 24 + 8)) / 4096;
                if (sqrtf(dx * dx + dz * dz) > (b2 == 0 ? 3 * seg_max : seg_max)) continue;
                sa[ns] = (u16)i, sb[ns++] = (u16)b2;
            }
        }
        tm.c = c, tm.pts = pts, tm.np = np, tm.sig = sig, tm.bx = bx, tm.by = by, tm.bw = bw, tm.bh = bh;
        tm.rot = rot, tm.ns = ns, tm.k = k, tm.ox = ox, tm.oz = oz;
    }
#define MAP_X(px, pz) (ox + (rot ? (pz) : (px)) * k)
#define MAP_Z(px, pz) (oz + (rot ? -(px) : (pz)) * k)
    /* the route: smoothed, cased and anti-aliased, drawn 1:1 (ui_look.c map_art); without it, as quads */
    int map_drawn = map_art(map_plate, pts, np, sa, sb, ns, ox, oz, k, rot, bx, by, bw, bh);
    for (int pass = 0; !map_drawn && pass < 2; pass++) {
        float hw = pass ? 1.4f : 2.9f; /* a light line inside a dark halo: reads on snow and in the dark */
        u32 col = pass ? RGB(0xF4, 0xF8, 0xFF) : 0xFF200A04;
        for (int si = 0; si < ns; si++) { /* each segment a quad */
            u32 i = sa[si], b2 = sb[si];
            if (i >= np || b2 >= np) continue;
            float pax = map_mx * (float)(s32)rd32(pts + i * 24) / 4096, paz = (float)(s32)rd32(pts + i * 24 + 8) / 4096;
            float pbx = map_mx * (float)(s32)rd32(pts + b2 * 24) / 4096, pbz = (float)(s32)rd32(pts + b2 * 24 + 8) / 4096;
            float ax = MAP_X(pax, paz), az = MAP_Z(pax, paz), cx = MAP_X(pbx, pbz), cz = MAP_Z(pbx, pbz);
            float dx = cx - ax, dz = cz - az, l = sqrtf(dx * dx + dz * dz);
            float nx = l > 0 ? -dz / l * hw : 0, nz = l > 0 ? dx / l * hw : 0;
            CV *v = sceGuGetMemory(4 * sizeof(CV));
            v[0] = (CV){col, ax + nx, az + nz, 0};
            v[1] = (CV){col, ax - nx, az - nz, 0};
            v[2] = (CV){col, cx + nx, cz + nz, 0};
            v[3] = (CV){col, cx - nx, cz - nz, 0};
            colored(GU_TRIANGLE_STRIP, v, 4);
        }
        for (u32 i = 0; i < np; i++) { /* round the corners */
            float pax = map_mx * (float)(s32)rd32(pts + i * 24) / 4096, paz = (float)(s32)rd32(pts + i * 24 + 8) / 4096;
            disc(MAP_X(pax, paz), MAP_Z(pax, paz), hw, col);
        }
    }
    { /* the items on the course, under the heads, as the DS map shows them */
        int kind;
        float ix, iz;
        for (int q = 0; q < 64 && map_item(q, &kind, &ix, &iz); q++) {
            float x = MAP_X(map_mx * ix, iz), z = MAP_Z(map_mx * ix, iz);
            if (x >= bx && x <= bx + bw && z >= by && z <= by + bh) map_item_icon(kind, x, z, 8);
        }
    }
    for (int j = n - 1; j >= 0; j--) { /* the player last, on top */
        int i = j == 0 ? me : (j == me ? 0 : j);
        if (i >= n || place[i] < 1) continue;
        u32 kt = karts + (u32)i * 0x5A8;
        float kx = map_mx * (float)(s32)rd32(kt + 0x80) / 4096, kz = (float)(s32)rd32(kt + 0x88) / 4096;
        float x = MAP_X(kx, kz), z = MAP_Z(kx, kz);
        if (x < bx || x > bx + bw || z < by || z > by + bh) continue; /* off the map (a racer not on the course) */
        /* every racer as their head, as on the DS map; the player's a little larger, last, on top */
        if (i == me) disc(x, z, 8, C_DEEP), disc(x, z, 7, C_YEL); /* the player's head on a yellow disc: found at a glance */
        map_head(x, z, i == me ? 10 : 8, racer_char(cfg, i));
    }
#undef MAP_X
#undef MAP_Z
}

static void track_map(u32 karts, u32 cfg, const int *place, int n, int me) { track_map_at(karts, cfg, place, n, me, hud_rect[HR_MAP][0], hud_rect[HR_MAP][1], hud_rect[HR_MAP][2] - hud_rect[HR_MAP][0], hud_rect[HR_MAP][3] - hud_rect[HR_MAP][1]); }

/* SELECT in the race: radar around the player, the whole track (places column hidden), off
 * (docs/design/SPEC.md 4) */
static int radar_mode = -1;
static void cfg_boot(void);
static int cfg_map_mode(void);
static int cfg_hud(void);
static int cfg_speedo(void);
static int cfg_boost(void);
static void boost_meter(float x, float y, int stage);
static int cfg_shell_warn(void);
int ui_radar_mode(void) {
    if (radar_mode < 0) { /* mkds_radar (0, 1, 2): the mode a run starts in */
        char path[300], t[8] = {0};
        snprintf(path, sizeof path, "%s/mkds_radar", plat_game_dir());
        SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        cfg_boot();
        radar_mode = cfg_map_mode(); /* the player's map (the whole track unless changed) */
        if (fd >= 0) {
            sceIoRead(fd, t, 7);
            sceIoClose(fd);
            radar_mode = atoi(t) % 3;
        }
    }
    return radar_mode;
}
void ui_race_input(u32 buttons) {
    static u32 prev;
    /* SELECT: whole track, radar, off; kept as the player's map (saved once the race is over). In
     * battle SELECT inflates the balloon (SPEC 3), so it leaves the map alone there. */
    if ((buttons & ~prev & 0x0001) && ui_scene() == 2 && ui_radar_mode() >= 0 && last_mode != 3 && g_frame - race_menu_at > 2) { /* not over a menu (the pause's SELECT is RETRY in time trials) */
        radar_mode = radar_mode == 1 ? 0 : radar_mode == 0 ? 2 : 1;
        cfg_map_from_mode(radar_mode);
    }
    prev = buttons;
}

/* The item objects on the course: the item manager (*0x0217BC2C) keeps a table of pools at its
 * +0x18, 0x44 bytes per object kind (0 green shell, 1 red shell, 2 banana, 5 blue shell, 7 fake box,
 * 9 bob-omb): +0x14 a list of object pointers, +0x18 how many. An object: +0x14 bit 0 moving, +0x34
 * its state (0 unused, 1-3 in use), +0x50 its position (x, y, z, 20.12). */
static u32 item_pool(int kind, u32 *n) {
    u32 m = rd32(0x0217BC2Cu);
    *n = 0;
    if (!is_ram_ptr(m)) return 0;
    u32 t = rd32(m + 0x18);
    if (!is_ram_ptr(t)) return 0;
    u32 e = t + (u32)kind * 0x44;
    if (rd32(e + 0x10) != (u32)kind) return 0;
    u32 p = rd32(e + 0x14), c = rd32(e + 0x18);
    if (!is_ram_ptr(p) || c > 32) return 0;
    *n = c;
    return p;
}

/* test runs only (switch mkds_give_red): every 300 frames of a race the racer just behind the player
 * gets a red shell in its empty item slot, so a run sees red shells fired at the player (H3) */
/* mkds_win_cup (test runs only: with an input script present; read at boot): before the cup's last
 * race the player's total after race 3 is raised to 120, so the game itself awards the gold and runs
 * its unlock check (audit X3, G4). Run on sandbox save copies only: an unlock is kept in the save. */
static void win_cup_tick(void) {
    if (!sw_win_cup || ui_scene() != 2 || gp_race_index() != 2) return;
    u32 g = rd32(0x0217A9FCu); /* GP_STATE */
    u32 e = g + (u32)(2 * 8 + 0) * 10;
    if (is_ram_ptr(g) && rd16(e) < 120) {
        wr16(e, 120), wr8(e + 2, 1);
        /* mkds_win_cup = 2 or 3: one or two rivals put far ahead, for a silver or a bronze */
        for (int i = 1; i < sw_win_cup && i < 3; i++) wr16(g + (u32)(2 * 8 + i) * 10, (u16)(220 - i * 10));
        plat_log("win cup: the player's total after race 3 set to 120 (standing %d) at frame %u\n", sw_win_cup, g_frame);
    }
}

volatile int g_test_red; /* test runs (switch mkds_give_red): a debugger write of 1 gives the racer just behind the player a red shell now */
static int give_red_on = -1, give_star_on = -1; /* their switch files, read in the menus (no file reads in a race) */
static void give_switches_read(void) {
    if (give_red_on >= 0 || ui_scene() == 2) return;
    char path[300];
    snprintf(path, sizeof path, "%s/mkds_give_red", plat_game_dir());
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    give_red_on = fd >= 0;
    if (fd >= 0) sceIoClose(fd);
    snprintf(path, sizeof path, "%s/mkds_give_star", plat_game_dir());
    fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    give_star_on = fd >= 0;
    if (fd >= 0) sceIoClose(fd);
}
static void give_red(const int *place, int n) {
    int on = give_red_on > 0, star = give_star_on > 0; /* mkds_give_star: the player gets a star (12) when its slot is empty (a top-3 GP) */
    if (star && g_frame % 120 == 0) {
        u32 m = rd32(0x0217BC2Cu);
        if (is_ram_ptr(m) && rd32(m + 0x4C) == 19) wr32(m + 0x4C, 12), wr32(m + 0x54, 1);
    }
    if (!on) return;
    int now = g_test_red;
    if (!now && (lay_on <= 0 || g_frame % 300)) return; /* on demand, or every 5 s in layout-logged runs */
    g_test_red = 0;
    u32 m = rd32(0x0217BC2Cu);
    if (!is_ram_ptr(m) || place[0] < 1) return;
    for (int i = 1; i < n; i++)
        if (place[i] == place[0] + 1 && rd32(m + 0x4C + (u32)i * 0x210) == 19) {
            wr32(m + 0x4C + (u32)i * 0x210, 1);
            wr32(m + 0x54 + (u32)i * 0x210, 1);
            plat_log("give red: racer %d (place %d) at frame %u\n", i, place[i], g_frame);
        }
}

/* test runs (layout log): every 10 frames, the live shells, to learn their states */
static void item_log(u32 karts) {
    if (lay_on <= 0 || g_frame % 10) return;
    if (last_mode == 1 && g_frame % 300 == 0) { /* time trials: the results rows of the player and the ghost */
        u32 res = rd32(RESULTS);
        for (u32 i = 0; i < 2 && is_ram_ptr(res); i++) {
            plat_log("RESROW %u #%u:", g_frame, i);
            for (u32 o = 0; o < 0x8C; o += 4) plat_log(" %08x", rd32(res + 0x10 + i * 0x8C + o));
            plat_log("\n");
        }
    }
    if (last_mode == 1 && g_frame % 60 == 0) { /* time trials: what the ghost looks like */
        u32 res = rd32(RESULTS);
        for (u32 i = 0; i < 3 && is_ram_ptr(res); i++) {
            u32 kt = karts + i * 0x5A8, e = res + 0x50 + i * 0x8C;
            plat_log("RACER %u #%u place %u pos %d %d lap1 %08x lap2 %08x +54 %08x +58 %08x\n", g_frame, i, rd16(e) & 15,
                     (s32)rd32(kt + 0x80) >> 12, (s32)rd32(kt + 0x88) >> 12, rd32(res + 0x20 + i * 0x8C),
                     rd32(res + 0x24 + i * 0x8C), rd32(e + 4), rd32(e + 8));
        }
    }
    static const int kinds[3] = {0, 1, 5};
    for (int k = 0; k < 3; k++) {
        u32 n, p = item_pool(kinds[k], &n);
        for (u32 j = 0; j < n; j++) {
            u32 o = rd32(p + j * 4);
            if (!is_ram_ptr(o) || !(rd32(o + 0x14) & 1)) continue;
            if (kinds[k] == 1) { /* which kart a red shell points at: a word holding a kart's address */
                u32 kb = rd32(0x0217ACF8u);
                for (u32 w = 0; w < 0x274; w += 4) {
                    u32 v = rd32(o + w);
                    if (v >= kb && v < kb + 8 * 0x5A8 && (v - kb) % 0x5A8 == 0) plat_log("ITEMKART %u #%u +%x -> racer %u\n", g_frame, j, w, (v - kb) / 0x5A8);
                }
            }
            plat_log("ITEM %u kind %d #%u state %u +38 %u +3c %u +48 %u +4c %u pos %d %d %d me %d %d %d\n", g_frame, kinds[k], j,
                     rd32(o + 0x34), rd32(o + 0x38), rd32(o + 0x3C), rd32(o + 0x48), rd32(o + 0x4C), (s32)rd32(o + 0x50) >> 12,
                     (s32)rd32(o + 0x54) >> 12, (s32)rd32(o + 0x58) >> 12, (s32)rd32(karts + 0x80) >> 12,
                     (s32)rd32(karts + 0x84) >> 12, (s32)rd32(karts + 0x88) >> 12);
        }
    }
}

/* Incoming shells (research H3): a red shell in flight, heading at the player, closing in and
 * within 400 units (the game's target is not found: its heading stands in), or a blue shell alive
 * while the player leads; the warning shows the shell's own icon on a steady plate, the red at the
 * bottom centre, the blue at the top centre, for as long as it holds. Distances are squared, in whole units. */
static int incoming_shell(u32 karts, int my_place) {
    static float last_d[2][32];
    static u32 last_frame;
    int warn = 0, fresh = g_frame - last_frame > 3;
    last_frame = g_frame;
    float px = (float)(s32)rd32(karts + 0x80) / 4096, pz = (float)(s32)rd32(karts + 0x88) / 4096;
    static const int kinds[2] = {1, 5};
    for (int k = 0; k < 2; k++) {
        u32 n, p = item_pool(kinds[k], &n);
        for (u32 j = 0; j < n && j < 32; j++) {
            u32 o = rd32(p + j * 4);
            /* out: its state set (1-3). +0x14 bit 0, taken for "moving" before, is not: a fired red
             * shell kept it clear for its first frames, and for its whole run on one chasing another
             * racer (host, MKDS_REDTEST): the warning never fired (audit, red test) */
            u32 st = is_ram_ptr(o) ? rd32(o + 0x34) : 0;
            if (st < 1 || st > 3) {
                last_d[k][j] = 0;
                continue;
            }
            float sx = (float)(s32)rd32(o + 0x50) / 4096, sz = (float)(s32)rd32(o + 0x58) / 4096;
            float dx = sx - px, dz = sz - pz;
            float d = dx * dx + dz * dz;
            /* heading at the player: the shell's last move points within ~25 degrees of the player */
            static float last_x[32], last_z[32];
            float vx = sx - last_x[j], vz = sz - last_z[j], vl = sqrtf(vx * vx + vz * vz), dl = sqrtf(d);
            int aimed = vl > 0.5f && dl > 0 && (-dx * vx - dz * vz) / (vl * dl) > 0.9f;
            if (k == 0) last_x[j] = sx, last_z[j] = sz;
            if (k == 1 && my_place == 1) warn |= 2;
            /* closing in, aimed at the player, under 1000 units (a red does ~10 a frame: up to 1.6 s) */
            if (k == 0 && aimed && d < 1000.0f * 1000.0f && last_d[k][j] > 0 && !fresh && d < last_d[k][j] - 4.0f && d > 30.0f * 30.0f) warn |= 1;
            last_d[k][j] = d;
        }
    }
    if (warn && lay_on > 0 && g_frame % 10 == 0) plat_log("WARN %u %d\n", g_frame, warn);
    return warn; /* 1 red, 2 blue (3 both) */
}

/* --- the places column, recorded once as a GE sub-list and replayed while nothing in it changes ---
 * Drawn every frame it cost ~0.4 ms of the list build on the Go (plates, rims, numbers, faces, items for
 * five rows); the column changes only during an overtake's slide (9 frames), a flash (24 frames) or a
 * new window of places, so most frames replay the last recording. Recorded before the frame's list is
 * started (psp/main.c plat_frame, ui_places_prepare), after the GE finished the previous one, so a buffer
 * is never rewritten while the GE reads it; two buffers all the same. The helpers send every GE state
 * they need, so the replay leaves the GE as the inline drawing did. libgu writes the recording through
 * the uncached view, so no cached variable may share a 64-byte cache line with it: aligned(16), the
 * buffer's first line held places_key/on/buf/len, and each frame's writeback put that line's stale copy
 * over the recording's first 32 bytes (zeros: the first plate's first vertex at (0, 0) and the second's
 * x 0, a black wedge from the top left to the column on the Go every replay of buffer 0; PPSSPP has
 * no data cache). */
static unsigned int __attribute__((aligned(64))) places_list[2][6144];
static int places_len, places_buf, places_on;
static u32 places_key, places_recorded, places_replayed; /* (the log: recordings and replays per window) */
void ui_places_stats(u32 *rec, u32 *rep) { *rec = places_recorded, *rep = places_replayed; places_recorded = places_replayed = 0; }

static void places_column(u32 cfg, const int *place, int n, int me) {
        int by_place[9] = {0};
        for (int i = 0; i < n; i++)
            if (place[i] >= 1 && place[i] <= 8) by_place[place[i]] = i + 1;
        int myp = place[me] >= 1 ? place[me] : 1;
        int first = myp - 2, last = myp + 1;
        if (last > n) first -= last - n, last = n;
        if (first < 2) last += 2 - first, first = 2;
        if (last > n) last = n;
        int rows[5], nr = 0;
        rows[nr++] = 1;
        for (int p = first; p <= last && nr < 5; p++) rows[nr++] = p;
        /* overtakes slide (each racer's chip eases to its row over ~150 ms) and the player's chip
         * flashes when the player's place changes (research H2) */
        static float shown_y[8];
        static int shown_on[8], last_myp;
        static u32 flash_until;
        if (myp != last_myp) {
            if (last_myp) flash_until = g_frame + 24;
            last_myp = myp;
        }
        /* every racer whose place just changed (an overtake, either way): its chip's rim lights white
         * for a third of a second, so who passed whom reads at a glance; no extra quads */
        static int last_place[8];
        static u32 changed_at[8], chips_seen;
        if (g_frame - chips_seen > 2) memset(last_place, 0, sizeof last_place), memset(changed_at, 0, sizeof changed_at); /* a new race (or a retry): no flash for the grid's order */
        chips_seen = g_frame;
        for (int i = 0; i < n && i < 8; i++) {
            if (last_place[i] && place[i] != last_place[i]) changed_at[i] = g_frame;
            last_place[i] = place[i];
        }
        int on_now[8] = {0};
        /* an overtake swaps the chips over ~150 ms (9 frames, whatever the distance); while they move
         * they may cross, the racer who gained a place drawn over the rest; at rest the 4 px layout */
        static float from_y[8], to_y[8];
        static u32 move_at[8], gained_at[8];
        static int prev_pl[8];
        int order[5], nd = 0, up_rows[5], nu = 0;
        float ys[5];
        static u32 col_seen;
        if (g_frame - col_seen > 2) memset(shown_on, 0, sizeof shown_on), memset(prev_pl, 0, sizeof prev_pl); /* a new race: no slides from the last one */
        col_seen = g_frame;
        for (int i = 0; i < n && i < 8; i++) {
            if (prev_pl[i] && place[i] < prev_pl[i]) gained_at[i] = g_frame;
            prev_pl[i] = place[i];
        }
        for (int r = 0; r < nr; r++) {
            int p = rows[r], i = by_place[p] - 1;
            if (i < 0) continue;
            float target = hud_rect[HR_PLACES][1] + 2 + r * 22 + (r > 0 && first > 2 ? 6 : 0); /* below the race time; a gap after the leader when places are skipped */
            if (!shown_on[i]) shown_y[i] = from_y[i] = to_y[i] = target, move_at[i] = 0; /* a racer entering the window starts in its row */
            if (target != to_y[i]) from_y[i] = shown_y[i], to_y[i] = target, move_at[i] = g_frame;
            u32 t = g_frame - move_at[i];
            shown_y[i] = t >= 9 ? target : from_y[i] + (target - from_y[i]) * (float)t / 9.0f;
            on_now[i] = 1;
            ys[r] = shown_y[i];
            if (g_frame - gained_at[i] < 12 && gained_at[i]) up_rows[nu++] = r; /* gained a place: drawn last */
            else order[nd++] = r;
        }
        for (int u = 0; u < nu; u++) order[nd++] = up_rows[u];
        for (int i = 0; i < 8; i++) shown_on[i] = on_now[i];
        /* what the recording depends on: the rows, who is in them and where, the marks */
        u32 key = 2166136261u ^ (u32)nr ^ (u32)first << 8 ^ (u32)n << 16;
        for (int r = 0; r < nr; r++) {
            int p = rows[r], i = by_place[p] - 1;
            int mine = i == me;
            int flash = mine && g_frame < flash_until && ((flash_until - g_frame) / 4) & 1;
            int passed = i >= 0 && changed_at[i] && g_frame - changed_at[i] < 20;
            int ch = i >= 0 ? racer_char(cfg, i) : -1;
            int it = i < 0 || mine || !cfg_rivals() ? -1 : racer_item_icon(i);
            u32 w[6] = {(u32)p, (u32)(i + 1), (u32)(s32)(ys[r] * 8.0f), (u32)(mine | flash << 1 | passed << 2), (u32)(ch + 1), (u32)(it + 1)};
            for (int k = 0; k < 6; k++) key = (key ^ w[k] ^ (u32)r << 24) * 16777619u;
        }
        for (int o = 0; o < nd; o++) key = (key ^ (u32)order[o]) * 16777619u;
        if (key == places_key && places_len) {
            places_replayed++;
            return;
        }
        places_buf ^= 1;
        sceGuStart(GU_CALL, places_list[places_buf]);
        for (int o = 0; o < nd; o++) {
            int r = order[o], p = rows[r], i = by_place[p] - 1;
            float y = ys[r];
            int mine = i == me;
            int flash = mine && g_frame < flash_until && ((flash_until - g_frame) / 4) & 1;
            /* opaque plates (each face on its own ground, light tracks or dark); the player's chip 8 px
             * wider to the left (no rival's item is drawn there) as well as yellow */
            float cx0 = mine ? 426 : 434, cw = mine ? 50 : 42;
            rrect(cx0, y, cw, 20, 5, flash ? C_WHT : mine ? RGB(0xFF, 0xE0, 0x30) : 0xFF401808, flash ? C_WHT : mine ? RGB(0xF0, 0xB0, 0x10) : 0xFF401808);
            int passed = changed_at[i] && g_frame - changed_at[i] < 20;
            frame_rect(cx0, y, cw, 20, passed || mine ? 2 : 1, mine || passed ? C_WHT : RGB(0x90, 0xA8, 0xE0));
            char t[4];
            snprintf(t, sizeof t, "%d", p);
            if (!big_number(445, y + 3, 14, t, C_WHT, C_DEEP, AL_CENTER)) text(445, y + 5, 1.5f, t, mine ? C_DEEP : C_WHT, AL_CENTER, 0); /* bold, as the game's lettering */
            int ch = racer_char(cfg, i);
            faces_load();
            /* the face inside its chip (18 px, 1 px in at top and bottom): rows 22 apart leave 4 px between faces */
            if (ch >= 0 && (*face_of(ch)).tex && !draw_shrunk((*face_of(ch)).tex, (*face_of(ch)).cw ? (*face_of(ch)).cw : (*face_of(ch)).w, (*face_of(ch)).h, (*face_of(ch)).w, 464, y + 10, 18))
                sprite_draw(&(*face_of(ch)), 455, y + 1, 18, 18);
            int it = mine || !cfg_rivals() ? -1 : racer_item_icon(i); /* what a rival holds, left of its chip (audit A15; RIVAL ITEMS, off by default) */
            if (it >= 0) { /* loaded in the menus: no file reads during a race */
                if (item_icons[it].tex) sprite_draw(&item_icons[it], 413, y - 1, 22, 22);
            }
        }
        if (first > 2) /* places skipped between the leader and the window: three dots in the gap */
            for (int d = 0; d < 3; d++) rect(447 + d * 6, 58 + 20 + 2, 2, 2, C_WHT);
        places_len = sceGuFinish();
        places_key = key;
        places_recorded++;
}

/* once a frame before the frame's list is started: the column recorded if it changed (places_on: it is drawn) */
void ui_places_prepare(void) {
    places_on = 0;
    if (ui_scene() != 2) return;
    u32 res = rd32(RESULTS), karts = rd32(KARTS), cfg = rd32(RACE_CFG);
    if (!is_ram_ptr(res) || !is_ram_ptr(karts) || !is_ram_ptr(cfg)) return;
    int place[8], n = 0;
    for (int i = 0; i < 8; i++) {
        place[i] = race_place(res, i);
        if (place[i] >= 1 && place[i] <= 8) n = i + 1;
    }
    n = racers_shown(n);
    if (!(n > 1 && cfg_hud() == 0 && cfg_places() && last_mode != 3)) return;
    places_on = 1;
    places_column(cfg, place, n, my_racer());
}

void ui_race_hud(float rcx, float rcy, float rr) {
    ui_init();
    hud_layout_check();
    boxes_reset();
    u32 res = rd32(RESULTS), karts = rd32(KARTS), cfg = rd32(RACE_CFG), mp = rd32(MAP_STATE);
    if (!is_ram_ptr(res) || !is_ram_ptr(karts) || !is_ram_ptr(cfg)) return;
    item_log(karts);
    sceGuDisable(GU_DEPTH_TEST);
    int place[8], n = 0;
    for (int i = 0; i < 8; i++) {
        place[i] = race_place(res, i);
        if (place[i] >= 1 && place[i] <= 8) n = i + 1;
    }
    /* time trials and missions race alone: the empty CPU slots keep place values, so only the
     * player counts there (audit T1) */
    n = racers_shown(n);
    const int me = my_racer();
    give_red(place, n); /* test runs only (its switch file) */
    win_cup_tick();
    for (int i = 0; i < 8; i++) race_char_seen[i] = (signed char)racer_char(cfg, i);
    /* karts on the radar, the player last and on top */
    float m[4];
    if (ui_radar_mode() == 0 && is_ram_ptr(mp) && radar_map_matrix(m)) {
        float px, pz, k = rr / RADAR_VIEW_R;
        map_pos(mp, karts + (u32)me * 0x5A8, &px, &pz);
        { /* the items on the course, under the heads, as on the DS map */
            int kind;
            float ix, iz;
            for (int q = 0; q < 64 && map_item(q, &kind, &ix, &iz); q++) {
                float x, z;
                map_pos_w(mp, (s32)(ix * 4096), (s32)(iz * 4096), &x, &z);
                float dx = m[0] * (x - px) + m[1] * (z - pz), dy = m[2] * (x - px) + m[3] * (z - pz) + RADAR_AHEAD;
                if (dx * dx + dy * dy > (RADAR_VIEW_R - 6.0f) * (RADAR_VIEW_R - 6.0f)) continue;
                map_item_icon(kind, rcx + dx * k, rcy + dy * k, 7);
            }
        }
        for (int j = n - 1; j >= 0; j--) {
            int i = j == 0 ? me : (j == me ? 0 : j);
            if (i >= n || place[i] < 1) continue;
            float x, z;
            map_pos(mp, karts + (u32)i * 0x5A8, &x, &z);
            float dx = m[0] * (x - px) + m[1] * (z - pz), dy = m[2] * (x - px) + m[3] * (z - pz);
            dy += RADAR_AHEAD; /* the disc's centre is ahead of the player */
            if (dx * dx + dy * dy > (RADAR_VIEW_R - 6.0f) * (RADAR_VIEW_R - 6.0f)) continue;
            if (i == me) disc(rcx + dx * k, rcy + dy * k, 8, C_DEEP), disc(rcx + dx * k, rcy + dy * k, 7, C_YEL); /* the player on a yellow disc */
            map_head(rcx + dx * k, rcy + dy * k, i == me ? 10 : 7, racer_char(cfg, i)); /* heads, as on the DS map (smaller than first tried: the user) */
        }
    }
    /* the whole track, the karts as faces on it */
    float mm[3];
    if (radar_mode == 1) track_map(karts, cfg, place, n, me);
    /* The places at the right edge: one plate per racer, spaced, an
     * opaque plate and rim each so faces never run into each other or the track. Five rows: the
     * leader, then the window around the player (two ahead, one behind), the player marked. */
    if (places_on && places_len) sceGuCallList(places_list[places_buf]); /* the places column (ui_places_prepare) */
    /* Balloon battle (audit B2): every racer's balloons, as the DS bottom screen lists them: most
     * first, the player marked, the racers out greyed. The counts: the battle state at *0x0217B1DC,
     * +0x4C + i * 0x70 (255 once out; found on host runs against the DS screen's numbers). */
    if (n > 1 && last_mode == 3 && cfg_hud() == 0) {
        u32 bs = rd32(0x0217B1DC);
        if (is_ram_ptr(bs)) {
            int order[8], cnt[8];
            for (int i = 0; i < n; i++) {
                int c = rd8(bs + 0x4C + (u32)i * 0x70);
                cnt[i] = c == 255 ? -1 : c > 9 ? 9 : c, order[i] = i;
            }
            for (int a = 1; a < n; a++) /* most balloons first; the racers' order breaks ties */
                for (int b = a; b > 0 && cnt[order[b]] > cnt[order[b - 1]]; b--) {
                    int t = order[b];
                    order[b] = order[b - 1], order[b - 1] = t;
                }
            faces_load();
            for (int r = 0; r < n; r++) {
                int i = order[r], mine = i == me, out = cnt[i] < 0;
                float y = hud_rect[HR_PLACES][1] + 2 + r * 22;
                u32 plate = out ? 0xA0302020 : mine ? RGB(0xFF, 0xE0, 0x30) : 0xE8401808;
                rrect(418, y, 58, 20, 5, plate, plate);
                frame_rect(418, y, 58, 20, 1, mine ? C_WHT : RGB(0x90, 0xA8, 0xE0));
                int ch = racer_char(cfg, i);
                if (ch >= 0 && (*face_of(ch)).tex) sprite_draw(&(*face_of(ch)), 421, y + 1, 18, 18); /* inside the chip, all four sides (B6) */
                if (out) {
                    text(460, y + 6, 1, "OUT", C_DIM, AL_CENTER, 0);
                    continue;
                }
                /* a balloon: a disc, its knot and string */
                u32 bc = mine ? RGB(0xE0, 0x30, 0x20) : RGB(0xF8, 0xD0, 0x20);
                disc(452, y + 8, 5, C_DEEP), disc(452, y + 8, 4, bc);
                rect(451.5f, y + 13, 1, 4, C_DEEP);
                char t[4];
                snprintf(t, sizeof t, "%d", cnt[i]);
                if (!big_number(467, y + 3, 14, t, C_WHT, C_DEEP, AL_CENTER)) text(467, y + 5, 1.5f, t, mine ? C_DEEP : C_WHT, AL_CENTER, 0);
            }
            /* how to blow up a balloon, at the bottom while the player has room for one and one to spare (the
             * battle state's +0x50): into the microphone where there is one, or with SELECT; both only off the
             * gas and the brake. A try on the gas is told so. */
            int my = rd8(bs + 0x4C + (u32)me * 0x70), spare = rd8(bs + 0x50 + (u32)me * 0x70);
            if (my >= 1 && my < 3 && spare > 0 && spare < 10 && !race_over()) {
                int trying = (g_keys & 4) || g_mic_blow, driving = (g_keys & 3) != 0;
                const char *a = trying && driving ? "LET GO OF THE GAS AND THE BRAKE!" : trying ? "KEEP GOING..." :
                                psp_mic_heard() ? "+1 BALLOON: NO GAS, BLOW INTO THE MIC OR HOLD" : "+1 BALLOON: LET GO OF THE GAS AND HOLD";
                float wa = text_w(a, 1), w = 6 + wa + (trying ? 0 : 5 + button_w(B_SELECT)) + 6, x = (float)(int)(240 - w / 2);
                u32 plate = trying && driving ? 0xD02020C0 : 0xC0401808;
                rrect(x, 248, w, 18, 5, plate, plate);
                box_add(x - 4, 244, w + 8, 26); /* the plate sets the line's room */
                text(x + 6, 253, 1, a, trying && !driving ? C_YEL : C_WHT, AL_LEFT, 0);
                if (!trying) button(x + 6 + wa + 5, 257, B_SELECT); /* the pill last: its label is drawn in another font */
            }
        }
    }
    /* an incoming shell: its icon on a plate, the red at the bottom centre, the blue at the top (not in battle) */
    if (cfg_shell_warn() && (last_mode == 0 || last_mode == 2) && !race_over()) { /* settings: on by default */
        int w = incoming_shell(karts, place[me]);
        if (w) { /* a steady plate, its rim pulsing twice a second (no fast flashing under the kart) */
            int blue = w & 2, icon = blue ? 14 : 3;
            float y = blue ? 8 : 224; /* a blue comes from above and ahead: top centre; a red from behind */
            u32 rim = (g_frame / 15) & 1 ? C_WHT : C_YEL;
            /* in the game's own item frame (2 quads where the plate and rim were 7); the plain plate without the art */
            if (!hud_frame(219, y - 1, 42, 38)) {
                rrect(220, y, 40, 36, 8, 0xC0200AE0, 0xC0200AE0);
                frame_rect(220, y, 40, 36, 2, rim);
            }
            if (item_icons[icon].tex) sprite_draw(&item_icons[icon], 224, y + 2, 32, 32);
        }
    }
    { /* who hit whom (drawing: ui_look.c hit_feed_*; the events come from the race hooks). Test runs:
       * the switch file mkds_hitfeed_demo pushes a made-up hit every 2 s */
        static int demo = -1;
        if (demo < 0) {
            char path[300];
            snprintf(path, sizeof path, "%s/mkds_hitfeed_demo", plat_game_dir());
            SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
            demo = fd >= 0;
            if (fd >= 0) sceIoClose(fd);
        }
        if (demo && !race_over() && g_frame % 120 == 0) hit_feed_push((int)(g_frame / 120 % 8), (g_frame / 120) & 1 ? 3 : 2, racer_char(cfg, me));
        /* the game's item hits (runtime/src/race_rules.c, 0206BF88: victim, the racer who threw it, the
         * item), each shown once; HIT FEED off: none (they are let go by) */
        static u32 seen, race_at;
        if (&g_hit_count) {
            if (race_at != scene_seq) race_at = scene_seq, seen = g_hit_count; /* a new race: the old ones are gone */
            if (g_hit_count - seen > 8) seen = g_hit_count - 8;
            for (; seen != g_hit_count; seen++) {
                const HitEvent *h = &g_hit_events[seen & 7];
                /* the item is its pool kind (0 green, 1 red, 2 banana, 5 blue, 7 fake box, 9 bob-omb) -> its icon */
                static const signed char icon[10] = {5, 3, 10, -1, -1, 14, -1, 7, -1, 9};
                int ic = h->item < 10 ? icon[h->item] : -1;
                if (cfg_hitfeed() && ic >= 0 && h->victim < 8 && h->attacker < 8)
                    hit_feed_push(racer_char(cfg, h->attacker), ic, racer_char(cfg, h->victim));
            }
        }
        if (!race_over()) hit_feed_draw();
    }
    /* the speedometer (settings: off by default): the kart's speed (karts + 0x2A8, 20.12 units a
     * frame) shown as km/h at 20 per unit a frame (a scale, the game has none: about 80 at 50cc) */
    if (cfg_speedo() && last_mode != 3 && !race_over()) {
        s32 v = (s32)rd32(karts + (u32)me * 0x5A8 + 0x2A8);
        if (v < 0) v = -v;
        char sp[16];
        snprintf(sp, sizeof sp, "%d KM/H", (int)((v * 20 + 2048) >> 12));
        fonts_load();
        brand_text = nf_title.ok && nf_title.width['0' - 32];
        text(12, 194, 1.5f, sp, C_WHT, AL_LEFT, 1);
        brand_text = 0;
    }
    if (cfg_boost() && last_mode != 3 && !race_over()) { /* the mini-turbo's charge, above the speedometer's place */
        int st = (int)rd32(karts + (u32)me * 0x5A8 + 0x2FC);
        boost_meter(12, cfg_speedo() ? 184 : 196, st < 0 ? 0 : st > 3 ? 3 : st);
    }
    /* race time under the lap counter (not in the clean preset, not in battle: the DS shows none there,
     * not under the panel of the game's menu after the finish) */
    if (cfg_hud() == 1 || last_mode == 3 || g_frame - post_panel_frame <= 2) return;
    if (race_over()) return; /* finished: the game's own table has the final time and laps (U8) */
    char t[16];
    /* the race's clock (+8: u16 ms, u8 min, u8 s) until the player is in, then the player's own
     * time (each racer's record at results +0x20 + 0x8C i: +0x14 the time at its last crossing of
     * the line, same packing; +0x18 its lap, past the race's last once it is in): the clock runs
     * on until every racer is in (R3: 5 s past the player's time in a Grand Prix) */
    u32 rec = res + 0x20 + 0x8Cu * (u32)(me >= 0 && me < 8 ? me : 0);
    int laps = race_laps(), in = rd8(rec + 0x18) > laps;
    u32 tp = in ? rec + 0x14 : res + 8;
    u32 ms = rd16(tp), mi = rd8(tp + 2), se = rd8(tp + 3);
    if (mi > 9) mi = 9;
    snprintf(t, sizeof t, "%u:%02u.%03u", mi, se % 60, ms % 1000);
    /* in the game's own title font, like the sprite LAP above it (audit A10), when the font has
     * the digits, ':' and '.'; else Nunito */
    fonts_load();
    brand_text = nf_title.ok && nf_title.width[':' - 32] && nf_title.width['.' - 32] && nf_title.width['0' - 32];
    text_clock(470, 37, 1.5f, t, C_WHT);
    brand_text = 0;
    /* the last lap set apart (PLAYER_NEEDS 24: the sprite's 3/3 reads as its 1/3): FINAL to the left of the
     * game's LAP sprite (it starts at x 372), in the HUD's yellow; races only (missions count their own laps) */
    if (!in && laps > 1 && rd8(rec + 0x18) == laps && last_mode != 4) { /* (the clock's font and size: the window font matched nothing in the HUD) */
        brand_text = nf_title.ok && nf_title.width['F' - 32] && nf_title.width['L' - 32];
        text(368, 15, 1.5f, "FINAL", C_YEL, AL_RIGHT, 1);
        brand_text = 0;
    }
    /* time trials (the player races alone): the finished laps' splits under the time (research
     * H4; each racer's lap L time at results +0x20 + 0x8C i + 4 (L - 1): u16 ms, u8 min, u8 s) */
    /* with a ghost (H4, host runs): the race setup (*0x021759A0) counts two racers at +0x3D0 and holds
     * the ghost's record, its total at +0x3E8 and its laps from +0x3EC (same packing; empty without a
     * ghost): each finished lap shows how far ahead (-) or behind (+) the ghost the player is, on the
     * whole race so far */
    if (last_mode == 1 && cfg_tt_splits()) { /* time trials only (missions race alone too, but count down: audit MS1);
                                                 * TT SPLITS off: the clock alone, as the DS */
        u32 rs = rd32(0x021759A0);
        int ghost = is_ram_ptr(rs) && rd8(rs + 0x3D0) == 2 && rd32(rs + 0x3E8);
        s32 me_ms = 0, gh_ms = 0;
        for (int l = 0; l < 5; l++) {
            u32 e = res + 0x20 + (u32)l * 4;
            u32 lms = rd16(e), lmi = rd8(e + 2), lse = rd8(e + 3);
            if (!lms && !lmi && !lse) break;
            snprintf(t, sizeof t, "L%d  %u:%02u.%03u", l + 1, lmi > 9 ? 9 : lmi, lse % 60, lms % 1000);
            float y = 58 + l * 16;
            text(ghost && l < 3 ? 400 : 470, y, 1, t, C_WHT, AL_RIGHT, 1);
            if (ghost && l < 3) {
                u32 g = rs + 0x3EC + (u32)l * 4;
                me_ms += (s32)(lmi * 60000 + lse * 1000 + lms);
                gh_ms += (s32)(rd8(g + 2) * 60000 + rd8(g + 3) * 1000 + rd16(g));
                s32 d = me_ms - gh_ms, a = d < 0 ? -d : d;
                snprintf(t, sizeof t, "%c%d.%03d", d < 0 ? '-' : '+', (int)(a / 1000) % 100, (int)(a % 1000));
                text(470, y, 1, t, d < 0 ? RGB(120, 255, 140) : RGB(255, 130, 120), AL_RIGHT, 1);
            }
        }
    }
}

/* 11: pause. The race's menu manager (pointer at 0x0217B334; selection move 0x020B3120): +0x28
 * the selected item's id, then per menu 28 bytes from +0x38: item ids, their count at +0x50.
 * Ids seen: 0 continue, 9 quit. The right side shows the places from the game's state. */
#define RACE_MENU 0x0217B334u

static int race_menu_index; /* which of the manager's menus race_menu_items found (0 the pause's) */
/* a race menu item's name: item id -> common BMG message (continue, quit, restart, change course;
 * time trials' own retry, change course, change characters: ids 3, 4, 5 as its menu lists them);
 * 0 for an id not known yet ("?") */
static int race_menu_label(u32 id, char *t, int n) {
    static const struct { u32 id, msg; } label[] = {{0, 93}, {9, 95}, {2, 100}, {8, 101}, {3, 103}, {4, 101}, {5, 102}, {1, 103}, {6, 105}};
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    snprintf(t, (size_t)n, "?");
    if (id == 5) return snprintf(t, (size_t)n, "CHANGE DRIVER"), 1; /* "CHANGE CHARACTERS" only fits squeezed (P4) */
    if (id == 2 && race_menu_index >= 1 && last_mode == 3) return bmg_text(&common_bmg, 98, t, (u32)n), 1; /* after a battle: NEXT, the game's word there (its labels, 0x020B320C: NEXT COURSE only for races) */
    if (id == 2 && race_menu_index >= 1) return bmg_text(&common_bmg, 96, t, (u32)n), 1; /* after a race: NEXT COURSE (Grand Prix 2 8 9, VS 2 9: host) */
    if (id == 7 && race_menu_index >= 1) return bmg_text(&common_bmg, 98, t, (u32)n), 1; /* after the last race: NEXT (Grand Prix 7 8, VS 7: host) */
    if (id == 8 && (last_mode == 1 || last_mode == 0) && race_menu_index >= 1) return bmg_text(&common_bmg, 97, t, (u32)n), 1; /* after the finish in time trials (1 4 5 8 9) and the Grand Prix (2 8 9: NEXT COURSE, REPLAY, QUIT, host): REPLAY */
    for (u32 k = 0; k < sizeof label / sizeof label[0]; k++)
        if (label[k].id == id) return bmg_text(&common_bmg, label[k].msg, t, (u32)n), 1;
    return 0;
}

/* the race menu manager's current menu (the one holding the selected id): its ids, their count, the
 * selected id; 0 when none is up */
static int race_menu_items(u32 *ids, int *sel) {
    /* the manager keeps up to four menus (28 bytes each from +0x38, the count at +0x50): 0 the pause,
     * then the ones after the finish (missions: 1 6 9 = retry, select mission, quit); the one holding
     * the selected id is up, the pause's when none does */
    u32 pm = rd32(RACE_MENU);
    *sel = is_ram_ptr(pm) ? (int)rd32(pm + 0x28) : -1;
    int menu = -1, count = 0;
    /* ids repeat across the menus (QUIT 9 in the pause and after the finish, CONTINUE 0 in the pause
     * and the replay's): after the finish the manager's +8, the menu it shows (1..3), decides; before
     * that menu is up +8 is 0 and the selection 0, and the search below finds the pause's */
    if (is_ram_ptr(pm) && race_over()) {
        int cur = (int)rd32(pm + 8), c = cur >= 1 && cur < 4 ? (int)rd32(pm + (u32)cur * 28 + 0x50) : 0;
        for (int i = 0; c >= 1 && c <= 6 && i < c && menu < 0; i++)
            if ((int)rd32(pm + (u32)cur * 28 + 0x38 + (u32)i * 4) == *sel) menu = cur, count = c;
    }
    for (int mi = 0; is_ram_ptr(pm) && mi < 4 && menu < 0; mi++) {
        int c = (int)rd32(pm + (u32)mi * 28 + 0x50);
        if (c < 1 || c > 6) continue;
        for (int i = 0; i < c; i++)
            if ((int)rd32(pm + (u32)mi * 28 + 0x38 + (u32)i * 4) == *sel) menu = mi, count = c;
    }
    if (menu < 0 && is_ram_ptr(pm)) {
        menu = 0, count = (int)rd32(pm + 0x50);
        if (count < 1 || count > 6) count = 0;
    }
    race_menu_index = menu;
    for (int i = 0; i < count; i++) ids[i] = rd32(pm + (u32)menu * 28 + 0x38 + (u32)i * 4);
    return count;
}

static void screen_pause(void (*draw3d)(const Place *)) {
    const Place race = {0, 0, 480.0f / 256.0f, 272.0f / 192.0f};
    draw3d(&race);
    rect(0, 0, 480, 272, 0xB8200A05);
    /* the menu holding the selected id, as everywhere (race_menu_items: the pause's while racing) */
    u32 ids[8] = {0};
    int sel, count = race_menu_items(ids, &sel);
    if (lay_on > 0) { /* test runs: the pause items' ids and the common texts near the known ones */
        static int logged;
        if (!logged && count) {
            logged = 1;
            bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
            plat_log("PAUSE ids:");
            for (int i = 0; i < count; i++) plat_log(" %u", ids[i]);
            plat_log("\n");
            for (u32 m = 86; m < 112; m++) {
                char t[48];
                plat_log("BMG %u %s\n", m, bmg_text(&common_bmg, m, t, sizeof t));
            }
        }
    }
    int art = pause_title(94, 52); /* the game's PAUSE and its choice pills */
    if (!art) {
        info_box(16, 36, 156, 204);
        text(30, 48, 2, "PAUSE", C_YEL, AL_LEFT, 1);
    }
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    for (int i = 0; i < count; i++) {
        char t[48];
        race_menu_label(ids[i], t, sizeof t);
        float y = 76 + i * 30;
        int on = (int)ids[i] == sel || (sel <= 0 && i == 0);
        /* the pills under PAUSE (it ends at 87): four at 36 from 112; more (time trials: CONTINUE, RETRY,
         * CHANGE COURSE, CHANGE DRIVER, QUIT) closer from 92, the last 2 px or more over the footer's 252 */
        float py0 = count <= 4 ? 112 : 92, pp = count <= 4 ? 36 : (244 - 26.4f - 92) / (count - 1);
        if (pp > 36) pp = 36;
        if (art && race_pill(14, py0 + i * pp, 160, t, on)) continue;
        if (on) {
            rrect(26, y, 136, 24, 3, C_ON0, C_ON1);
            frame_rect(26, y, 136, 24, 2, C_YEL);
        } else {
            rrect(26, y, 136, 24, 3, C_ROW, C_ROW);
        }
        text(38, y + 9, 1, t, on ? C_YEL : C_WHT, AL_LEFT, 0);
    }
    /* places */
    info_box(184, 36, 288, 204);
    u32 res = rd32(RESULTS), cfg = rd32(RACE_CFG);
    if (is_ram_ptr(res) && is_ram_ptr(cfg)) {
        char t[16];
        u32 ms = rd16(res + 8), mi = rd8(res + 10), se = rd8(res + 11);
        snprintf(t, sizeof t, "%u:%02u.%03u", mi > 9 ? 9 : mi, se % 60, ms % 1000);
        text(196, 48, 1, last_mode == 4 ? "TIME" : "RACE TIME", C_DIM, AL_LEFT, 0); /* missions: the time left, the game's TIME */
        text(460, 46, 1.5f, t, C_WHT, AL_RIGHT, 0);
        if (last_mode == 4) { /* missions: as the DS's bottom screen in their pause, the map around the player
                               * (the game's own, as the race's radar; a mission course has no route for
                               * the whole-track line) and no places */
            rrect(192, 66, 272, 166, 6, 0xB0301008, 0xB0301008);
            frame_rect(192, 66, 272, 166, 1, 0x80F0E0D0);
            radar_draw(328, 149, 78);
            small_face(328, 149 + RADAR_AHEAD * 78.0f / RADAR_VIEW_R, 8, racer_char(cfg, 0), 1); /* the player, where the
                                                                                                * map puts him (its sprites are off in the pause) */
            goto pause_footer;
        }
        /* the whole track with everyone on it (what the DS's bottom screen showed in the pause) */
        u32 karts = rd32(KARTS);
        int place[8], n = 0;
        for (int i = 0; i < 8; i++) {
            place[i] = race_place(res, i);
            if (place[i] >= 1 && place[i] <= 8) n = i + 1;
        }
        n = racers_shown(n); /* time trials, missions: the player alone (T1) */
        const int me = my_racer();
        if (is_ram_ptr(karts)) map_plate = 1, track_map_at(karts, cfg, place, n, me, 192, 66, 116, 166), map_plate = 0;
        for (int i = 0; i < n; i++) {
            int pl = race_place(res, i);
            if (pl < 1 || pl > 8) continue;
            int ch = racer_char(cfg, i);
            float y = 66 + (pl - 1) * 21;
            if (i == me) tile(316, y - 3, 144, 21, 1); /* the player: the game's lit bar, as the menus light a row */
            char n[4];
            snprintf(n, sizeof n, "%d", pl);
            if (!big_number(328, y, 14, n, i == me ? C_YEL : C_WHT, C_DEEP, AL_CENTER)) text(328, y + 1, 2, n, i == me ? C_YEL : C_WHT, AL_CENTER, 0);
            small_face(350, y + 7, 7, ch, 0);
            text(362, y + 1, 1, ch >= 0 ? (ch == 1 ? "D. KONG" : char_name[ch]) : "", i == me ? C_YEL : C_WHT, AL_LEFT, 0); /* level with the digit */
        }
    }
pause_footer:;
    static const Prompt p[] = {{B_CROSS, "SELECT"}, {B_START, "RESUME"}};
    static const Prompt pt[] = {{B_SELECT, "RETRY"}, {B_CROSS, "SELECT"}, {B_START, "RESUME"}}; /* time trials: one press (tt_retry_keys) */
    if (!quit_ask) last_mode == 1 && tt_retry_offered() ? footer(pt, 3) : footer(p, 2);
    if (quit_ask) { /* the quit question over the pause (its own text boxes: the pause's are under it) */
        rect(0, 0, 480, 272, 0x90200A05);
        boxes_reset();
        info_box(96, 80, 288, 120);
        text(240, 100, 1.5f, "QUIT THE GRAND PRIX?", C_WHT, AL_CENTER, 1);
        text(240, 122, 1, "THE CUP'S POINTS ARE LOST.", C_DIM, AL_CENTER, 0);
        static const char *const ans[2] = {"NO", "YES"};
        for (int i = 0; i < 2; i++) {
            int on = i == quit_yes;
            if (dialog_button(124 + i * 124, 154, 108, ans[i], on)) continue;
            tile(124 + i * 124, 150, 108, 32, on);
            text(178 + i * 124, 160, 1.5f, ans[i], on ? C_YEL : C_WHT, AL_CENTER, 1);
        }
        static const Prompt q[] = {{B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
        footer(q, 2);
    }
}

/* 12: race results, while the race is over (results +0x4CC set) and the 2D screens are up: the race
 * dimmed behind, the finishing order with each racer's time (record +0x20: u16 ms, u8 min, u8 s). */
static int race_over(void) {
    u32 res = rd32(RESULTS);
    return is_ram_ptr(res) && rd32(res + 0x4CC) == 1;
}
/* the laps of this race: the race setup's own count (+0x64, VS rules) or the course's (*0x02175600 +0x18,
 * its lap byte at +2: three, five on the short courses) */
static int race_laps(void) {
    u32 rs = rd32(0x021759A0), st = rd32(0x02175600);
    int n = is_ram_ptr(rs) ? (s8)rd8(rs + 0x64) : 0;
    if (n <= 0 && is_ram_ptr(st) && is_ram_ptr(st = rd32(st + 0x18))) n = rd8(st + 2);
    return n > 0 && n < 10 ? n : 3;
}
/* the race is being driven (its scene, not over): no file writes then (main.c save_frame). Once it is
 * over (results, the menu after the finish, a time trial's replay) the save may go out, so a record is
 * on the card before the player leaves (a Go switched off at that menu lost a new time) */
int ui_race_live(void) { return ui_scene() == 2 && !race_over(); }

/* Grand Prix points: the cup state (pointer at 0x0217A9FC) keeps per race (4) and racer (8) a
 * 10-byte entry: +0 the total so far (u16), +2 the standing after it, +3 the race's place, +4 the
 * points of that race (0 standing: not run) */
#define GP_STATE 0x0217A9FCu
static int gp_race_index(void) { /* the last race with places filled in, -1 outside a GP */
    u32 g = rd32(GP_STATE);
    if (!is_ram_ptr(g) || last_mode != 0) return -1; /* the cup state can outlive a Grand Prix */
    int last = -1;
    for (int r = 0; r < 4; r++)
        for (int i = 0; i < 8; i++)
            if (rd8(g + (u32)(r * 8 + i) * 10 + 2)) last = r;
    return last;
}

/* 12: race results while the race is over: first the finishing order with each racer's time and,
 * in a Grand Prix, the points just earned; after four seconds the cup standings by total points. */
static void screen_results(void (*draw3d)(const Place *)) {
    const Place race = {0, 0, 480.0f / 256.0f, 272.0f / 192.0f};
    draw3d(&race);
    rect(0, 0, 480, 272, 0x90401808);
    u32 res = rd32(RESULTS), cfg = rd32(RACE_CFG), g = rd32(GP_STATE);
    static u32 over_since, last_frame;
    if (g_frame - last_frame > 2) over_since = g_frame; /* the results phase began */
    last_frame = g_frame;
    int r = gp_race_index();
    int standings = r >= 0 && g_frame - over_since > 240;
    header(standings ? "CUP STANDINGS" : "RACE RESULTS", r >= 0 ? (r == 0 ? "RACE 1 OF 4" : r == 1 ? "RACE 2 OF 4" : r == 2 ? "RACE 3 OF 4" : "RACE 4 OF 4") : 0);
    const int mine = my_racer();
    int myp = race_place(res, mine);
    static const char *const suf[9] = {"", "ST", "ND", "RD", "TH", "TH", "TH", "TH", "TH"};
    char t[24];
    snprintf(t, sizeof t, "%d%s", myp, myp >= 1 && myp <= 8 ? suf[myp] : "");
    text(102, 80, 3, t, C_YEL, AL_CENTER, 1);
    int me_ch = racer_char(cfg, mine);
    if (me_ch >= 0) {
        faces_load();
        if ((*face_of(me_ch)).tex) sprite_draw(&(*face_of(me_ch)), 70, 118, 64, 64); /* the face at 2x, crisp */
    }
    /* outside the Grand Prix the game puts its menu (retry, next race, quit...) on the DS's bottom
     * screen once the results have been up a while: that screen takes the panel's place, so the
     * choice is visible (audit X2; native tiles from the game's items later) */
    static int pm_log = -1; /* test runs (switch mkds_postmenu_log): the race menu manager after the finish */
    if (pm_log < 0) {
        char path[300];
        snprintf(path, sizeof path, "%s/mkds_postmenu_log", plat_game_dir());
        SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        pm_log = fd >= 0;
        if (fd >= 0) sceIoClose(fd);
    }
    if (pm_log) {
        u32 pm = rd32(RACE_MENU);
        static u32 last_sum;
        u32 sum = pm;
        for (u32 o = 0x28; is_ram_ptr(pm) && o < 0xB0; o += 4) sum = sum * 31 + rd32(pm + o);
        if (sum != last_sum) {
            last_sum = sum;
            plat_log("POSTMENU %u mode %d ptr %08x:", g_frame, last_mode, pm);
            for (u32 o = 0x28; is_ram_ptr(pm) && o < 0xB0; o += 4) plat_log(" %x", rd32(pm + o));
            plat_log("\n");
        }
    }
    if (r < 0 && last_mode != 0 && last_mode != -1 && g_frame - over_since > 180) {
        /* switch mkds_post_tiles (off until checked on screen): the game's items as our tiles when
         * every one of them has a known name */
        static int tiles = -1;
        if (tiles < 0) {
            char path[300];
            snprintf(path, sizeof path, "%s/mkds_post_tiles", plat_game_dir());
            SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
            tiles = fd >= 0;
            if (fd >= 0) sceIoClose(fd);
        }
        u32 ids[8];
        int sel, count = race_menu_items(ids, &sel), known = count > 0 && race_menu_index >= 1; /* tiles whenever every item is named (the switch is no longer needed) */
        (void)tiles;
        char lab[6][48];
        for (int i = 0; i < count && i < 6; i++) known &= race_menu_label(ids[i], lab[i], sizeof lab[i]);
        if (known) {
            info_box(208, 38, 264, 210);
            for (int i = 0; i < count && i < 6; i++) {
                float y = 52 + i * 32;
                int on = (int)ids[i] == sel || (sel <= 0 && i == 0);
                tile(222, y, 236, 26, on);
                text(340, y + 8, 1.5f, lab[i], on ? C_YEL : C_WHT, AL_CENTER, 1);
            }
            footer(pr_select_back, 2);
            return;
        }
        int main_top = IO16(0x304) & 0x8000;
        const Place pb = DS_BOX; /* the DS screen at one scale: it filled 264 x 194, 3% wider than tall */
        rrect(206, 44, 268, 198, 4, C_EDGE, C_EDGE);
        sceGuScissor(208, 46, 264, 194);
        bg_ge_draw(main_top ? 1 : 0, &pb, main_top ? 0 : draw3d);
        sceGuScissor(0, 0, 480, 272);
        footer(pr_select_back, 2);
        return;
    }
    if (r >= 0) {
        /* the Grand Prix's menu after the standings (NEXT COURSE ... QUIT: the DS puts it on its bottom
         * screen, host runs): when it is up it takes the panel, so the × that picks from it is seen
         * (two presses to the next course looked like one going nowhere: seen on the Go) */
        u32 ids[8];
        int sel, count = race_menu_items(ids, &sel);
        if (count > 0 && race_menu_index >= 1) {
            char lab[6][48];
            int known = 1;
            for (int i = 0; i < count && i < 6; i++) known &= race_menu_label(ids[i], lab[i], sizeof lab[i]);
            if (known) {
                info_box(208, 38, 264, 210);
                for (int i = 0; i < count && i < 6; i++) {
                    float y = 52 + i * 32;
                    int on = (int)ids[i] == sel || (sel <= 0 && i == 0);
                    tile(222, y, 236, 26, on);
                    text(340, y + 8, 1.5f, lab[i], on ? C_YEL : C_WHT, AL_CENTER, 1);
                }
            } else {
                int main_top = IO16(0x304) & 0x8000;
                const Place pb = DS_BOX; /* the DS screen at one scale: it filled 264 x 194, 3% wider than tall */
                rrect(204, 42, 272, 202, 6, C_EDGE, C_EDGE);
                sceGuScissor(208, 46, 264, 194);
                bg_ge_draw(main_top ? 1 : 0, &pb, main_top ? 0 : draw3d);
                sceGuScissor(0, 0, 480, 272);
            }
            footer(pr_select_back, 2);
            return;
        }
    }
    info_box(208, 38, 264, 210);
    /* rows: by place, or by total points for the standings */
    int order[8], n = 0;
    for (int p = 1; p <= 8; p++)
        for (int i = 0; i < 8; i++) {
            int pl = race_place(res, i);
            if (pl == p && !(net_race() && i >= net_n)) order[n++] = i;
        }
    if (standings) /* by total, highest first; ties keep the race order */
        for (int a1 = 1; a1 < n; a1++)
            for (int b1 = a1; b1 > 0; b1--) {
                int x = order[b1], y = order[b1 - 1];
                if (rd16(g + (u32)(r * 8 + x) * 10) > rd16(g + (u32)(r * 8 + y) * 10)) order[b1] = y, order[b1 - 1] = x;
                else break;
            }
    for (int row = 0; row < n; row++) {
        int i = order[row];
        u32 rec = res + 0x14 + (u32)i * 0x8C;
        float y = 44 + row * 25;
        int me = i == mine;
        tile(214, y, 252, 22, me); /* the game's bar, lit for the player */
        snprintf(t, sizeof t, "%d", row + 1);
        if (!big_number(228, y + 3, 16, t, row < 3 ? C_YEL : C_WHT, C_DEEP, AL_CENTER)) text(228, y + 4, 2, t, row < 3 ? C_YEL : C_WHT, AL_CENTER, 1); /* the place, bold and as tall as the bar allows */
        int ch = racer_char(cfg, i);
        small_face(252, y + 11, 8, ch, 0);
        text(266, y + 7, 1, ch >= 0 ? (ch == 1 ? "D. KONG" : char_name[ch]) : "", me ? C_YEL : C_WHT, AL_LEFT, 0);
        if (r >= 0 && is_ram_ptr(g)) {
            u32 e = g + (u32)(r * 8 + i) * 10;
            if (standings) snprintf(t, sizeof t, "%u", rd16(e));
            else snprintf(t, sizeof t, "+%u", rd8(e + 4));
            text(456, y + 6, 1.5f, t, standings ? C_WHT : RGB(0x80, 0xF0, 0x90), AL_RIGHT, 0);
        }
        u32 ms = rd16(rec + 0x20), mi = rd8(rec + 0x22), se = rd8(rec + 0x23);
        if (!standings && (ms || mi || se)) {
            snprintf(t, sizeof t, "%u:%02u.%03u", mi > 9 ? 9 : mi, se % 60, ms % 1000);
            text(r >= 0 ? 412 : 452, y + 7, 1, t, C_WHT, AL_RIGHT, 0);
        }
    }
    static const Prompt p[] = {{B_CROSS, "NEXT"}};
    footer(p, 1);
}

/* The results' own list (VS, battle: the object at *0x0217B3C0): +0x20 each racer's points as the
 * list shows them (word per racer), +0x40 the racers in the list's order (8 words); 0 when it is not
 * up or not a permutation of the 8 racers */
#define RESULTS_LIST 0x0217B3C0u
static int results_list(int order[8], u32 *pts) {
    u32 o = rd32(RESULTS_LIST);
    if (!is_ram_ptr(o) || wfc_place(0)) return 0; /* (an internet race: by the places all consoles have) */
    int seen = 0;
    for (int i = 0; i < 8; i++) {
        u32 v = rd32(o + 0x40 + (u32)i * 4);
        if (v > 7 || (seen >> v & 1)) return 0;
        seen |= 1 << v, order[i] = (int)v;
    }
    *pts = o + 0x20;
    return 1;
}

/* the player's name as the race has it: racer 0's name pointer in the race setup (+0x68 + 0x20,
 * UTF-16; the profile's name, set in NAME & EMBLEM: *(*0x0217A9E8) + 0x0C when there is none) */
static void racer_name(int racer, char *out, int n) {
    const char *known = wfc_name(racer);
    if (known) {
        snprintf(out, (size_t)n, "%s", known);
        return;
    }
    u32 cfg = rd32(RACE_CFG), sv = rd32(0x0217A9E8), at = 0x68 + 0x20 + (u32)racer * 48;
    u32 sb = is_ram_ptr(cfg) && is_ram_ptr(rd32(cfg + at)) ? rd32(cfg + at)
             : is_ram_ptr(sv) && is_ram_ptr(rd32(sv)) ? rd32(sv) + 0x0C : 0;
    int k = 0;
    for (; is_ram_ptr(sb) && k < 10 && k < n - 1; k++) {
        u32 ch = rd16(sb + (u32)k * 2);
        if (!ch) break;
        out[k] = ch >= 32 && ch < 127 ? (char)ch : '?';
    }
    out[k] = 0;
}
static void player_name(char *out, int n) { racer_name(my_racer(), out, n); }

/* VS after the finish, until its menu (NEXT COURSE, QUIT) is up: the finishing order with the
 * points this race gave (the cup state's records, as in a Grand Prix: per racer
 * 10 bytes, +0 the total, +4 this race's points, +2 the place; VS keeps them at race 0), the total
 * when a set of races has more; the player by the race's name for them, the CPUs as CPU1..CPU7, as the
 * game's own results.
 * Over the race, as the time trials' panel. */
static void vs_results_panel(void) {
    u32 res = rd32(RESULTS), cfg = rd32(RACE_CFG), g = rd32(GP_STATE);
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    if (!is_ram_ptr(res)) return;
    boxes_reset(); /* the race HUD's boxes (the places column) are not this panel's room */
    box_add(204, 40, 268, 206);
    box_add(12, 44, 180, 196);
    int r = -1; /* the last race with places in the records */
    for (int rr = 0; is_ram_ptr(g) && rr < 4; rr++)
        for (int i = 0; i < 8; i++)
            if (rd8(g + (u32)(rr * 8 + i) * 10 + 2)) r = rr;
    rect(0, 34, 480, 218, 0xB0100804);
    char t[24];
    const int mine = my_racer();
    int myp = race_place(res, mine);
    static const char *const suf[9] = {"", "ST", "ND", "RD", "TH", "TH", "TH", "TH", "TH"};
    info_box(12, 44, 180, 196);
    text(102, 54, 1.5f, "RESULTS", C_YEL, AL_CENTER, 1); /* the game's own title */
    snprintf(t, sizeof t, "%d%s", myp, myp >= 1 && myp <= 8 ? suf[myp] : "");
    text(102, 84, 3, t, C_YEL, AL_CENTER, 1);
    int me_ch = racer_char(cfg, mine);
    if (me_ch >= 0) {
        faces_load();
        if ((*face_of(me_ch)).tex) sprite_draw(&(*face_of(me_ch)), 70, 124, 64, 64);
    }
    char me[16];
    player_name(me, sizeof me);
    text_fit(102, 202, 1.5f, me, C_WHT, AL_CENTER, 1, 160);
    info_box(204, 40, 268, 206);
    int order[8], n = 0, set = 0;
    u32 lpts;
    if (results_list(order, &lpts)) n = 8; /* the game's own list */
    else
        for (int p = 1; p <= 8; p++)
            for (int i = 0; i < 8; i++)
                if ((race_place(res, i)) == p) order[n++] = i;
    n = only_people(order, n);
    for (int i = 0; r >= 0 && i < 8; i++) /* a set of races: some total beyond this race's points */
        set |= rd16(g + (u32)(r * 8 + i) * 10) != rd8(g + (u32)(r * 8 + i) * 10 + 4);
    for (int row = 0; row < n; row++) {
        int i = order[row], me_row = i == mine;
        u32 rec = res + 0x14 + (u32)i * 0x8C;
        float y = 46 + row * 25;
        tile(210, y, 256, 22, me_row); /* the game's bar, lit for the player (as the race results) */
        snprintf(t, sizeof t, "%d", row + 1);
        if (!big_number(224, y + 3, 16, t, row < 3 ? C_YEL : C_WHT, C_DEEP, AL_CENTER)) text(224, y + 4, 2, t, row < 3 ? C_YEL : C_WHT, AL_CENTER, 1);
        int ch = racer_char(cfg, i);
        small_face(248, y + 11, 8, ch, 0);
        /* a CPU as the game's results name it: the menus' "CPU" (common BMG 114) and its racer number */
        char cpu[16];
        snprintf(cpu, sizeof cpu, "%s%d", bmg_text(&common_bmg, 114, t, sizeof t), i);
        if (net_race()) racer_name(i, cpu, sizeof cpu); /* the people by their names */
        const char *nm = me_row ? me : cpu;
        text_fit(262, y + 7, 1, nm, me_row ? C_YEL : C_WHT, AL_LEFT, 0, 88);
        /* no times: the DS's VS RESULTS has places and points only. When the player finishes the
         * race closes and every racer still out is given that moment's clock (py-desmume, the
         * original: winner 2:07.912, the seven others 2:07.949), so a time here would be no result */
        (void)rec;
        if (r >= 0 && is_ram_ptr(g)) {
            u32 e = g + (u32)(r * 8 + i) * 10;
            snprintf(t, sizeof t, "+%u", rd8(e + 4));
            text(set ? 432 : 458, y + 6, 1.5f, t, RGB(0x80, 0xF0, 0x90), AL_RIGHT, 0);
            if (set) snprintf(t, sizeof t, "%u", rd16(e)), text(460, y + 6, 1.5f, t, C_WHT, AL_RIGHT, 0);
        }
    }
    static const Prompt p[] = {{B_CROSS, "NEXT"}};
    footer(p, 1);
}

/* Balloon battle after the end, until its menu (NEXT COURSE, QUIT) is up: as the game's RESULTS, the
 * racers by this battle's place (the results object's, as a race's) with their points so far (the cup
 * state's records: per racer 10 bytes, +5 the points, a win each, +2 the standing by them; battles
 * fill race 0, 1, ...), then, as its TOTAL POINTS, by that standing; YOU WIN or YOU LOSE as its top screen says; names as its results */
static void battle_results_panel(u32 since) {
    u32 cfg = rd32(RACE_CFG), g = rd32(GP_STATE);
    if (!is_ram_ptr(g)) return;
    boxes_reset();
    box_add(204, 40, 268, 206);
    box_add(12, 44, 180, 196);
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    int r = 0;
    for (int rr = 0; rr < 4; rr++)
        for (int i = 0; i < 8; i++)
            if (rd8(g + (u32)(rr * 8 + i) * 10 + 2)) r = rr;
    int total = g_frame - since > 150 + 240; /* the game's second list, 4 s after the first */
    int order[8];
    u32 lpts;
    int listed = !total && results_list(order, &lpts); /* the game's own RESULTS list */
    if (!listed)
        for (int i = 0; i < 8; i++) order[i] = i;
    for (int a1 = 1; a1 < 8 && !listed; a1++)
        for (int b1 = a1; b1 > 0; b1--) {
            u32 x = g + (u32)(r * 8 + order[b1]) * 10, y = g + (u32)(r * 8 + order[b1 - 1]) * 10;
            /* this battle's order is the results object's places (+0x50 per racer, as a race's); the
             * records' place is the standing by points (a tie by this battle), the TOTAL POINTS order */
            u32 res = rd32(RESULTS);
            int px = is_ram_ptr(res) ? race_place(res, order[b1]) : 0;
            int py = is_ram_ptr(res) ? race_place(res, order[b1 - 1]) : 0;
            int before = total ? rd8(x + 2) < rd8(y + 2) : px < py;
            if (before) { int t2 = order[b1]; order[b1] = order[b1 - 1], order[b1 - 1] = t2; }
            else break;
        }
    rect(0, 34, 480, 218, 0xB0100804);
    char t[48], nm[24], me[16];
    player_name(me, sizeof me);
    u32 res0 = rd32(RESULTS);
    const int mine = my_racer();
    int myp = is_ram_ptr(res0) ? race_place(res0, mine) : 0;
    {
        int lo[8];
        u32 lp;
        if (results_list(lo, &lp))
            for (int i = 0; i < 8; i++)
                if (lo[i] == mine) myp = i + 1; /* the player's line in the game's list */
    }
    info_box(12, 44, 180, 196);
    text(102, 54, 1.5f, total ? "TOTAL POINTS" : "RESULTS", C_YEL, AL_CENTER, 1); /* the game's titles */
    text(102, 82, 2.5f, myp == 1 ? "YOU WIN" : "YOU LOSE", myp == 1 ? C_YEL : C_WHT, AL_CENTER, 1);
    int me_ch = racer_char(cfg, mine);
    if (me_ch >= 0) {
        faces_load();
        if ((*face_of(me_ch)).tex) sprite_draw(&(*face_of(me_ch)), 70, 120, 64, 64);
    }
    text_fit(102, 202, 1.5f, me, C_WHT, AL_CENTER, 1, 160);
    info_box(204, 40, 268, 206);
    const int rows_n = only_people(order, 8);
    for (int row = 0; row < rows_n; row++) {
        int i = order[row], me_row = i == mine;
        u32 e = g + (u32)(r * 8 + i) * 10;
        float y = 46 + row * 25;
        tile(210, y, 256, 22, me_row); /* the game's bar, lit for the player (as the race results) */
        snprintf(t, sizeof t, "%d", row + 1);
        if (!big_number(224, y + 3, 16, t, row < 3 ? C_YEL : C_WHT, C_DEEP, AL_CENTER)) text(224, y + 4, 2, t, row < 3 ? C_YEL : C_WHT, AL_CENTER, 1);
        small_face(248, y + 11, 8, racer_char(cfg, i), 0);
        if (me_row) snprintf(nm, sizeof nm, "%s", me);
        else snprintf(nm, sizeof nm, "%s%d", bmg_text(&common_bmg, 114, t, sizeof t), i);
        if (!me_row && net_race()) racer_name(i, nm, sizeof nm); /* the people by their names */
        text_fit(262, y + 7, 1, nm, me_row ? C_YEL : C_WHT, AL_LEFT, 0, 140);
        snprintf(t, sizeof t, "%u", rd8(e + 5));
        text(458, y + 6, 1.5f, t, C_WHT, AL_RIGHT, 0);
    }
    static const Prompt p[] = {{B_CROSS, "NEXT"}};
    footer(p, 1);
}

/* 13: the cup's result (scene 10): the final standings by total points from the cup state, the
 * player's standing and trophy (gold, silver, bronze for the top three). */
/* the end of a VS set (scene 10, as a Grand Prix's cup result): the game's screen says VICTORY or
 * DEFEAT, "VICTORY GOES TO" (common BMG 122) the winner, and every racer by total points with their
 * place; names as its results (the player by the race's name, CPUs as CPU and their number) */
static void screen_vs_set_result(void) {
    u32 g = rd32(GP_STATE), cfg = rd32(RACE_CFG);
    background();
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    int bt = last_mode == 3; /* a battle's set: its points are the records' +5 (a win each) */
    header(bt ? "BATTLE" : "VS", "RESULTS");
    if (!is_ram_ptr(g)) return;
    int r = 0; /* the last race with places in the records (VS keeps its set at race 0) */
    for (int rr = 0; rr < 4; rr++)
        for (int i = 0; i < 8; i++)
            if (rd8(g + (u32)(rr * 8 + i) * 10 + 2)) r = rr;
    int order[8];
    for (int i = 0; i < 8; i++) order[i] = i;
    for (int a1 = 1; a1 < 8; a1++) /* by total, highest first; a tie by this race's place */
        for (int b1 = a1; b1 > 0; b1--) {
            u32 x = g + (u32)(r * 8 + order[b1]) * 10, y = g + (u32)(r * 8 + order[b1 - 1]) * 10;
            int tx = bt ? rd8(x + 5) : rd16(x), ty = bt ? rd8(y + 5) : rd16(y);
            if (tx > ty || (tx == ty && rd8(x + 2) < rd8(y + 2))) { int t2 = order[b1]; order[b1] = order[b1 - 1], order[b1 - 1] = t2; }
            else break;
        }
    const int mine = my_racer(), rows_n = only_people(order, 8);
    char me[16], t[48], nm[24];
    player_name(me, sizeof me);
    stage();
    int won = order[0] == 0;
    text(102, 56, 3, won ? "VICTORY" : "DEFEAT", won ? C_YEL : C_WHT, AL_CENTER, 1);
    text_fit(102, 100, 1, bmg_text(&common_bmg, 122, t, sizeof t), C_DIM, AL_CENTER, 0, 170);
    if (order[0] == mine) snprintf(nm, sizeof nm, "%s", me);
    else if (net_race()) racer_name(order[0], nm, sizeof nm); /* the people by their names */
    else snprintf(nm, sizeof nm, "%s%d", bmg_text(&common_bmg, 114, t, sizeof t), order[0]);
    text_fit(102, 116, 2, nm, C_YEL, AL_CENTER, 1, 170);
    int wch = racer_char(cfg, order[0]);
    if (wch >= 0) {
        faces_load();
        if (faces[wch].tex) sprite_draw(&faces[wch], 70, 144, 64, 64);
    }
    for (int row = 0; row < rows_n; row++) {
        int i = order[row], me_row = i == mine;
        float y = 44 + row * 25;
        tile(214, y, 252, 22, me_row); /* the game's bar, lit for the player (as the race results) */
        /* the place as the game's end screen numbers it: tied points share one (all on 0 after a
         * one-win battle set read 2) */
        u32 ei = g + (u32)(r * 8 + i) * 10;
        int pts = bt ? rd8(ei + 5) : rd16(ei), rank = 1;
        for (int k = 0; k < 8; k++) {
            u32 ek = g + (u32)(r * 8 + k) * 10;
            rank += (bt ? rd8(ek + 5) : rd16(ek)) > pts;
        }
        snprintf(t, sizeof t, "%d", rank);
        if (!big_number(228, y + 3, 16, t, rank <= 3 ? C_YEL : C_WHT, C_DEEP, AL_CENTER)) text(228, y + 4, 2, t, rank <= 3 ? C_YEL : C_WHT, AL_CENTER, 1);
        small_face(252, y + 11, 8, racer_char(cfg, i), 0);
        if (me_row) snprintf(nm, sizeof nm, "%s", me);
        else snprintf(nm, sizeof nm, "%s%d", bmg_text(&common_bmg, 114, t, sizeof t), i);
        if (!me_row && net_race()) racer_name(i, nm, sizeof nm); /* the people by their names */
        text_fit(266, y + 7, 1, nm, me_row ? C_YEL : C_WHT, AL_LEFT, 0, 140);
        u32 e = g + (u32)(r * 8 + i) * 10;
        snprintf(t, sizeof t, "%u", bt ? rd8(e + 5) : rd16(e));
        text(456, y + 6, 1.5f, t, C_WHT, AL_RIGHT, 0);
    }
    static const Prompt p[] = {{B_CROSS, "NEXT"}};
    footer(p, 1);
}

static void screen_cup_result(void (*draw3d)(const Place *)) {
    u32 g = rd32(GP_STATE), cfg = rd32(RACE_CFG);
    background();
    bmg_scan(&common_bmg, 140, 6336, 0xBC67CDEEu);
    char t[48], hd[64];
    int cls = race_class();
    static const char *const cls_name[4] = {"50CC", "100CC", "150CC", "MIRROR"};
    snprintf(hd, sizeof hd, "%s", bmg_text(&common_bmg, 37 + (u32)last_cup, t, sizeof t));
    header(hd, cls >= 0 && cls < 4 ? cls_name[cls] : 0);
    if (!is_ram_ptr(g)) return;
    int r = gp_race_index();
    if (r < 0) r = 3;
    int me_st = rd8(g + (u32)(r * 8) * 10 + 2);
    stage();
    static const char *const suf[9] = {"", "ST", "ND", "RD", "TH", "TH", "TH", "TH", "TH"};
    snprintf(t, sizeof t, "%d%s", me_st, me_st >= 1 && me_st <= 8 ? suf[me_st] : "");
    text(102, 56, 3, t, C_YEL, AL_CENTER, 1);
    static const u32 trophy_col[3] = {RGB(0xFF, 0xD0, 0x30), RGB(0xD8, 0xE0, 0xF0), RGB(0xD8, 0x90, 0x50)};
    if (me_st >= 1 && me_st <= 3) {
        cups_load(); /* loaded in the menus: no file reads here once the cup screen has been seen */
        const Sprite *tr = last_cup >= 0 && last_cup < 8 ? &trophies[last_cup][me_st - 1] : 0;
        /* the cup's own trophy in its metal (R4): the art is 16 x 32, drawn twice its size (64 x 64 made it
         * twice as wide as tall: the player, "looks terrible") */
        if (tr && tr->tex) sprite_draw(tr, 102 - tr->cw, 84, 2 * tr->cw, 2 * tr->h);
        else disc(102, 116, 30, trophy_col[me_st - 1]);
        text(102, 154, 1.5f, me_st == 1 ? "GOLD TROPHY" : me_st == 2 ? "SILVER TROPHY" : "BRONZE TROPHY", C_WHT, AL_CENTER, 1);
        /* the rank the game gives the cup (G4): its Grand Prix record in the save (*(*0x0217A9E8)
         * + 0x404 + (class * 8 + cup) * 28: +0 used, +2 points, +3 rank 0..7 = E D C B A and one to
         * three stars, +4 trophy, +5 the cup's total time), written once the result is up */
        u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0;
        int cls = race_class();
        if (is_ram_ptr(sb) && cls >= 0 && cls < 4 && last_cup >= 0 && last_cup < 8) {
            u32 e = sb + 0x404 + (u32)(cls * 8 + last_cup) * 28;
            int rank = rd8(e + 3);
            if (rd8(e) && rank <= 7) {
                static const char *const letter[5] = {"E", "D", "C", "B", "A"};
                /* between the trophy's name and the player's face (nothing over it: audit) */
                /* the word and the letter in one font and size on one line (the letter in the title
                 * font sat higher than the word: seen on the Go) */
                if (rank >= 5 && rank_stars(102, 186, rank - 4, 1.25f)) { /* the game's RANK and stars */
                } else {
                    text(rank < 5 ? 98 : 74, 180, 1.5f, "RANK", C_DIM, AL_RIGHT, 0);
                    if (rank < 5) text(104, 180, 1.5f, letter[rank], C_YEL, AL_LEFT, 0);
                    else
                        if (!font_stars(86, 187, rank - 4, 18)) for (int k = 0; k < rank - 4; k++) star5(86 + k * 18, 187, 7, C_YEL);
                }
            }
        }
    } else {
        text(102, 130, 1.5f, "NO TROPHY", C_WHT, AL_CENTER, 1);
        text(102, 150, 1, "FINISH IN THE TOP THREE", C_DIM, AL_CENTER, 0);
        text(102, 166, 1, "TO WIN ONE", C_DIM, AL_CENTER, 0);
    }
    int me_ch = raced_char(cfg, 0);
    faces_load();
    if (me_ch >= 0 && (*face_of(me_ch)).tex) sprite_draw(&(*face_of(me_ch)), 86, 204, 32, 32);
    /* a new unlock: the game tells it on its bottom screen ("The Star Cup has been added...", "You
     * can now choose Daisy...", Result scene secret.bmg), so after the standings have been up 4 s
     * that screen takes the panel's place (audit X3) */
    static u32 since, seen;
    if (g_frame - seen > 2) since = g_frame;
    seen = g_frame;
    if (unlock_changed() && g_frame - since > 240) {
        /* the unlock bits (found on host runs with the bits set one by one): bytes +32/+33 the cups,
         * bit class + 0 Star, 4 Special, 8 Leaf, 12 Lightning (as cup_open reads them); byte +34 bit 0
         * Mirror, 1/2/3 three, seven, all karts per driver, 4 Dry Bones, 5 Daisy, 6 Waluigi, 7 R.O.B.
         * (secret.bmg's notices 0-11). Told on our own card; a change elsewhere keeps the game's screen */
        u32 sv = rd32(rd32(0x0217A9E8));
        int bits = 0, other = 0;
        for (u32 i = 0; i < 16; i++) {
            u8 d = (u8)(rd8(sv + 32 + i) ^ unlock_seen[i]);
            if (i < 3) bits |= d << (8 * i);
            else if (d) other = 1;
        }
        if (bits && !other) {
            static const char *const cup_name[4] = {"STAR CUP", "SPECIAL CUP", "LEAF CUP", "LIGHTNING CUP"};
            static const char *const gp_name[4] = {"NITRO GRAND PRIX", "NITRO GRAND PRIX", "RETRO GRAND PRIX", "RETRO GRAND PRIX"};
            static const char *const cls_txt[4] = {"50CC", "100CC", "150CC", "MIRROR"};
            /* the game's own notices, condensed (secret.bmg 4, 9-11, 5-8) */
            static const char *const b34[8][2] = {
                {"MIRROR CLASS", "ADDED TO THE RACING CLASSES"}, {"THREE KARTS", "NOW TO CHOOSE AMONG"},
                {"SEVEN KARTS", "NOW TO CHOOSE AMONG"}, {"ALL KARTS", "NOW TO CHOOSE AMONG"},
                {"DRY BONES", "NOW ON CHARACTER SELECTION"}, {"DAISY", "NOW ON CHARACTER SELECTION"},
                {"WALUIGI", "NOW ON CHARACTER SELECTION"}, {"R.O.B.", "NOW ON CHARACTER SELECTION"},
            };
            info_box(208, 38, 264, 210);
            frame_rect(208, 38, 264, 210, 1, C_EDGE);
            text(340, 58, 2, (bits & 0xFFFF) && !(bits >> 16) ? "NEW CUP!" : "UNLOCKED!", C_YEL, AL_CENTER, 1);
            /* each unlock: its mark (the cup's, the new driver's face) above its two lines; one alone
             * large in the middle, several as rows */
            static const signed char cup_of[4] = {2, 3, 6, 7}; /* Star, Special, Leaf, Lightning */
            int n_un = 0;
            for (int b = 0; b < 24; b++) n_un += (bits >> b) & 1;
            cups_load();
            faces_load();
            int row = 0;
            for (int b = 0; b < 24 && row < 3; b++)
                if (bits & (1 << b)) {
                    char t[48];
                    const char *a1, *a2 = t;
                    const Sprite *icon = 0;
                    if (b < 16) {
                        a1 = cup_name[b / 4];
                        snprintf(t, sizeof t, "ADDED TO THE %s, %s", gp_name[b / 4], cls_txt[b % 4]); /* "...in this engine class" */
                        icon = &cup_marks[cup_of[b / 4]];
                    } else {
                        a1 = b34[b - 16][0], a2 = b34[b - 16][1];
                        /* the new drivers' faces: bits 4-7 of +34 are character ids 8-11 (Dry Bones, Daisy,
                         * Waluigi, R.O.B.: read from the race setup after choosing each on host runs) */
                        if (b >= 20) icon = &faces[8 + (b - 20)];
                    }
                    if (n_un == 1) {
                        if (icon && icon->tex) sprite_draw(icon, 308, 88, 64, 64);
                        text(340, 164, 2, a1, C_WHT, AL_CENTER, 1);
                        text(340, 190, 1, a2, C_DIM, AL_CENTER, 0);
                    } else {
                        float y = 86 + row * 54;
                        if (icon && icon->tex) sprite_draw(icon, 220, y, 40, 40);
                        text(268, y + 6, 1.5f, a1, C_WHT, AL_LEFT, 1);
                        text(268, y + 26, 1, a2, C_DIM, AL_LEFT, 0);
                    }
                    row++;
                }
            static const Prompt pn[] = {{B_CROSS, "NEXT"}};
            footer(pn, 1);
            return;
        }
        int main_top = IO16(0x304) & 0x8000;
        const Place pb = DS_BOX; /* the DS screen at one scale: it filled 264 x 194, 3% wider than tall */
        rrect(204, 42, 272, 202, 6, C_EDGE, C_EDGE);
        sceGuScissor(208, 46, 264, 194);
        bg_ge_draw(main_top ? 1 : 0, &pb, main_top ? 0 : draw3d);
        sceGuScissor(0, 0, 480, 272);
        static const Prompt pn[] = {{B_CROSS, "NEXT"}};
        footer(pn, 1);
        return;
    }
    info_box(208, 38, 264, 210);
    int order[8], n = 0;
    for (int st = 1; st <= 8; st++)
        for (int i = 0; i < 8; i++)
            if (rd8(g + (u32)(r * 8 + i) * 10 + 2) == st && n < 8) order[n++] = i;
    for (int row = 0; row < n; row++) {
        int i = order[row], me = i == 0;
        float y = 44 + row * 25;
        tile(214, y, 252, 22, me); /* the game's bar, lit for the player */
        snprintf(t, sizeof t, "%d", row + 1);
        if (!big_number(228, y + 3, 16, t, row < 3 ? C_YEL : C_WHT, C_DEEP, AL_CENTER)) text(228, y + 4, 2, t, row < 3 ? C_YEL : C_WHT, AL_CENTER, 1); /* the place, bold and as tall as the bar allows */
        int ch = raced_char(cfg, i);
        small_face(252, y + 11, 8, ch, 0);
        char nm[48];
        (void)nm; /* the same short names as the race results and the standings (audit G6) */
        text(266, y + 7, 1, ch >= 0 && ch <= 12 ? (ch == 1 ? "D. KONG" : char_name[ch]) : "", me ? C_YEL : C_WHT, AL_LEFT, 0);
        u32 e = g + (u32)(r * 8 + i) * 10;
        snprintf(t, sizeof t, "%u", rd16(e));
        text(456, y + 6, 1.5f, t, C_WHT, AL_RIGHT, 0);
    }
    static const Prompt p[] = {{B_CROSS, "NEXT"}};
    footer(p, 1);
}

/* 02: main menu (title scene 0). Cursor at +0x54 of the menu's object (pointer at 0x0217B320):
 * 0 single player, 1 multiplayer, 2 Nintendo WFC, 3 options, 4 records; laid out as on the DS
 * (three rows, then two side by side) so the D-pad moves the same way. */
#define MAIN_MENU 0x0217B320u

/* the save in RAM (*(*0x0217A9E8)) holds data: it starts "MKDSSV10" once a first run has been through
 * (a new save is all zeros until the name questions are answered) */
static int save_played(void) {
    u32 p = rd32(0x0217A9E8), s = is_ram_ptr(p) ? rd32(p) : 0;
    return is_ram_ptr(s) && rd32(s) == 0x53444B4Du; /* "MKDS" */
}

static int main_menu_cursor(void) {
    /* The title's "touch to start" shares the object; the menu's button list (0x0217D498) exists
     * only once the buttons are up (seen by diffing the title against the menu). It is briefly
     * cleared while the menu redraws, so once up the menu stays until the title scene ends. */
    static int up;
    static u32 since; /* the frame the button list came: a first-run start passes through the menu
                         for a few frames on its way to the name questions (audit A23); counted in
                         frames, not calls (this runs several times a frame) */
    u32 o = rd32(MAIN_MENU);
    if (ui_scene() != 0 || !is_ram_ptr(o) || (s16)rd16(SCENE_IDS + 4) == 11) up = 0, since = 0;
    else if (is_ram_ptr(rd32(0x0217D498))) {
        if (!since) since = g_frame;
        if (g_frame - since >= 20) up = 1;
    } else if (save_played()) up = 1; /* a played save: the game skips "touch to start" and its menu is
                                       * up from the first title frame, with no button list (U9) */
    if (!up) return -1;
    int c = (int)rd32(o + 0x54);
    return c >= 0 && c <= 4 ? c : -1;
}

/* Multiplayer and Nintendo WFC need the DS wireless code, which is not part of the port (choosing
 * them ends in a call to code that was never recompiled): the cursor skips them and × does
 * nothing there. */
static void wireless_skip(void) {
    /* records: Friends is the DS Wi-Fi roster, passed over */
    u32 rec = ui_scene() == 8 ? rd32(0x021A9BD0) : 0;
    if (is_ram_ptr(rec) && rd16(rec + 0x40) == 2) wr16(rec + 0x40, 0);
    /* the time trials menu's ghost exchange (DS wireless): the cursor stays on time trials */
    u32 tt = ui_scene() == 1 && ui_menu_screen() == 20 ? rd32(0x021A9BC0) : 0;
    if (is_ram_ptr(tt) && rd16(tt + 0x28) != 0) wr16(tt + 0x28, 0);
    /* settings: Locate Friend (Nintendo WFC) is passed over */
    static u32 opt_obj; /* the options object, kept while its pointer is cleared (a page between) */
    u32 o = ui_scene() == 7 ? rd32(0x021A9BB4) : 0;
    if (ui_scene() != 7) opt_obj = 0; /* the last visit's is freed memory */
    if (is_ram_ptr(o)) opt_obj = o;
    /* EDIT and EMBLEM reuse the options object's memory: never written while they are up */
    int edit_up = is_ram_ptr(rd32(0x021A9BCC)) || is_ram_ptr(rd32(0x021A9BDC));
    if (ui_scene() == 7 && !edit_up && !is_ram_ptr(o) && is_ram_ptr(opt_obj) && rd32(opt_obj) == 2) {
        static u32 prev_row;
        u32 row = rd32(opt_obj + 8);
        if (row == 1) wr32(opt_obj + 8, prev_row == 0 ? 2 : 0), row = rd32(opt_obj + 8);
        prev_row = row;
    }
}

/* multiplayer works when net.prx is next to the EBOOT (runtime/psp/net_psp.c) */
int plat_net_available(void);
static int skipped(int c) { return c == 2 || (c == 1 && !plat_net_available()); }

static int menu_back_to = -1; /* back from Options (3) or Records (4): the main menu's cursor goes there */
static void main_menu_skip(void) {
    wireless_skip();
    static int prev = 0, last_sc = -1;
    int sc = ui_scene();
    if (last_sc == 7 && sc == 0) menu_back_to = 3;
    if (last_sc == 8 && sc == 0) menu_back_to = 4;
    if (sc != 0 && sc != 7 && sc != 8) menu_back_to = -1;
    last_sc = sc;
    int c = main_menu_cursor();
    if (c < 0) return;
    if (menu_back_to >= 0) { /* once, as the menu comes back: on the entry the player left (the game puts it on SINGLE PLAYER) */
        wr32(rd32(MAIN_MENU) + 0x54, (u32)menu_back_to);
        c = menu_back_to, menu_back_to = -1;
    }
    if (skipped(c)) {
        /* down from the entry above: records; up from below: the entry above (multiplayer when the
         * port has it, else single player) */
        int above = plat_net_available() ? 1 : 0;
        int to = prev <= above ? 4 : above;
        wr32(rd32(MAIN_MENU) + 0x54, (u32)to);
        c = to;
    }
    prev = c;
}

static void settings_change(int row, int d);
static void settings_closed(void);
static int snd_saving, snd_on_page, snd_mode_open;
static u32 snd_at;
static int sound_mode(void);
static u32 snd_save_keys(u32 opt);
static void sound_step(int row, int d);
static void sound_page(void);
static void settings_page(void);
static u32 mp_keys(int cursor, u32 edge, u32 k);
static void vs_page(void);
static void vs_items_step(int d);
extern int g_race_no_rubber __attribute__((weak)); /* runtime/src/race_rules.c: the CPUs' rubber band off */
extern int g_race_no_items __attribute__((weak));  /* runtime/src/race_rules.c: item boxes give nothing (no roulette) */
/* a multiplayer session (the net layer, builds with it): every console then simulates every kart from
 * shared inputs, so our VS RACES options must not differ between them; they all act as the game's */
int wm_session_active(void) __attribute__((weak));
int net_ready(void) __attribute__((weak));
static int multiplayer_on(void) {
    return (wm_session_active && wm_session_active()) || (net_ready && net_ready());
}
static u32 filter_in; /* test runs: the keys before the filter */
static u32 ui_filter_keys2(u32 k);
/* The nickname with the PSP's own keyboard (the system OSK) in place of the game's DS keyboard: when
 * the game's keyboard comes up (scene 14) the OSK opens with the name in it; its text (10 letters at
 * most, letters, digits and signs the game's keyboard has) goes into the game's keyboard field
 * (*0x0217D3E0 + 0x44, UTF-16; host runs) and OK is pressed for the player, so the game asks its own
 * "Is this OK?" and saves as always. Cancelled: the game's CANCEL is pressed. ui_osk_frame runs at
 * the end of each frame (main.c, after the GE list), where the utility draws over the picture. */
static int osk_state; /* 0 none, 1 open, 2 closing, 3 done (answer pending), 4 handled for this visit */
static int osk_failed; /* the utility did not start: the game's own keyboard, enlarged, this visit */
static int osk_q_seen, osk_q_off; /* the game's question was up / frames since it went (NO) */
static u16 osk_desc[40], osk_in[12], osk_out[12];
static SceUtilityOskData osk_data;
static SceUtilityOskParams osk_params;
static u32 osk_seq_at;
static int osk_tries;
static int osk_seq; /* 0 none, 1 OK (START, A), 2 CANCEL (START, right, A) */
static void osk_ascii(u16 *d, const char *s, int n) {
    int i = 0;
    for (; s[i] && i < n - 1; i++) d[i] = (u8)s[i];
    d[i] = 0;
}
static void osk_open(const char *hint) {
    u32 kb = rd32(0x0217D3E0);
    memset(osk_in, 0, sizeof osk_in);
    for (int i = 0; is_ram_ptr(kb) && i < 10; i++) osk_in[i] = (u16)rd16(kb + 0x44 + (u32)i * 2);
    u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0; /* the game's keyboard starts empty: the saved name */
    for (int i = 0, empty = !osk_in[0]; empty && is_ram_ptr(sb) && i < 10; i++) osk_in[i] = (u16)rd16(sb + 0x0C + (u32)i * 2);
    osk_ascii(osk_desc, hint, 40);
    memset(&osk_data, 0, sizeof osk_data);
    osk_data.language = PSP_UTILITY_OSK_LANGUAGE_DEFAULT;
    osk_data.inputtype = PSP_UTILITY_OSK_INPUTTYPE_ALL;
    osk_data.lines = 1;
    osk_data.desc = osk_desc;
    osk_data.intext = osk_in;
    osk_data.outtextlength = 11;
    osk_data.outtextlimit = 10;
    osk_data.outtext = osk_out;
    memset(&osk_params, 0, sizeof osk_params);
    osk_params.base.size = sizeof osk_params;
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &osk_params.base.language);
    sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_BUTTON_SWAP, &osk_params.base.buttonSwap); /* the console's ○/× */
    osk_params.base.graphicsThread = 17, osk_params.base.accessThread = 19;
    osk_params.base.fontThread = 18, osk_params.base.soundThread = 16;
    osk_params.datacount = 1;
    osk_params.data = &osk_data;
    if (sceUtilityOskInitStart(&osk_params) >= 0) osk_state = 1;
    else osk_state = 4, osk_failed = 1; /* no OSK: the game's own keyboard stays */
}
/* the answer is taken as soon as the player finishes (QUIT: the text is in osk_out once the
 * shutdown starts), and the game is given it at once; the utility's own shutdown (its fade) runs on
 * meanwhile (osk_closing): waiting for it first left ~1.3 s of empty screen before the question */
static int osk_closing;
static const char *osk_hint; /* the next opening's header, when not the usual one */
int ui_osk_active(void) { return osk_state == 1 || osk_closing; }
int ui_osk_frame(void) {
    if (osk_state != 1 && !osk_closing) return 0;
    switch (sceUtilityOskGetStatus()) {
    case PSP_UTILITY_DIALOG_VISIBLE: sceUtilityOskUpdate(1); break;
    case PSP_UTILITY_DIALOG_QUIT:
        if (osk_state == 1) sceUtilityOskShutdownStart(), osk_state = 3, osk_closing = 1;
        break;
    case PSP_UTILITY_DIALOG_NONE: osk_closing = 0; break;
    default: break;
    }
    return 1;
}
/* the game keyboard's question ("During races NAME will appear on-screen. Is this OK?") or its
 * "registered" message is up: its object's word at +0xB4C (0 while the keys are up; host runs) */
static int kb_question(void) {
    u32 kb = rd32(0x0217D3E0);
    return is_ram_ptr(kb) && rd32(kb + 0xB4C) == 1;
}
static int osk_name_ok(const u16 *t) {
    int n = 0;
    for (; n < 10 && t[n]; n++)
        if (t[n] < 0x20 || t[n] > 0x7E || t[n] == '\\' || t[n] == '`' || t[n] == '|' || t[n] == '~') return 0;
    return n > 0;
}
/* the keys while the OSK is up or its answer is given to the game; 0xFFFFFFFF: not ours */
static u32 osk_keys(int sc) {
    if (sc != 14) {
        if (osk_state == 4 || osk_state == 3) osk_state = 0;
        osk_seq = osk_failed = osk_q_seen = osk_q_off = osk_tries = 0;
        return 0xFFFFFFFFu;
    }
    if (osk_seq) { /* START (to OK), [right (to CANCEL)], A; never into the game's question: once it
                    * is up the presses stop and the player answers it */
        u32 t = g_frame - osk_seq_at;
        if (kb_question() && t >= 4) {
            plat_log("osk: question up at +%u, presses stop\n", t);
            osk_seq = 0, osk_state = 4, osk_tries = 0;
            return 0;
        }
        if (t < 4) return 8;
        if (osk_seq == 2 && t >= 10 && t < 14) return 0x10;
        u32 a = osk_seq == 2 ? 20 : 8;
        if (t >= a && t < a + 4) return 1;
        if (t > a + 60) { /* the game took no notice (its keyboard still coming in: a menu walk, 24.12.2026, ended on
                           * our empty screen for good): again, START finds OK from wherever its cursor is */
            if (++osk_tries < 6) osk_seq_at = g_frame;
            else osk_seq = 0, osk_state = 4, osk_failed = 1; /* the game's own keyboard, seen */
        }
        return 0;
    }
    if (kb_question()) { /* the game's question or message: its own keys */
        osk_q_seen = 1, osk_q_off = 0;
        return 0xFFFFFFFFu;
    }
    if (osk_q_seen && osk_state == 4 && !osk_failed) {
        /* NO on "Is this OK?": the game is back on its keyboard (the question stays up through YES
         * and its message until the scene changes, host runs), so the system keyboard opens again
         * with the name just typed, as the DS goes back to editing */
        if (++osk_q_off < 10) return 0;
        osk_q_seen = 0, osk_state = 0;
    }
    if (osk_state == 0 && osk_closing) return 0; /* the last one still shutting down */
    if (osk_state == 0) {
#ifdef UI_MONKEY /* the system keyboard reads the real pad: here it is answered at once, a new name and CANCEL in turn */
        static int turn;
        memset(osk_in, 0, sizeof osk_in), memset(osk_out, 0, sizeof osk_out);
        osk_data.result = turn++ & 1 ? PSP_UTILITY_OSK_RESULT_CANCELLED : PSP_UTILITY_OSK_RESULT_CHANGED;
        osk_ascii(osk_out, turn & 2 ? "WALKER" : "RUNNER", 12), osk_state = 3;
        return 0;
#endif
        osk_open(osk_hint ? osk_hint : "NICKNAME, UP TO 10 LETTERS");
        osk_hint = 0;
        return 0;
    }
    if (osk_state == 1 || osk_state == 2) return 0;
    if (osk_state == 3) {
        int same = 1; /* finished with the name as it was (or emptied): no change, back as CANCEL */
        for (int i = 0; i < 11; i++) {
            if (osk_out[i] != osk_in[i]) { same = 0; break; }
            if (!osk_in[i]) break;
        }
        if (osk_data.result == PSP_UTILITY_OSK_RESULT_CANCELLED || same || !osk_out[0]) {
            osk_seq = 2, osk_seq_at = g_frame;
        } else if (!osk_name_ok(osk_out)) {
            osk_hint = "LETTERS, NUMBERS AND SIGNS, UP TO 10", osk_state = 0; /* opens once the last one is down */
        } else {
            u32 kb = rd32(0x0217D3E0), st = rd32(0x0217B314) + 0x38;
            int n = 0;
            while (n < 10 && osk_out[n]) n++;
            if (is_ram_ptr(kb))
                for (int i = 0; i < 11; i++) wr16(kb + 0x44 + (u32)i * 2, i < n ? osk_out[i] : 0);
            /* the keyboard's own string, which OK takes (the field above only shows it): text at +8,
             * 12 / length / last index / 10 at +0xC..+0x12 (only when it looks like that) */
            if (is_ram_ptr(st) && rd32(st + 8) == st + 0x50 && rd16(st + 0x12) == 10) {
                for (int i = 0; i < 11; i++) wr16(st + 0x50 + (u32)i * 2, i < n ? osk_out[i] : 0);
                wr16(st + 0xE, (u16)n);
                wr16(st + 0x10, (u16)(n - 1));
            }
            osk_seq = 1, osk_seq_at = g_frame;
        }
        plat_log("osk: result %d, %s\n", (int)osk_data.result, osk_seq == 1 ? "OK" : osk_seq == 2 ? "CANCEL" : "again");
        return 0;
    }
    return 0xFFFFFFFFu; /* handled: back on the game's keyboard (after NO), it stays */
}

/* Auto gas (off unless the player turns it on: CONTROLS & DISPLAY, or △ on kart select): in a race
 * that is running (its clock past 0, so the start count and its boost are the player's own), not
 * paused (the race's 2D screens down) and not over, the game is given A (gas) unless B (brake) is
 * held: with B the gas lets go, as in the original, where the two do not work together, and B held
 * still backs the kart up. Only the keys change; the kart drives as with A held. */
static int autogas_now(void) {
    if (!cfg_autogas() || ui_scene() != 2 || !g_2d_obj_only || race_over()) return 0;
    u32 res = rd32(RESULTS);
    return is_ram_ptr(res) && rd32(res + 8) != 0;
}
static u32 ui_filter_keys1(u32 k);
/* The keys are read more than once a frame (the ARM7's vblank for X/Y, every KEYINPUT read of the
 * game), while the filters keep state per press and count frames: they run once a frame and every
 * read in that frame gets their answer (a TT menu down was taken as several presses) */
static int filter_gap; /* the filters were not run for a while (a load, a system dialog, a test hook): their
                        * per-press state is from before and starts over */
u32 ui_filter_keys(u32 k) {
    static u32 at = ~0u, out;
    if (g_frame != at) { /* once a frame (the keys are latched per frame; the filters keep edge state) */
        filter_gap = g_frame - at > 2;
        at = g_frame, out = ui_filter_keys1(k);
        filter_gap = 0;
    }
    return out;
}
/* A random course (CTGP's, PLAYER_NEEDS 1a no. 7): SELECT on the time trials or VS cup screen picks
 * an open cup and one of its courses; the game's own cursor is walked there by its keys (one press
 * every 10 frames: right/left/down/up, × into the course list, × on the course) and stops on our
 * START THIS COURSE? card, so the player still starts it, or ○ backs out. Any ○ meanwhile stops the
 * walk; so does a screen it did not expect or 40 presses without arriving. */
static int rnd_stage, rnd_cup, rnd_course, rnd_presses, rnd_jump, rnd_jump_vs, rnd_more;
static int cup_step(int from, int n) { /* n open cups on from cup from (back when n < 0), round the eight */
    int c = from, d = n < 0 ? -1 : 1;
    for (int m = n < 0 ? -n : n; m > 0; m--)
        for (int i = 1; i < 8; i++)
            if (cup_open((c + d * i) & 7)) {
                c = (c + d * i) & 7;
                break;
            }
    return c;
}
static u32 rnd_key, rnd_since, rnd_x_at;
static u32 random_course_keys(u32 k) {
    static u32 prev, seed = 0x2545F491u;
    u32 e = k & ~prev;
    prev = k;
    int scr = ui_scene() == 1 ? ui_menu_screen() : -1;
    int cup_scr = scr == 23 || scr == 11, list_scr = scr == 25 || scr == 12 || scr == 13, arena_scr = scr == 17;
    static int scr_was;
    static u32 scr_at;
    if (scr != scr_was) scr_was = scr, scr_at = g_frame;
    /* L/R on a course list: the cup before or after it (the open ones, round the eight), by the same
     * walk: ○ to the cups, the game's cursor there, ×; the list comes up with the player's turn */
    if (!rnd_stage && list_scr && (e & 0x300) && !confirm_scr && !multiplayer_on()) {
        rnd_jump = e & 0x100 ? 1 : -1, rnd_jump_vs = scr != 25, rnd_stage = 5, rnd_presses = 0, rnd_since = g_frame, rnd_key = 0;
        rnd_more = 0;
        return k & ~0x300u;
    }
    if (rnd_stage && rnd_jump && (e & 0x300)) rnd_more += e & 0x100 ? 1 : -1; /* more presses on the way: more cups */
    if (!rnd_stage && arena_scr && (e & 4) && !confirm_scr && !multiplayer_on()) { /* battle: a random arena of the six */
        seed = seed * 1103515245u + 12345u + g_frame;
        rnd_course = (int)((seed >> 16) % 6u);
        rnd_stage = 4, rnd_presses = 0, rnd_since = g_frame, rnd_key = 0;
        return k & ~4u;
    }
    if (!rnd_stage) {
        if (!cup_scr || !(e & 4) || cup_chosen || multiplayer_on()) return k; /* multiplayer: the net layer's course pick */
        int open[8], n = 0;
        for (int c = 0; c < 8; c++)
            if (cup_open(c)) open[n++] = c;
        if (!n) return k;
        seed = seed * 1103515245u + 12345u + g_frame;
        rnd_cup = open[(seed >> 16) % (u32)n], rnd_course = (int)((seed >> 8) & 3);
        rnd_stage = 1, rnd_presses = 0, rnd_since = g_frame, rnd_key = 0;
        return k & ~4u;
    }
    if ((e & 2) || rnd_presses > 40 || (!cup_scr && !list_scr && !arena_scr && g_frame - rnd_since > 120)) { /* ○, or lost */
        static u32 fell_at;
        if (rnd_jump && cup_scr && !(e & 2) && g_frame - fell_at > 600) { /* L/R's walk lost on the cups: into the
                                                                            * cup under the cursor, once */
            u32 o = select_obj(0x0217D340);
            int cur = o ? (int)rd16(o + 0x44) : -1;
            if (cur >= 0 && cur < 8 && cup_open(cur)) {
                fell_at = g_frame, rnd_cup = last_cup = cur, rnd_stage = 2, rnd_presses = 0, rnd_x_at = g_frame - 41;
                return 0;
            }
        }
        rnd_stage = rnd_jump = 0;
        return k & ~4u;
    }
    if (cup_scr || list_scr || arena_scr) rnd_since = g_frame;
    if (g_frame - scr_at < 24) return 0; /* a screen just come: the game doesn't listen yet (press_hold) */
    u32 t = g_frame % 10;
    if (t >= 3) return 0; /* between presses: nothing held */
    if (t == 0) { /* the next press, from where the game's cursor is now */
        rnd_key = 0;
        if (rnd_stage == 5 && list_scr) rnd_key = 2; /* L/R: back to the cups */
        else if (rnd_stage == 5 && cup_scr) {
            u32 o = select_obj(0x0217D340);
            int cur = o ? (int)rd16(o + 0x44) : -1;
            if (cur < 0 || cur > 7) return 0;
            rnd_cup = cup_step(cur, rnd_jump + rnd_more), rnd_more = 0, rnd_stage = 1; /* one cup open: back into it */
            last_cup = rnd_cup; /* our list (covering the cup screen meanwhile) shows the new cup at once */
            return 0;
        } else if (rnd_stage == 2 && rnd_jump && list_scr) {
            if (rnd_more) { /* pressed again once the × was given: on from this cup */
                rnd_jump = rnd_more, rnd_more = 0, rnd_stage = 5, rnd_presses = 0;
                return 0;
            }
            rnd_stage = rnd_jump = 0; /* the cup's list: the player's turn */
            return 0;
        } else if (rnd_stage == 2 && cup_scr && g_frame - rnd_x_at > 40) rnd_key = 1, rnd_x_at = g_frame; /* the × into the list was not taken: again */
        else if (rnd_stage == 1 && cup_scr) {
            if (rnd_jump && rnd_more) rnd_cup = last_cup = cup_step(rnd_cup, rnd_more), rnd_more = 0;
            u32 o = select_obj(0x0217D340);
            int cur = o ? (int)rd16(o + 0x44) : -1;
            if (cur < 0 || cur > 7) return 0;
            if (cur == rnd_cup) rnd_key = 1, rnd_stage = 2, rnd_x_at = g_frame;
            else if (cur / 4 != rnd_cup / 4) rnd_key = cur / 4 < rnd_cup / 4 ? 0x80 : 0x40;
            else rnd_key = cur % 4 < rnd_cup % 4 ? 0x10 : 0x20;
        } else if (rnd_stage == 2 && list_scr) {
            u32 o = select_obj(0x0217D344);
            int cur = o ? (int)rd16(o + 0x50) : -1;
            if (cur < 0 || cur > 4) return 0;
            if (cur == rnd_course) rnd_key = 1, rnd_stage = 3;
            else rnd_key = cur < rnd_course ? 0x80 : 0x40;
        } else if (rnd_stage == 4 && arena_scr) { /* the arena list (+8 of *0x021A9BD8): down/up to it, × */
            u32 o = select_obj(0x021A9BD8);
            int cur = o ? (int)rd32(o + 8) : -1;
            if (cur < 0 || cur > 5) return 0;
            if (cur == rnd_course) rnd_key = 1, rnd_stage = 3;
            else rnd_key = cur < rnd_course ? 0x80 : 0x40;
        } else if (rnd_stage == 3) {
            rnd_stage = 0; /* the card is up: the player's turn */
            return 0;
        }
        if (rnd_key) rnd_presses++;
    }
    return rnd_key;
}

/* Time trials' quick restart (PLAYER_NEEDS 1b, quick restart): SELECT on the pause is its RETRY at
 * once: the game's own cursor is walked down to RETRY (id 3 in the pause's 0 3 4 5 9, common BMG 103)
 * and pressed, one key every 8 frames. SELECT itself never reaches the game (it ignores it there) nor
 * the map (ui_race_input skips SELECT over a menu). */
static int tt_retry_offered(void) {
    if (ui_scene() != 2 || last_mode != 1 || race_over() || g_frame - race_menu_at > 2 || quit_ask) return 0;
    u32 ids[8];
    int sel, n = race_menu_items(ids, &sel);
    for (int i = 0; i < n; i++)
        if (ids[i] == 3) return race_menu_index == 0;
    return 0;
}
static u32 tt_retry_keys(u32 k) {
    static u32 prev;
    static int walking, presses;
    u32 e = k & ~prev;
    prev = k;
    tt_retry_walking = 0;
    if (!tt_retry_offered()) return walking = 0, k;
    if (!walking && (e & 4)) walking = 1, presses = 0;
    if (!walking) return k & ~4u;
    if ((e & 2) || presses > 8) return walking = 0, 0; /* ○: the pause as it was */
    u32 t = g_frame % 8;
    if (t >= 3) return 0;
    u32 ids[8];
    int sel;
    race_menu_items(ids, &sel);
    if (t == 0) presses++;
    tt_retry_walking = 1;
    return sel == 3 ? 1u : 0x80u; /* down to RETRY, then × */
}

/* Shy Guy for one player (Options, RACES: SHY GUY; PLAYER_NEEDS 1a no. 3). The menus have no model of
 * him, so the game never shows him: his tile is ours, beside Toad's in the driver screen's middle row,
 * the game's cursor staying on Toad. × on him picks Toad in the game and its kart select is stepped
 * through with ×, under our driver screen (the stand-in is never seen); he has one kart, the
 * standard one (kart id 36: the game's kart model table ends there), as in the original's Download
 * Play. From the cup screen on (cup, rules, course, ghost) and through the races the menus' state has
 * racer 0 as him (character 12, kart 36, *0x02174DFC +0/+4); any screen before that has Toad back.
 * ○ that lands in the stand-in's kart select is stepped back out the same way. Not in battle or
 * multiplayer. Host: his Time Trials record and Grand Prix trophy save and show in the game's Records. */
/* sg_dir: 1 stepping forward through the kart select, -1 back */
static u32 sg_saved_ch = 0xFFFFFFFFu, sg_saved_kart;
static u32 sg_stand_ch = 2, sg_stand_kart = 6; /* the stand-in as last seen in the menus' state (Toad, his standard kart) */
#define MENU_RACERS 0x02174DFCu
static int sg_allowed(void) { /* Grand Prix, time trials, VS only (not battle nor missions), not in multiplayer */
    return cfg_shyguy() && !multiplayer_on() && (last_mode == 0 || last_mode == 1 || last_mode == 2);
}
static int sg_driver_scr(int s) { return s == 5 || s == 8 || s == 15 || s == 21; }
static int sg_kart_scr(int s) { return s == 6 || s == 9 || s == 22; }
static int sg_covering(void) { /* our driver screen stands in for the game's kart select */
    int scr = ui_scene() == 1 ? ui_menu_screen() : -1;
    return sg_chosen && sg_kart_scr(scr);
}
static void sg_restore(void) { /* the stand-in back in the menus' state, at once */
    u32 m = rd32(MENU_RACERS);
    if (is_ram_ptr(m) && sg_saved_ch != 0xFFFFFFFFu && rd32(m) == 12) wr32(m, sg_saved_ch), wr32(m + 4, sg_saved_kart);
    /* and wherever else the race left him as racer 0, which the next menu screen may take its driver
     * from: the race setup (+0x68 character, +0x6C kart) and the kart select's state (+0x24, +0x28) */
    u32 ch = sg_stand_ch, kt = sg_stand_kart;
    u32 c = rd32(RACE_CFG), ks = rd32(0x0217ACE8u);
    if (is_ram_ptr(c) && rd32(c + 0x68) == 12) wr32(c + 0x68, ch), wr32(c + 0x6C, kt);
    /* the race setup's own player (+0x250 character, +0x254 kart), which CHANGE DRIVER's driver screen and
     * kart select take him back from: left as 12 and 36, the driver screen showed no driver and, after
     * a move and ×, its kart select hung (audit of 22.10; RAM after his race against Toad's: the only
     * place left with his numbers) */
    if (is_ram_ptr(c) && rd32(c + 0x250) == 12) wr32(c + 0x250, ch), wr32(c + 0x254, kt);
    if (is_ram_ptr(ks) && rd32(ks + 0x24) == 12) wr32(ks + 0x24, ch), wr32(ks + 0x28, kt);
    sg_saved_ch = 0xFFFFFFFFu;
}
static void sg_menu_state(void) { /* each frame: him in the menus' state past the kart select, Toad before */
    if (!SHYGUY_OFFERED) return;
    u32 m = rd32(MENU_RACERS);
    int sc = ui_scene(), scr = sc == 1 ? ui_menu_screen() : -1;
    /* a race's menu decided on CHANGE DRIVER (5) or QUIT (9): the race menu manager's +0xC is 1 and
     * +0x24 the item once the game takes the × (host: some 10 frames after it, 25 before the scene
     * changes), so the stand-in goes back then, before the menus' next screen loads its models. On
     * the game's decision, never on our reading of the ×: a × the game did not take had put him back
     * and the race went on with the models of him and the stand-in's number (audit, t12: a crash) */
    if (lay_on > 0) { /* test runs: the race menu, the game's decision and who racer 0 is, on every change */
        u32 pm = sc == 2 ? rd32(RACE_MENU) : 0, rc = rd32(RACE_CFG);
        u32 t[10] = {(u32)sc, (u32)scr, is_ram_ptr(pm) ? rd32(pm) : 0xEE, is_ram_ptr(pm) ? rd32(pm + 8) : 0xEE,
                     is_ram_ptr(pm) ? rd32(pm + 0x28) : 0xEE, is_ram_ptr(pm) ? rd32(pm + 0xC) : 0xEE,
                     is_ram_ptr(pm) ? rd32(pm + 0x24) : 0xEE, is_ram_ptr(rc) ? rd32(rc + 0x68) : 0xEE,
                     is_ram_ptr(m) ? rd32(m) : 0xEE, (u32)(sg_chosen | sg_hover << 1 | (sg_dir & 3) << 2)};
        static u32 lt[10];
        if (memcmp(t, lt, sizeof t)) {
            memcpy(lt, t, sizeof t);
            plat_log("SGLOG %u keys %x sc %u scr %d pm0 %x shown %x sel %x dec %x id %x cfg68 %x menu0 %x sg %x\n", g_frame, filter_in, t[0], (int)t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9]);
        }
    }
    if (sg_fix_ks && sc == 1 && sg_driver_scr(scr)) { /* CHANGE DRIVER from his race: the kart select state the
        * menus made has no driver (-1) and his kart 36, which the menus' kart table does not have (after a
        * move and × its kart select hung, audit of 22.10); the driver under the game's cursor and the
        * stand-in's kart, as after the stand-in's own race */
        u32 ks = rd32(0x0217ACE8u);
        int cur = driver_cursor();
        if (is_ram_ptr(ks) && cur >= 0) { /* every frame of the driver screen (the menus set the kart late) */
            u32 d = rd32(ks + 0x24), kt = rd32(ks + 0x28);
            if (d == 12 || d == 0xFFFFFFFFu) wr32(ks + 0x24, cur < 8 ? (u32)driver_slot_id[cur] : sg_stand_ch);
            if (kt == 36) wr32(ks + 0x28, sg_stand_kart != 36 ? sg_stand_kart : 7);
            if (d == 12 || d == 0xFFFFFFFFu || kt == 36)
                plat_log("shy guy: kart select state after his race: driver %d kart %d -> %d %d (cursor %d)\n", (int)d,
                         (int)kt, (int)rd32(ks + 0x24), (int)rd32(ks + 0x28), cur);
        }
    }
    if (sg_fix_ks && sc == 1 && scr >= 0 && !sg_driver_scr(scr)) sg_fix_ks = 0; /* (left the driver screen) */
    if (sg_chosen && sc == 2) {
        u32 pm = rd32(RACE_MENU);
        if (is_ram_ptr(pm) && rd32(pm + 0xC) == 1) {
            u32 id = rd32(pm + 0x24);
            if (id == 5 || id == 9) sg_restore(), sg_chosen = 0, sg_hover = 0, sg_relight = sg_fix_ks = id == 5;
        }
    }
    /* past the kart select: the cup screens (7 Grand Prix, 23 time trials, 11 VS), VS's rules (10), the
     * course lists (25, 12, 13), the ghost (26), and the race scene; no other menu screen ever has him
     * (they may load the menus' models, which have none of him: a test hook that left him there hung) */
    int past = sg_chosen && (sc == 2 || (sc == 1 && (scr == 7 || scr == 23 || scr == 11 || scr == 10 || scr == 25 || scr == 12 || scr == 13 || scr == 26)));
    if (!is_ram_ptr(m)) return;
    if (past && sg_dir >= 0) { /* (not while a ○ is taking the menus back toward the kart select) */
        /* the stand-in as the menus have him, read in the menus only: the time trials' screens 24 and 29
         * between the course list and the race put him back (not past), and read again in the race the
         * freed state gave garbage (0x38 and 0x24212240), which CHANGE DRIVER then wrote into the race
         * setup: the menus came with no driver and a kart they lack, and the kart select hung (audit of
         * 22.10, his log: the stand-in read at the race's first frame) */
        if (sg_saved_ch == 0xFFFFFFFFu && sc == 1)
            sg_saved_ch = rd32(m), sg_saved_kart = rd32(m + 4), sg_stand_ch = sg_saved_ch, sg_stand_kart = sg_saved_kart;
        /* only while the menus have their state (scene 1): in a race its memory is freed and holds another
         * object (a time trial: other words there), which this write broke every race frame; the race
         * setup carries him from the race's start on (+0x68, +0x250), as the host's MKDS_SHYGUY hook */
        if (sc == 1 && rd32(m) != 12) wr32(m, 12), wr32(m + 4, 36);
    } else if (sg_saved_ch != 0xFFFFFFFFu && sc != 2 && !past) {
        if (rd32(m) == 12) wr32(m, sg_saved_ch), wr32(m + 4, sg_saved_kart);
        sg_saved_ch = 0xFFFFFFFFu;
    }
}
static u32 shyguy_keys(u32 k) {
    static u32 prev;
    u32 e = k & ~prev;
    prev = k;
    int scr = ui_scene() == 1 ? ui_menu_screen() : -1;
    if (!sg_allowed()) return sg_hover = sg_chosen = sg_dir = 0, k;
    /* (CHANGE DRIVER and QUIT from a race: sg_menu_state, on the game's own decision) */
    static int last_scr = -1;
    int entered = scr != last_scr;
    last_scr = scr;
    if (sg_driver_scr(scr)) {
        if (sg_chosen && entered) sg_chosen = 0, sg_dir = 0, sg_hover = 1; /* back on the driver screen: still him */
        if (sg_relight) { /* CHANGE DRIVER from his race: the game puts its cursor on the driver raced with,
                           * the stand-in (race setup +0x250, sg_restore); his tile is lit over it. Read only:
                           * the game's cursor is never written */
            u32 o = select_obj(0x02174DF4);
            if (o) sg_relight = 0, sg_hover = driver_cursor() == 4;
        }
        if (sg_chosen) return k & ~0xF2u; /* × taken: the game is leaving for its kart select (× held reaches it) */
        if (!sg_hover) {
            if (driver_cursor() == 4 && (e & 0x10)) return sg_hover = 1, k & ~0x10u; /* right from Toad: him */
            return k;
        }
        if (driver_cursor() != 4) return sg_hover = 0, k;
        if (e & 0x20) return sg_hover = 0, k & ~0x20u; /* left: Toad */
        if (e & 0xC0) return sg_hover = 0, k;          /* up, down: on from Toad's place */
        if (e & 1) sg_chosen = 1, sg_dir = 1;          /* ×: the game takes Toad, we step its kart select */
        if (e & 2) sg_hover = 0;
        return k & ~0x10u;
    }
    if (!sg_chosen) return sg_hover = 0, k;
    if (sg_kart_scr(scr)) { /* the stand-in's kart select: stepped through, the player's keys held off */
        static u32 since, last;
        if (g_frame - last > 2) since = g_frame; /* (a new stretch on the kart select) */
        last = g_frame;
        if (g_frame - since > 120) { /* 12 presses without leaving it: give up, the game's own screen back */
            sg_chosen = sg_dir = 0;
            return k;
        }
        u32 t = g_frame % 10;
        return t < 3 ? (sg_dir >= 0 ? 1u : 2u) : 0u;
    }
    /* past the kart select: ○ goes back, perhaps into the stand-in's kart select (from a cup screen or
     * VS's rules): the stand-in is put back the moment it is pressed (the per-frame swap comes after
     * the game's frame, and the kart select's first frame loaded menu models for him: a hang seen in
     * PPSSPP), and no screen gets him again until × goes forward */
    if (scr >= 0 && (e & 2)) sg_dir = -1, sg_restore();
    else if (scr >= 0 && (e & 1)) sg_dir = 0;
    if (scr >= 0 && (scr == 1 || scr == 2 || scr == 3 || scr == 4)) sg_chosen = sg_hover = 0; /* left the picks */
    return k;
}

/* The menu screens are deaf to × and ○ while they come in: the game's own fade, which our screens
 * (drawn at once) don't show (host, 3-frame presses: TT menu 21 frames, driver 11, kart and course
 * list 11-13, ghost 21; then the ghost's OK/BACK question 10 frames more while it opens, its object
 * *0x021A9BD4 +0x48 state, +0x4C next: 2 choosing, 3 4 opening, 5 asking). A press there was lost
 * (audit, t12: the ghost card's × and a first × after a screen change): it is held and given to
 * the game as a 3-frame press once the screen listens (24 frames in; the ghost: its state, 60 at most) */
static int mp_open; /* (the MULTIPLAYER panel, below) */
static u32 press_hold(u32 k) {
    static int scr_was = -2;
    static u32 since, deaf_from, prev, held, give, give_n, swallow, xq;
    /* the menus' screens, and the wireless screens, Options and Records as one screen each (their scenes, 6, 7 and 8) */
    int scene = ui_scene(), scr = scene == 1 ? ui_menu_screen() : scene == 6 || scene == 7 || scene == 8 ? 1000 + scene : -1;
    static int intro_done;
    if (scr != scr_was) intro_done = 0; /* a new screen's intro; a filter gap on the same screen is no new intro */
    if (scr != scr_was || filter_gap) scr_was = scr, since = g_frame, swallow |= held, held = give_n = xq = 0;
    swallow &= k; /* a press held for a screen that went before it listened: lost, as on the DS, and
                   * not a new press on the next one */
    k &= ~swallow;
    u32 e = k & ~prev;
    prev = k;
    /* the d-pad pressed between two screens (the main menu fading out after its ×, the menus' scene
     * loading, a passing screen) went nowhere: the game had no screen to take it (audit, t13c:
     * SELECT MODE's first down lost; PPSSPP: every down 0.1-0.4 s after the main menu's × lost, every
     * down from the screen's first frame on taken). It is given to the screen that comes, at once,
     * as a 3-frame press (two at most, the last direction) */
    static int leaving, leave_real, dp_n;
    static u32 leave_at, dp_key, dp_at;
    int sc = ui_scene(), passing = scr < 0 || scr == 0 || scr == 2 || scr == 3 || scr == 24 || scr == 29 || scr == 31;
    if (sc == 0 && (e & 1)) leaving = 1, leave_real = 0, leave_at = g_frame;
    if (sc != 0 && sc != 1) leaving = 0, dp_n = 0;
    /* only a × the game answers with a scene change is a leaving: it asks for the next scene
     * (SCENE_IDS +4) 22 frames after its × (PPSSPP: SINGLE PLAYER, OPTIONS, RECORDS alike). A × that
     * opened or closed something on the main menu itself (a panel, a card, the title) asks for none:
     * 30 frames on, the d-pad held meanwhile goes to the main menu as it is, not held 2 s for a screen
     * that never comes (the MULTIPLAYER panel's lost downs, which mp_open below spares even those
     * 30 frames) */
    if (leaving && (s16)rd16(SCENE_IDS + 4) >= 0) leave_real = 1;
    if (sc == 0 && leaving && !leave_real && g_frame - leave_at > 30) leaving = 0;
    /* (the × that opened our MULTIPLAYER panel leaves nothing: the main menu stays, and the panel takes
     * the d-pad at once; held for a screen that never came, its downs were lost for 2 s and more, and
     * the next × chose NEARBY: the player, "only NEARBY can be chosen") */
    int transit = (sc == 0 && leaving && !mp_open && g_frame - leave_at < 120) || (sc == 1 && passing);
    if (transit) {
        if (e & 0xF0) dp_n = (e & 0xF0) == dp_key && dp_n ? 2 : 1, dp_key = e & 0xF0, dp_at = 0;
        return k & ~0xF0u;
    }
    if (sc == 1) leaving = 0;
    if (dp_n && ((sc == 1 && !passing && g_frame - since >= 1) || (sc == 0 && !leaving))) { /* the screen has come (or stayed): the d-pad held for it */
        if (!dp_at) dp_at = g_frame;
        u32 t = g_frame - dp_at;
        if (t < 3) return k | dp_key;
        if (t >= 6) dp_n--, dp_at = 0;
        return k & ~dp_key;
    }
    if (passing) return k; /* passing screens */
    /* deaf until the screen's own object has come in (its state at its idle value; host runs, a 3-frame
     * × at each frame from the screen's first: taken from the frame the state reaches it, e.g. the class
     * screen at 23 frames, the cup screen at 13). Its intro, not its leaving: once listened, it listens.
     * The objects all sit in one slot, reused, so the first 2 frames (the previous screen's object still
     * there) are deaf too. Options: its object (*0x021A9BB4) at 3, 35 frames in (○ before was lost).
     * SELECT MODE has no such object (it listens from its 2nd frame): 24 frames, as before */
    static const struct { u16 scr; u32 global; u8 off, idle; } intro[] = {
        {4, 0x021CA3F8, 0x24, 4},                                                /* class */
        {5, 0x02174DF4, 0x6C, 3}, {8, 0x02174DF4, 0x6C, 3}, {15, 0x02174DF4, 0x6C, 3}, {21, 0x02174DF4, 0x6C, 3}, /* driver */
        {6, 0x02174DF8, 0x94, 2}, {9, 0x02174DF8, 0x94, 2}, {22, 0x02174DF8, 0x94, 2}, /* kart */
        {7, 0x0217D340, 0x30, 3}, {11, 0x0217D340, 0x30, 3}, {23, 0x0217D340, 0x30, 3}, /* cup */
        {13, 0x0217D344, 0x34, 3}, {25, 0x0217D344, 0x34, 3},                    /* course list */
        {17, 0x021A9BD8, 0x00, 2},                                               /* battle stages (23 frames) */
        {1007, 0x021A9BB4, 0x00, 3},                                             /* Options */
        {1006, 0x02174E30, 0x4C, 1}, /* the wireless screens under our lobby: ○ (LEAVE) from 22 frames (host) */
        {10, 0x0217D348, 0x30, 3}, {16, 0x0217D348, 0x30, 3},                    /* VS and battle rules */
        {20, 0x021A9BC0, 0x18, 3},                                               /* time trials' first */
        {14, 0x02174E3C, 0x54, 4},                                               /* battle's first */
        {18, 0x021CA3F0, 0x1C, 3}, {19, 0x021CA3F4, 0x60, 3},                    /* mission run */
    };
    int deaf = -1;
    for (u32 i = 0; i < sizeof intro / sizeof intro[0] && deaf < 0; i++)
        if (intro[i].scr == scr) {
            u32 o = rd32(intro[i].global);
            /* Options' scene also opens on NAME & EMBLEM (back from the paint screen or the keyboard): its EDIT
             * or EMBLEM object is up then, not the list's, with the same idle state. Waiting for the list held
             * every × and ○ there for 10 s (the player, 24.12.2026: ○ BACK did nothing after painting) */
            if (scr == 1007 && !is_ram_ptr(o)) o = rd32(is_ram_ptr(rd32(0x021A9BDC)) ? 0x021A9BDC : 0x021A9BCC);
            deaf = !intro_done && (g_frame - since < 2 || !is_ram_ptr(o) || rd32(o + intro[i].off) != intro[i].idle);
            if (!deaf) intro_done = 1;
        }
    int by_state = deaf >= 0;
    if (scr == 26) { /* the ghost: its object's state throughout (the card's question opens later) */
        u32 o = select_obj(0x021A9BD4);
        u32 st = o ? rd32(o + 0x48) : 0, nx = o ? rd32(o + 0x4C) : 0;
        /* (no object yet: not listening either; nor before 2, choosing: a × in its first ~20 frames went to
         * the game unseen while our card came up, so the next × only opened the game's question and START
         * THIS RUN took a third, audit t21) */
        deaf = g_frame - since < 2 || !o || st != nx || st < 2 || st == 3 || st == 4;
        by_state = 1;
    }
    if (deaf < 0) deaf = g_frame - since < 24;
    if (scr == 1008 && !deaf) { /* Records' list (*0x021A9BD0): +0x30 state, +0x34 next; it comes in through 1, 2, 3
                                 * and takes keys at 4 (host: a × at 44 frames lost, at 48 taken; PPSSPP: every × in
                                 * its first 0.5 s lost, audit t15) */
        u32 o = rd32(0x021A9BD0);
        deaf = is_ram_ptr(o) && (rd32(o + 0x30) != rd32(o + 0x34) || rd32(o + 0x30) < 4);
    }
    if (!deaf || !held) deaf_from = g_frame;
    if (deaf && g_frame - deaf_from == 90) plat_log("press held: %x on screen %d for 90 frames at %u\n", held, scr, g_frame);
    if (deaf && g_frame - deaf_from < (by_state ? 600u : 120u)) { /* (a slow load: the game's state, 10 s at most) */
        if (e & 1) xq += xq < (scr == 26 ? 2u : 1u); /* the ghost: × and × (the card's question) both kept */
        if (e & 2) {
            if (xq) xq = 0; /* × then ○ before the screen listened: neither */
            else held |= 2;
        }
        held = (held & 2) | (xq ? 1u : 0u);
        k &= ~held;
    } else if (held && !give_n) {
        give = held, give_n = 3;
        held = xq > 1 ? 1u : 0u, xq = xq > 1, deaf_from = g_frame; /* the second ×: when the question has opened */
    }
    if (give_n) give_n--, k |= give;
    return k;
}
static int net_question_up(void);
/* Every question of the game goes through two objects (its code: seven openers and one): the message box
 * *0x0217D3D0 (+0 state, 2 up; +8 shown; +0x28 its buttons, 0 none) and the pair of buttons *0x0217D3D4 (+4 up,
 * +8 shown). Both are drawn on the DS's bottom screen, which our screens cover, so one we have no card for would
 * wait unseen. 0 none, 1 the pair, 2 the box with a button. */
static int game_question(void) {
    u32 c = rd32(0x0217D3D4), d = rd32(0x0217D3D0);
    if (is_ram_ptr(c) && rd32(c + 4) == 1 && rd32(c + 8) == 1) return 1;
    if (is_ram_ptr(d) && rd32(d) == 2 && rd32(d + 8) == 1 && rd32(d + 0x28) - 1 < 2) return 2;
    return 0;
}
/* ...and this is such a one: up for a third of a second on a screen that neither shows nor answers it. The game's own
 * screen is shown then, whole, and has the keys (hidden_question_draw) */
static int seq_on, snd_saving;
static int hidden_question(void) {
    static u32 at, up;
    static int last, res;
    if (at == g_frame) return res;
    int q = game_question(), sc = ui_scene(), scr = sc == 1 ? ui_menu_screen() : -1;
    up = q && last == q && g_frame - at < 3 ? up + 1 : 0;
    at = g_frame;
    int shown = !q || sc == 0 || sc == 3 || sc == 6 || sc == 11 || sc == 14 || net_question_up() || seq_on || snd_saving || scr == 26
                || (q == 1 && (cup_chosen || confirm_scr)); /* (START / BACK after a cup, a course, an arena, a mission: our card's) */
    u32 eo = sc == 7 ? rd32(0x021A9BDC) : 0;
    if (is_ram_ptr(eo) && rd32(eo) != 3) shown = 1; /* the EMBLEM screen's message */
    if (q && q != last) plat_log("question %d on scene %d screen %d at frame %u%s\n", q, sc, scr, g_frame, shown ? "" : ": no card of ours");
    last = q;
    return res = !shown && up > 20;
}
static u32 leave_keys(u32 k);
static u32 ui_filter_keys1(u32 k) {
    filter_in = k;
    k = press_hold(k);
    { /* the group's question: its keys go to the game as they are, the screens' own under it get none */
        static int was;
        static u32 held;
        int up = net_question_up() || hidden_question();
        u32 lk = !up && ui_scene() != 2 ? leave_keys(k) : 0xFFFFFFFFu; /* START: our LEAVE THE GROUP? */
        if (lk != 0xFFFFFFFFu) return was = 1, lk;
        if (was && !up) held = k; /* the key that answered it means nothing to the screen under it */
        was = up;
        if (up) return k & 0xF3u; /* ×, ○, the d-pad */
        held &= k, k &= ~held;
    }
    k = shyguy_keys(k);
    k = random_course_keys(k);
    k = tt_retry_keys(k);
    {
        u32 ok = osk_keys(ui_scene());
        if (ok != 0xFFFFFFFFu) return ok;
    }
    if (ui_scene() == 1 && (ui_menu_screen() == 6 || ui_menu_screen() == 9 || ui_menu_screen() == 22)) {
        static u32 prev_t; /* kart select: △ turns auto gas on or off (saved from this menu) */
        if ((k & 0x400) && !(prev_t & 0x400)) cfg_autogas_toggle();
        prev_t = k;
        k &= ~0x400u;
    }
    u32 out = ui_filter_keys2(k);
    /* (a balloon is blown up off the gas: SELECT or a blow lets go of it) */
    if (autogas_now() && !(last_mode == 3 && ((out & 4) || g_mic_blow))) out = (out & 2) ? (out & ~1u) : (out | 1u);
    if (lay_on > 0 && ui_scene() == 1) {
        static u32 last_in = 0xFFFF, last_out = 0xFFFF;
        if (k != last_in || out != last_out) {
            last_in = k, last_out = out;
            plat_log("KEYS %u screen %d in %x out %x\n", g_frame, ui_menu_screen(), k, out);
        }
    }
    return out;
}
/* Leaving a group: the game has no pause in a wireless race, and in the menus only the host is asked (○ on the
 * game select: net_question_card), so START opens our card on every one of them, ○ too where the game has
 * nothing on it; × leaves (wm_leave_session: the others are told, everyone gets the game's "Communication
 * error"; the one who left is taken past it, the others have our card), ○ goes back. While the card is up the
 * game gets no keys (the kart coasts, as when a player lets go). */
int wm_session_active(void);
void wm_leave_session(void);
int wm_is_host(void);
static int leave_card;
static int online_race; /* this race, or these menus, are (or were, until the link ended) a group's */
static int self_left;   /* the player left it: the game's error is answered for them */
static u32 link_lost_at; /* the last frame the group was there */
static u32 leave_keys(u32 k) {
    static u32 prev;
    static int leave_held; /* the ○ that closed the card is the item (or the brake) again: not until it is let go */
    u32 e = k & ~prev;
    prev = k;
    int sc = ui_scene(), scr = sc == 1 ? ui_menu_screen() : -1;
    if (sc != 1 && sc != 2) online_race = self_left = 0;
    else if (wm_session_active()) online_race = 1, link_lost_at = g_frame;
    if (self_left) { /* the game's error is a few frames away, then × for it */
        leave_card = 0;
        return !wm_session_active() && g_frame % 20 < 4 ? 1u : 0u;
    }
    if (!online_race || !wm_session_active()) {
        leave_card = 0;
        if (online_race && sc == 1) return k & 1u; /* (ui_link_ended_card) */
        return 0xFFFFFFFFu;                        /* the results too */
    }
    if (leave_held && !(k & 0x202)) leave_held = 0;
    if (!leave_card && leave_held) return sc == 2 ? k & ~0x202u : 0;
    if (!leave_card) {
        int o = (scr == 14 && !wm_is_host()) || scr == 5 || scr == 8 || scr == 15 || scr == 21;
        if (!(e & 8) && !(o && (e & 2))) return 0xFFFFFFFFu; /* START */
        leave_card = 1;
        return 0;
    }
    if (e & 2) leave_card = 0, leave_held = 1;                          /* ○: back */
    else if (e & 1) leave_card = 0, self_left = 1, wm_leave_session(); /* ×: leave */
    return 0;
}
static void link_ended_box(const char *title) {
    rect(0, 0, 480, 272, 0xB8200A05);
    info_box(110, 76, 260, 110); /* the game's text window */
    text(240, 96, 2, title, C_YEL, AL_CENTER, 1);
    text_fit(240, 130, 1.5f, "THE CONNECTION ENDED:", C_WHT, AL_CENTER, 0, 240);
    text_fit(240, 148, 1.5f, "A RACER LEFT OR WAS CUT OFF", C_WHT, AL_CENTER, 0, 240);
    static const Prompt p[] = {{B_CROSS, "BACK TO THE MENU"}};
    footer(p, 1);
}
/* an online race whose connection ended (a player left, a link fell silent): the game's own
 * "Communication error" message is up and waits for ×, which goes back to the menus */
static void screen_link_ended(void (*draw3d)(const Place *)) {
    const Place race = {0, 0, 480.0f / 256.0f, 272.0f / 192.0f};
    draw3d(&race);
    link_ended_box("RACE OVER");
}

/* the card, over the race (main.c after the HUD) and the menus */
void ui_leave_card(void) {
    ui_init();
    int left = wfc_ends_in();
    if (left >= 0 && ui_scene() == 2 && !race_over()) {
        char t[32];
        snprintf(t, sizeof t, "RACE ENDS IN %d", left);
        text(240, 38, 2, t, left <= 10 ? C_YEL : C_WHT, AL_CENTER, 1);
    }
    if (!leave_card) {
        if (ui_scene() == 2 && wm_session_active()) /* online: how to leave, small, out of the way */
            text(240, race_over() ? 6 : 262, 1, race_over() ? "START: LEAVE THE GROUP" : "START: LEAVE THE RACE", 0xC0FFFFFF,
                 AL_CENTER, 1); /* after the finish the results' footer has the bottom */
        return;
    }
    int over = ui_scene() != 2 || race_over();
    sceGuDisable(GU_DEPTH_TEST);
    boxes_reset();
    rect(0, 0, 480, 272, 0xB0200A05);
    info_box(110, 76, 260, 110); /* the game's text window */
    text(240, 96, 2, over ? "LEAVE THE GROUP?" : "LEAVE THE RACE?", C_YEL, AL_CENTER, 1);
    int ends = wm_leave_ends();
    static const char *const say[4][2] = {{"THE OTHERS GO ON", "WITHOUT YOU"}, {"YOUR RIVAL GOES BACK", "TO THE MENU TOO"},
                                          {"THE OTHERS FINISH THE RACE,", "THEN THE GROUP ENDS"}, {"THE GROUP ENDS", "FOR THE OTHERS TOO"}};
    text_fit(240, 130, 1.5f, say[ends & 3][0], C_WHT, AL_CENTER, 0, 240);
    text_fit(240, 148, 1.5f, say[ends & 3][1], C_WHT, AL_CENTER, 0, 240);
    static const Prompt p[] = {{B_CROSS, "LEAVE"}, {B_CIRCLE, "BACK TO THE RACE"}}, q[] = {{B_CROSS, "LEAVE"}, {B_CIRCLE, "STAY"}};
    footer(over ? q : p, 2);
}

/* The time trials' menu after the finish (RETRY ... QUIT): the game's down hides or shows the whole
 * menu (host: down, down, up, down = hidden, shown, cursor up, hidden; the original's own binding,
 * how a player watches the replay without the menu over it) and its up moves the cursor up, wrapping.
 * Here down moves the cursor down (the game is given up, 2 frames of every 6, until its cursor is on
 * the next item; its down never), and the hiding is on △ ("△ HIDE MENU"); while the
 * menu is hidden the first press of any key only shows it again (N10). */
static int tt_menu_hidden;
static u32 tt_menu_keys(u32 k) {
    static u32 prev, since;
    static int target = -1, show = 0, tries, back_to = -1, hide_sel = -1, downs;
    if (filter_gap) prev = k, target = -1, show = tt_menu_hidden = downs = 0; /* held keys are no new presses */
    u32 e = k & ~prev;
    prev = k;
    if (ui_scene() != 2 || last_mode != 1 || !race_over()) { target = -1, show = tt_menu_hidden = downs = 0; return k; }
    u32 ids[8];
    int sel, count = race_menu_items(ids, &sel);
    if (count < 2 || race_menu_index < 1) {
        /* the menu not up yet (the best times, then the frames after the × that opens it): the game's
         * down would hide it before it shows; downs pressed after that × are taken once it is up */
        static u32 armed;
        if (e & 1) armed = g_frame;
        if ((e & 0x80) && g_frame - armed < 90) downs++;
        target = -1, show = tt_menu_hidden = 0;
        return k & ~0x480u;
    }
    u32 ph = g_frame - since;
    if (show) { /* the game's down, once (hide or show): 3 frames down, then 3 free */
        if (ph >= 6) { /* shown again: the cursor back where it was (the game moves it) */
            show = 0;
            if (!tt_menu_hidden && back_to >= 0) target = back_to, tries = 0, since = g_frame;
            back_to = -1;
        }
        return ph < 3 ? 0x80u : 0;
    }
    if (target >= 0) { /* the game's up, pressed again (2 frames of 6) until its cursor is on the target */
        if (e & 0x80) downs++; /* another down meanwhile: taken once this one is there */
        if (sel == target || ++tries > 6 * 12) target = -1;
        else return ph % 6 < 2 ? 0x40u : 0;
    }
    if (tt_menu_hidden) {
        if (e & 0xFFF) tt_menu_hidden = 0, show = 1, since = g_frame, back_to = hide_sel; /* any key: the menu back, nothing else */
        return 0;
    }
    if (e & 0x400) { tt_menu_hidden = 1, show = 1, since = g_frame, back_to = -1; hide_sel = sel; return 0; } /* △: hide */
    if (downs && !(e & 0x80)) e |= 0x80, downs--;
    if (e & 0x80) { /* down: the next item, reached by the game's up (it wraps) */
        int i = 0;
        while (i < count && (int)ids[i] != sel) i++;
        if (i < count) target = (int)ids[(i + 1) % count], tries = 0, since = g_frame;
        return 0;
    }
    return k & ~0x480u;
}
static int seq_on; /* our QUIT card's YES is walking the game's own question */
static u32 ui_filter_keys2(u32 k) {
    {   /* VS, the cup screen after a race: the game's B opens its own question there (CONTINUE / QUIT THIS
         * GAME, on the DS's lower screen; unseen under our cup screen, it took the pad: the player's report
         * of 26.11, "the circle hangs it"). The question is asked on our card instead and the game's is
         * answered for the player on YES: B, 40 frames for its dialog, down to QUIT THIS GAME, A (the
         * sequence checked on the host: it ends at SELECT MODE). */
        static u32 prev, seq_at, swallow;
        u32 edge = k & ~prev;
        prev = k;
        int qscr = ui_scene() == 1 ? ui_menu_screen() : -1; /* (the battle's arena screen after a match asks the same) */
        int on_cup = ((qscr == 11 && vs_cup_after_race) || (qscr == 17 && arena_after_race && (vsq_ask || !confirm_scr))) && !multiplayer_on();
        if (seq_on) {
            u32 t = g_frame - seq_at;
            if (t >= 68 || ui_scene() != 1) seq_on = 0;
            else return t < 6 ? 2 : t < 46 ? 0 : t < 52 ? 0x80 : t < 62 ? 0 : 1;
        }
        swallow &= k; /* the keys that closed the card reach the game only once pressed again */
        k &= ~swallow;
        if (!on_cup) vsq_ask = 0;
        else if (vsq_ask) {
            if (edge & 0xF0) vsq_yes ^= 1;
            if (edge & 2) vsq_ask = 0, swallow = k;
            else if (edge & 1) {
                vsq_ask = 0, swallow = k;
                if (vsq_yes) seq_on = 1, seq_at = g_frame;
            }
            return 0;
        } else if (edge & 2) {
            vsq_ask = 1, vsq_yes = 0;
            return k & ~2u;
        } else {
            k &= ~2u; /* (a held B never reaches the game's question) */
        }
    }
    k = tt_menu_keys(k);
    if (ui_scene() == 2) { /* (the menus': ui_filter_keys1) */
        u32 lk = leave_keys(k);
        if (lk != 0xFFFFFFFFu) return lk;
    }
    {
        static u32 prev;
        u32 e = k & ~prev;
        prev = k;
        int scr = ui_scene() == 1 ? ui_menu_screen() : -1;
        if (scr != confirm_scr || (e & 2)) confirm_scr = 0;
        if (!confirm_scr && (e & 1) && (scr == 17 || scr == 19 || scr == 26)) confirm_scr = scr;
        if (!confirm_scr && (e & 1) && (scr == 25 || scr == 13)) {
            u32 o = select_obj(0x0217D344);
            int cur = o ? (int)rd16(o + 0x50) : -1;
            if (cur >= 0 && cur < 4) confirm_scr = scr; /* time trials' 4 is BACK */
        }
        /* VS/battle rules: × on TEAM, the last row, moves the game's cursor to OK while the row at
         * +0x60 stays 4 (U4); our OK is lit until the pad, ○ or a row change takes it off */
        {
            static int team_row;
            u32 o = scr == 10 || scr == 16 ? select_obj(0x0217D348) : 0;
            int row = o ? (int)rd32(o + 0x60) : -1;
            int was_ok = rules_ok;
            if (row != 4 || row != team_row || (e & 0xF2)) rules_ok = 0;
            if (row == 4 && (e & 1)) rules_ok = 1;
            /* up/down move between the rows, left/right change a value. The game's up moves up (and
             * wraps), but its down changes the row's value (host), and from TEAM only its × reaches
             * OK: so down is the game's ×, held until the game's row has moved (from TEAM, OK: 6
             * frames), then let go for 2 frames before anything else reaches it; down never reaches
             * the game here, and nothing else does while a × is given (a fixed 1-frame × was lost at
             * full speed; audit, trial 5db54e4) */
            static int pend, pend_row, pend_t, rest;
            if (row < 0) pend = rest = 0;
            if (pend) {
                pend_t++;
                int done = pend_row == 4 ? pend_t >= 6 : (row != pend_row || pend_t >= 20);
                if (done) pend = 0, rest = 2;
                else k = 1;
            } else if (rest) {
                rest--;
                k = 0;
            } else if (row >= 0 && (e & 0x80)) {
                if (!was_ok) {
                    pend = 1, pend_row = row, pend_t = 0, k = 1;
                    if (row == 4) rules_ok = 1;
                } else rules_ok = 1; /* on OK: down does nothing */
            }
            if (row >= 0 && !pend) k &= ~0x80u;
            team_row = row;
            /* VS COURSES ALL: CLASS reaches MIRROR as on a save with Mirror open. Without the unlock
             * the game puts a class of 3 back to 0 at once, so the choice
             * is ours: CLASS stays the game's 150 and shows MIRROR; on OK the game writes the menu
             * state's class (+0xD4, 2) and mirror (+0xD8, 0), and from the cup screen on the mirror is
             * set there, which the race takes when it starts (as the game's own MIRROR choice gives) */
            u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0;
            int mirror_open = is_ram_ptr(sb) && (rd8(sb + 34) & 1);
            static u32 lr_taken; /* a left/right we took stays from the game while it is held (else its
                                  * next frame reached the game as a new press: 150 -> right -> 50) */
            lr_taken &= k;
            k &= ~lr_taken;
            if (scr == 10 && o && row == 0 && !pend && cfg_vs_courses_all() && !multiplayer_on() && !mirror_open && (e & 0x30)) {
                int cls = (int)rd32(o + 0x68);
                if (vs_mirror_pick) { /* right: 50, left: 150 */
                    vs_mirror_pick = 0, lr_taken |= e & 0x30, k &= ~0x30u;
                    if (e & 0x10) wr32(o + 0x68, 0);
                } else if (((e & 0x10) && cls == 2) || ((e & 0x20) && cls == 0)) {
                    vs_mirror_pick = 1, lr_taken |= e & 0x30, k &= ~0x30u;
                    wr32(o + 0x68, 2);
                }
            }
        }
        if (vs_mirror_pick) { /* kept from the rules to the race (and back on the cup screens after it) */
            int sc0 = ui_scene();
            if ((sc0 != 1 && sc0 != 2) || (sc0 == 1 && scr >= 0 && scr != 10 && scr != 11 && scr != 12 && scr != 13 && scr != 29 && scr != 31) || multiplayer_on())
                vs_mirror_pick = 0;
            else if (sc0 == 1 && (scr == 11 || scr == 12 || scr == 13)) {
                u32 m = rd32(MENU_STATE);
                if (is_ram_ptr(m) && rd32(m + 0xD4) == 2 && rd32(m + 0xD8) == 0) wr32(m + 0xD8, 1);
            }
        }
        if (scr != 7) cup_chosen = 0;
        else if (e & 2) cup_chosen = 0;
        else if ((e & 1) && !cup_chosen) {
            u32 o = select_obj(0x0217D340);
            int cur = o ? (int)rd16(o + 0x44) : -1;
            if (cur >= 0 && cur < 8 && cup_open(cur)) cup_chosen = 1;
        }
        /* while a card is up the game's hidden OK/BACK question has a cursor of its own: the pad
         * stays off it, so × is always START and ○ always BACK, as the card says (U7) */
        if (confirm_scr || cup_chosen) k &= ~0xF0u;
    }
    /* the first-run questions come in order: each "yes" moves to the next, the keyboard (after a
     * "no" to the name) brings the first one back */
    static u32 prev_k;
    int sc = ui_scene();
    u32 dlg = rd32(0x0217D3D0);
    if (filter_gap) prev_k = k, quit_ask = 0; /* after a gap held keys are no new presses */
    u32 edge = k & ~prev_k;
    prev_k = k;
    if (sc == 3) { /* our emblem editor over the game's touch-only one (paint_keys) */
        u32 r = paint_keys(k, edge);
        if (r != 0xFFFFFFFFu) return r;
    }
    {   /* the quit question: × on QUIT in a Grand Prix's pause opens our card instead of quitting */
        static u32 pass_until, swallow;
        if (g_frame < pass_until) return 1; /* YES: the game gets its × (held 4 frames) */
        swallow &= k; /* keys that closed the card reach the game only once released and pressed again */
        k &= ~swallow;
        u32 pm = sc == 2 && !race_over() && last_mode == 0 ? rd32(RACE_MENU) : 0;
        int on_quit = is_ram_ptr(pm) && rd32(pm + 0x28) == 9;
        if (!on_quit) quit_ask = 0;
        else if (quit_ask) {
            if (edge & 0xF0) quit_yes ^= 1;
            if (edge & 2) quit_ask = 0, swallow = k;
            else if (edge & 1) {
                quit_ask = 0, swallow = k;
                if (quit_yes) pass_until = g_frame + 4, quit_cover_until = g_frame + 600; /* until the race scene ends (ui_frame_begin), 10 s at most */
            }
            return 0;
        } else if (edge & 1) {
            quit_ask = 1, quit_yes = 0;
            return k & ~1u;
        }
    }
    /* First run: one native WELCOME card (the PSP's nickname is the name); the game's three
     * questions are answered here, not by the player: the name yes, shown in races yes, a custom
     * emblem no (the DS keyboard and emblem editor need the touch screen; audit A12, A13, F1-F4).
     * An answer counts only once the game has taken it: its dialog went away or changed. */
    static int tries, pressed, dir_try;
    static u32 dlg_at_press;
    if (sc != 11) dlg_step = 0, welcome_ok = 0, pressed = 0, tries = 0;
    else {
        int up = is_ram_ptr(dlg) && rd32(dlg + 0x2C) <= 1;
        if (lay_on > 0) { /* test runs: the dialog object whenever it changes */
            static u32 last_sum;
            u32 sum = dlg;
            for (u32 o = 0; is_ram_ptr(dlg) && o < 0x60; o += 4) sum = sum * 31 + rd32(dlg + o);
            if (sum != last_sum) {
                last_sum = sum;
                plat_log("DLG %u step %d up %d ptr %08x:", g_frame, dlg_step, up, dlg);
                for (u32 o = 0; is_ram_ptr(dlg) && o < 0x60; o += 4) plat_log(" %08x", rd32(dlg + o));
                plat_log("\n");
            }
        }
        /* the dialog has opened fully when its first three words read 2 (they count up as it
         * opens and change again as it closes on an answer) */
        int settled = up && rd32(dlg) == 2 && rd32(dlg + 4) == 2 && rd32(dlg + 8) == 2;
        static u32 hold_until, hold_keys, next_at;
        if (g_frame < hold_until) return hold_keys; /* a press is held 4 frames, so the game sees it */
        if (pressed) { /* did the game take the answer? */
            if (!settled || dlg != dlg_at_press) dlg_step++, pressed = 0, tries = 0, next_at = g_frame + 20;
            else if (++tries > 90) pressed = 0; /* ignored: press again */
            return 0;
        }
        if (!up) { /* between questions: an A now and then for any message that waits for one */
            if (welcome_ok && g_frame >= next_at + 40) next_at = g_frame, hold_keys = 1, hold_until = g_frame + 4;
            return 0;
        }
        if (!welcome_ok) {
            if (edge & 1) welcome_ok = 1, next_at = g_frame + 12;
            return 0;
        }
        if (!settled || g_frame < next_at) return 0;
        int want = dlg_step >= 2 ? 1 : 0; /* 0 yes, 1 no */
        if ((int)rd32(dlg + 0x2C) != want) { /* move the choice: right, then down if right did nothing */
            dir_try ^= 1;
            hold_keys = dir_try ? 0x80u : 0x10u, hold_until = g_frame + 4, next_at = g_frame + 12;
            return hold_keys;
        }
        if (lay_on > 0) plat_log("DLG %u answer %d to question %d\n", g_frame, want, dlg_step);
        pressed = 1, dlg_at_press = dlg, tries = 0;
        hold_keys = 1, hold_until = g_frame + 4;
        return 1; /* A */
    }
    int c = main_menu_cursor();
    if (skipped(c)) k &= ~1u; /* no A on the wireless entries that have nothing behind them */
    /* first run: after START the game puts its main menu up and waits for one press before the name
     * scene; we never show that menu (A23), so the press is made for the player (U1) */
    if (sc == 0 && (s16)rd16(SCENE_IDS + 4) == 11 && is_ram_ptr(rd32(0x0217D498))) {
        static u32 at;
        if (g_frame - at > 40) at = g_frame;
        return g_frame - at < 4 ? 1u : 0u;
    }
    /* the title's PRESS START: START as well as × (the game itself only takes A or a touch there) */
    if (sc == 0 && c < 0 && (k & 8)) k = (k & ~8u) | 1;
    /* screens we lay out in a row while the game's list runs top to bottom: left/right walk the
     * row (as down/up; up/down still work, as the game has them) — single player's modes, the
     * classes, battle */
    if (sc == 1) {
        int scr = ui_menu_screen();
        if (scr == 1 || (scr == 4 && !mirror_open()) || scr == 14) {
            u32 lr = k & 0x30;
            k &= ~0x30u;
            if (lr & 0x10) k |= 0x80; /* right: the next one */
            if (lr & 0x20) k |= 0x40; /* left: the one before */
        }
    }
    k = mp_keys(c, edge, k);
    if (sc == 8 && !(is_ram_ptr(rd32(0x021A9BD0)) && rd16(rd32(0x021A9BD0) + 0x40) <= 2)) k &= ~(1u << 10);
    if (sc != 8) rec_kind = -1, rec_leaving = 0; /* a new visit starts with no table */
    else if (is_ram_ptr(rd32(0x021A9BD0))) { /* the list is up: × opens a table, ○ leaves Records */
        static u32 pr;
        u32 er = k & ~pr;
        pr = k;
        if (er & 2) rec_leaving = 1;
        if (er & 1) rec_leaving = 0;
    }
    if (sc == 8 && !is_ram_ptr(rd32(0x021A9BD0)) && !rec_leaving && rec_kind >= 0) { /* our tables: left/right page them, the game's stays */
        static u32 pk;
        u32 e8 = k & ~pk;
        pk = k;
        if (e8 & 0x10) rec_page++;
        if (e8 & 0x20) rec_page--;
        k &= ~0xF0u;
    }
    if (sc == 1 && ui_menu_screen() == 20) k &= ~0xC0u; /* time trials' menu: send/receive ghost are not offered (T2) */ /* records' tables: their "Erase data" (X) is hidden (R1) */
    /* options: below "erase data" sits our settings row, and the page it opens */
    u32 opt = sc == 7 ? rd32(0x021A9BB4) : 0;
    static u32 opt_swallow; /* ○ that closed one of our pages reaches the game only when pressed again */
    opt_swallow &= k;
    k &= ~opt_swallow;
    if (snd_saving) { /* a SOUND change is kept as the game keeps its own: its SETTINGS page and OK */
        if (sc != 7 || g_frame - snd_at > 900) snd_saving = 0;
        else return snd_save_keys(opt);
    }
    if (sc != 7 || !is_ram_ptr(opt)) ours_row = page_open = 0;
    else if (page_open == 2) { /* our SOUND page: the game's SOUND, then MUSIC and SFX; left/right held repeats */
        static int held_for;
        if (edge & 0x80) page_row = (page_row + 1) % 3;
        if (edge & 0x40) page_row = (page_row + 2) % 3;
        u32 lr = k & 0x30;
        held_for = lr ? held_for + 1 : 0;
        int step = (edge & 0x30) || (held_for > 18 && held_for % 5 == 0);
        if (lr && step) {
            sound_step(page_row, (lr & 0x10) ? 1 : -1);
        }
        if (edge & 2) {
            page_open = 0, opt_swallow |= 2, cfg_save();
            if (sound_mode() != snd_mode_open) snd_saving = 1, snd_at = g_frame, snd_on_page = 0;
        }
        k = 0;
    } else if (page_open == 3) { /* our RACES page: ITEMS, CPU PACE, COURSES (VS), SHY GUY */
        if (edge & 0x80) page_row = (page_row + 1) % (SHYGUY_OFFERED ? 4 : 3);
        if (edge & 0x40) page_row = (page_row + (SHYGUY_OFFERED ? 3 : 2)) % (SHYGUY_OFFERED ? 4 : 3);
        int d = (edge & 0x10) ? 1 : (edge & 0x20) ? -1 : 0;
        if (d) vs_items_step(d);
        if (edge & 2) page_open = 0, opt_swallow |= 2, cfg_save();
        k = 0;
    } else if (page_open) { /* CONTROLS (1) or RACE SCREEN (4) */
        int nr = page_count(page_open);
        if (edge & 0x80) page_row = (page_row + 1) % nr;
        if (edge & 0x40) page_row = (page_row + nr - 1) % nr;
        int d = (edge & 0x10) ? 1 : (edge & 0x20) ? -1 : 0;
        if (d) settings_change(page_lrow(page_open, page_row), d);
        if (edge & 2) page_open = 0, opt_swallow |= 2, settings_closed();
        k = 0;
    } else if (ours_row) {
        /* up back to the game's rows: the held up is kept from the game until let go (it took it as
         * a new press the next frame and moved its cursor on to SOUND: audit, trial 4 op/i) */
        if (edge & 0x40) ours_row--, opt_swallow |= ours_row ? 0 : 0x40;
        else if ((edge & 0x80) && ours_row < 3) ours_row++;
        if ((edge & 1) && ours_row) page_open = ours_row == 3 ? 3 : ours_row == 2 ? 4 : 1, page_row = 0; /* CONTROLS, RACE SCREEN, RACES */
        if (edge & 2) ours_row = 0; /* ○ leaves Options as from the game's rows (U6) */
        k &= 2;
    } else {
        /* the list is SETTINGS and ours: the game's EDIT and ERASE DATA rows are not offered (EDIT
         * needs the touch screen; ERASE DATA's question would open under our list, unseen: audit X1),
         * so the game's cursor stays on SETTINGS and up/down never reach it */
        /* the list: SOUND (ours, on the game's row 0), NAME & EMBLEM (the game's EDIT, row 1: its
         * keyboard and emblem screens take the D-pad), CONTROLS & DISPLAY (ours, below it); the game's
         * ERASE DATA (row 2) is not offered (its question would open unseen: audit X1) */
        int gr = (int)rd32(opt + 8);
        if (gr == 1 && (edge & 0x80)) ours_row = 1, k &= ~0x80u;
        if (gr == 0 && (edge & 1)) page_open = 2, page_row = 0, snd_mode_open = sound_mode(); /* SOUND is ours, with the game's setting on its first row */
        if (gr == 0) k &= ~1u;
        /* (the list used to keep the cursor on row 0 with up/down blocked; EDIT on row 1 is offered now) */
        if (gr == 0) k &= ~0x40u; /* nothing above SOUND */
        if (gr >= 2) k &= ~1u; /* never A on a row we do not show */
    }
    if (sc == 7 && !is_ram_ptr(opt)) {
        /* PAINT (the game's emblem editor, ours over it in scene 3) is offered: the EMBLEM screen
         * (object at *0x021A9BDC: +8 the row, 0 PAINT, 1 YOUR EMBLEM: USE / DON'T USE) keeps both
         * rows, and EMBLEM in EDIT with no emblem yet opens PAINT directly, as on the DS.
         * EDIT's row 2 is the touch screen's back arrow: back from the EMBLEM screen the game can
         * leave its cursor there (seen in PPSSPP: +8 = 2 while our screen shows EMBLEM, so × left
         * to OPTIONS, N9); it is moved up to EMBLEM for the player, and down never reaches it */
        u32 eobj = rd32(0x021A9BCC);
        if (is_ram_ptr(eobj) && !is_ram_ptr(rd32(0x021A9BDC))) {
            if (rd32(eobj) == 3 && rd32(eobj + 8) >= 2) return (g_frame & 2) ? 0x40u : 0;
            if (rd32(eobj + 8) >= 1) k &= ~0x80u;
        }
    }
    { /* our own pages in the log, for the smoke's scene trail: page 0 the options list (row 1 ours:
       * CONTROLS & DISPLAY), 1 controls & display, 2 sound */
        static int last_page = -1, last_row = -1;
        int pg = sc == 7 && is_ram_ptr(opt) ? page_open : -1, rw = pg == 0 ? ours_row : -1;
        if (pg != last_page || rw != last_row) {
            if (pg >= 0) plat_log("ui page %d row %d at frame %u\n", pg, rw, g_frame);
            last_page = pg, last_row = rw;
        }
    }
    return k;
}

/* a DS screen fitted into a box, aspect kept */
static void fit_screen(int sub, float x, float y, float w, float h, void (*draw3d)(const Place *)) {
    float s = w / 256 < h / 192 ? w / 256 : h / 192;
    Place p = {x + (w - 256 * s) / 2, y + (h - 192 * s) / 2, s, s};
    sceGuScissor((int)p.x, (int)p.y, (int)(256 * s + 0.5f), (int)(192 * s + 0.5f));
    bg_ge_draw(sub, &p, sub ? 0 : draw3d);
    sceGuScissor(0, 0, 480, 272);
}

/* --- multiplayer: where to race, before the game's own group screens ------------------------
 * × on MULTIPLAYER opens this panel; its choice goes to the network (net_psp.c) and the game then
 * gets its own A press and shows its group screens as on the DS. Nearby: PSPs around (ad hoc).
 * Quick race: online, players near your rating. Friends: online, a room of four symbols that
 * everyone types the same (the letters A-P stand for the 16 symbols). */
void plat_net_choose(int online, int want, const u8 key[4]);
static int mp_open, mp_row, mp_col = -1, mp_go;
static u8 mp_key[4];

static void mp_panel(int main_top, void (*draw3d)(const Place *)) {
    /* the template's screen: header, the game's menu scene on the left, the choices on the right */
    static const char *const row[3] = {"NEARBY", "QUICK RACE", "FRIENDS' ROOM"};
    static const char *const sub[3] = {"PLAYERS AROUND YOU, NO INTERNET", "ONLINE, YOUR LEVEL", "ONLINE, FOUR ITEMS AS KEY"};
    header("MULTIPLAYER", "UP TO 8 RACERS");
    lay_box(208, 30, 264, 218);
    cartridge(main_top ? 0 : 1, draw3d, 1); /* the game's top screen as the card's label, as on the main menu */
    for (int i = 0; i < 3; i++) {
        float y = 50 + i * 64;
        int on = i == mp_row;
        /* FRIENDS' ROOM lit: its tile 14 px taller (178..244), the key's icons on their own row under the
         * sub-line, which keeps the full width the other rows' have */
        tile(212, y, 256, i == 2 && mp_row == 2 ? 66 : 52, on && mp_col < 0);
        text_fit(226, y + 8, 2, row[i], on ? C_YEL : C_WHT, AL_LEFT, 1, 228);
        text_fit(226, y + (i == 2 && mp_row == 2 ? 27 : 30), 1, sub[i], C_DIM, AL_LEFT, 0, 228); /* (lit friends: 3 px over the key's row) */
    }
    if (mp_row == 2) { /* the room key, four item icons in the friends' tile: up and down change one */
        key_icons_load();
        for (int i = 0; i < 4; i++) {
            float x = 237 + i * 26, y = 50 + 2 * 64 + 53; /* frames 220..242 in the tile (178..244) */
            int framed = hud_frame(x - 11, y - 11, 22, 22); /* the race's item frame */
            if (!framed) rrect(x - 11, y - 11, 22, 22, 4, C_TILE0, C_TILE1);
            if (key_icons[mp_key[i]].tex) sprite_draw(&key_icons[mp_key[i]], x - 9, y - 9, 18, 18);
            else {
                char t[2] = {(char)('A' + mp_key[i]), 0};
                text(x, y - 5, 1, t, C_WHT, AL_CENTER, 1);
            }
            if (!framed || i == mp_col) frame_rect(x - 11, y - 11, 22, 22, i == mp_col ? 2 : 1, i == mp_col ? C_YEL : C_EDGE); /* the cursor */
        }
    }
    static const Prompt p_list[] = {{B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
    static const Prompt p_key[] = {{B_CROSS, "GO"}, {B_CIRCLE, "BACK"}};
    footer(mp_col >= 0 ? p_key : p_list, 2);
    if (mp_col >= 0) text(38, 259, 1, "LEFT/RIGHT: SLOT   UP/DOWN: ITEM", C_WHT, AL_LEFT, 0); /* how the key is typed (clear of the
                                                                                                     * footer's return arrow, x 6-31) */
}

/* the panel's keys (DS bits: A 1, B 2, right 0x10, left 0x20, up 0x40, down 0x80); returns the keys
 * the game gets: none while it is open, then one A press to enter the game's group screens */
static u32 mp_keys(int cursor, u32 edge, u32 k) {
    /* the × that chose stays from the game until it is let go: still held after our A (mp_go) it
     * reached the game as a second A, and the wireless entry did not open (a quick second ×; at ~23
     * fps a normal one: audit, two PPSSPP) */
    static u32 swallow;
    swallow &= k;
    k &= ~swallow;
    if (mp_go) {
        swallow |= k & 1;
        return --mp_go == 1 ? 0 : (mp_go ? 1 : 0);
    }
    if (cursor != 1 || !plat_net_available()) return mp_open = 0, k;
    /* the game's main menu under the open panel gets no keys and counts the player idle (its object
     * *0x0217B320, +0x4C: frames since the last key, 0 on any press): its title demo started 10 s in and
     * closed the panel, a room key half typed. On the DS the MULTIPLAYER screens never start it
     * (py-desmume, 90 s idle). Held at 0 while the panel is open */
    if (mp_open) {
        u32 mo = rd32(0x0217B320u);
        if (is_ram_ptr(mo) && rd32(mo + 0x4C) < 0x10000u) wr32(mo + 0x4C, 0);
    }
    if (!mp_open) {
        if (!(edge & 1)) return k;
        mp_open = 1, mp_col = -1;
        return 0;
    }
    if (mp_col >= 0) { /* typing the room */
        if (edge & 0x10) mp_col = (mp_col + 1) % 4;
        if (edge & 0x20) mp_col = (mp_col + 3) % 4;
        if (edge & 0x40) mp_key[mp_col] = (u8)((mp_key[mp_col] + 1) & 15);
        if (edge & 0x80) mp_key[mp_col] = (u8)((mp_key[mp_col] + 15) & 15);
        if (edge & 2) mp_col = -1;
        if (edge & 1) {
            plat_net_choose(1, 0, mp_key); /* NET_WANT_KEY */
            mp_open = 0, mp_col = -1, mp_go = 3;
        }
        return 0;
    }
    if (edge & 0x80) mp_row = (mp_row + 1) % 3;
    if (edge & 0x40) mp_row = (mp_row + 2) % 3;
    if (edge & 2) mp_open = 0;
    if (edge & 1) {
        if (mp_row == 2) mp_col = 0;
        else {
            plat_net_choose(mp_row == 1, 1, mp_key); /* nearby, or quick match (NET_WANT_QUICK) */
            mp_open = 0, mp_go = 3;
        }
    }
    return 0;
}

static int menu_scene_blank; /* the main menu drawn before the game's own menu is up: no DS picture */
static void screen_main_menu(int cur, int main_top, void (*draw3d)(const Place *)) {
    if (mp_open) {
        mp_panel(main_top, draw3d);
        return;
    }
    /* only what the port has: single player on top (multiplayer under it when net.prx is there),
     * records and options below as the DS has them (records left, options right); the cursor skips
     * the wireless entries the port does not have */
    header("MAIN MENU", 0);
    lay_box(208, 30, 264, 218); /* (the audit's margin check, as stage() gives it) */
    cartridge(main_top ? 0 : 1, draw3d, !menu_scene_blank); /* the game's top screen as a game card's label */
    struct { int id; float x, y, w, h; const char *name, *sub; } t[4] = {
        {0, 212, 50, 256, 104, "SINGLE PLAYER", "RACES, BATTLE, MISSIONS"},
        {4, 212, 170, 126, 70, "RECORDS", "BEST TIMES"},
        {3, 342, 170, 126, 70, "OPTIONS", "SETTINGS"},
        {1, 212, 110, 256, 50, "MULTIPLAYER", "NEARBY OR ONLINE"},
    };
    int n = plat_net_available && plat_net_available() ? 4 : 3; /* (declared weak above) */
    if (main_menu_art(cur, n == 4)) { /* the game's own entries, MULTIPLAYER with net.prx */
        footer(pr_select_back, 2);
        return;
    }
    if (n == 4) t[0].h = 52; /* without the image's art: single player and multiplayer share the big tile's place */
    for (int i = 0; i < n; i++) {
        int on = t[i].id == cur, big = i == 0 && n == 3, wide = i == 0 || i == 3;
        tile(t[i].x, t[i].y, t[i].w, t[i].h, on);
        text(t[i].x + 14, t[i].y + (big ? 34 : wide ? 8 : 18), wide ? 2 : 1.5f, t[i].name, on ? C_YEL : C_WHT, AL_LEFT, 1);
        text(t[i].x + 14, t[i].y + (big ? 72 : wide ? 32 : 42), 1, t[i].sub, C_DIM, AL_LEFT, 0);
    }
    footer(pr_select_back, 2);
}

/* the title scene outside the main menu, and the first-run name dialogs (scene 11): the top
 * screen fills the middle; when the touch screen holds a dialog it sits over it as a card */
static void screen_title(int sc, int main_top, void (*draw3d)(const Place *)) {
    int top = main_top ? 0 : 1, bot = !top;
    int top_on = (IO32(top ? 0x1000 : 0) & 0x1F00) != 0;
    rect(0, 0, 480, 272, C_DEEP);
    if (sc == 0 && top_on) {
        /* the title fills the 16:9 screen: the logo screen at the full width, cropped top and
         * bottom (the copyright line it loses is drawn again) */
        const float k = 480.0f / 256.0f;
        Place p = {0, 136 - 96 * k, k, k};
        bg_ge_draw(top, &p, top ? 0 : draw3d);
        fonts_load();
        if (nf_mid.ok && nf_mid.width[96]) text(470, 258, 1, "\x80" "2005 NINTENDO", C_WHT, AL_RIGHT, 1); /* the fonts' own copyright sign */
        else {
            text(470, 258, 1, "2005 NINTENDO", C_WHT, AL_RIGHT, 1);
            float cx = 470 - text_w("2005 NINTENDO", 1) - 7, cy = 262; /* (drawn, without the image's fonts) */
            disc(cx, cy, 5, C_DEEP), disc(cx, cy, 4, C_WHT), disc(cx, cy, 3, C_DEEP);
            disc(cx, cy, 1.8f, C_WHT), rect(cx, cy - 1, 2.5f, 2, C_DEEP);
        }
    } else if (top_on || sc != 0) {
        fit_screen(top, 0, 0, 480, 272, draw3d);
    }
    u32 dlg = rd32(0x0217D3D0);
    /* the yes/no dialog object is the game's for every question: only the name scene's (and its
     * first frames, the scene id still the title's) are the first run's */
    if (sc == 11 || (sc == 0 && !top_on && is_ram_ptr(dlg) && rd32(dlg + 0x2C) <= 1)) {
        /* First run: one WELCOME card for the whole name scene, the game's yes/no questions (the
         * dialog object at *0x0217D3D0, +0x2C the choice) answered behind it by ui_filter_keys;
         * the name is the profile's (the PSP's nickname, plat_user_profile) */
        background();
        header("WELCOME", 0);
        char name[24] = {0};
        for (int i = 0, n = g_main[0x3FFC80 + 0x1A]; i < n && i < 10; i++) {
            u32 ch = g_main[0x3FFC86 + i * 2] | g_main[0x3FFC87 + i * 2] << 8;
            name[i] = ch >= 32 && ch < 127 ? (char)ch : '?';
        }
        char hi[40];
        snprintf(hi, sizeof hi, "HI, %s!", name[0] ? name : "THERE");
        info_box(64, 42, 352, 200); /* the game's text window */
        text(240, 82, 2, hi, C_YEL, AL_CENTER, 1);
        text(240, 124, 1.5f, "THIS NAME IS SHOWN", C_WHT, AL_CENTER, 0);
        text(240, 144, 1.5f, "IN RACES.", C_WHT, AL_CENTER, 0);
        static int bad_save = -1; /* asked once per WELCOME card */
        static u32 card_seen;
        if (g_frame - card_seen > 2) bad_save = -1;
        card_seen = g_frame;
        if (bad_save < 0) bad_save = plat_save_recovered ? plat_save_recovered() : 0;
        if (bad_save) { /* the old save could not be read: the platform keeps a copy (E1) */
            text_fit(240, 162, 1, "YOUR OLD SAVE COULD NOT BE READ.", C_YEL, AL_CENTER, 0, 320);
            text_fit(240, 175, 1, "A COPY IS KEPT.", C_YEL, AL_CENTER, 0, 320);
        }
        if (!dialog_button(160, 200, 160, "OK", !welcome_ok)) { /* pressed: the game's questions are being answered (U2) */
            tile(182, 196, 116, 34, !welcome_ok);
            text(240, 207, 1.5f, "OK", C_YEL, AL_CENTER, 1);
        }
        if (welcome_ok) loading_mark(464, 256, C_WHT);
        static const Prompt pr[] = {{B_CROSS, "OK"}};
        footer(pr, 1);
        return;
    }
    if (sc == 11 || !top_on) {
        if (top_on) rect(0, 0, 480, 272, 0x90200A05);
        rrect(84, 30, 312, 212, 8, C_EDGE, C_EDGE);
        fit_screen(bot, 88, 34, 304, 204, draw3d);
    } else if (sc == 0) {
        if ((g_frame / 30) & 1) text(240, 220, 2, "PRESS START", C_YEL, AL_CENTER, 1);
    }
}

/* LOADING and three turning dots, right-aligned at (x, y): a wait that moves */
static void loading_mark(float x, float y, u32 c) {
    /* in the game's lettering (marioFont with its own outline), its three dots stepping yellow; the
     * plain discs and window font only without the image's fonts */
    fonts_load();
    if (nf_title.ok) {
        text(x - 40, y - 6, 2, "LOADING", c == C_NAVY ? C_LETTER : C_WHT, AL_RIGHT, 0);
        for (int i = 0; i < 3; i++) {
            int on = (int)((g_frame / 8) % 3) == i;
            text(x - 31 + i * 10, y - 6 - (on ? 2 : 0), 2, ".", on ? C_YEL : C_WHT, AL_LEFT, 0);
        }
        return;
    }
    text(x - 40, y - 6, 1.5f, "LOADING", c, AL_RIGHT, 0);
    for (int i = 0; i < 3; i++) {
        int on = (int)((g_frame / 8) % 3) == i;
        disc(x - 28 + i * 12, y, on ? 3.5f : 2.5f, on ? C_YEL : c);
    }
}

/* MASTER_BRIGHT of the top engine as a veil over the whole screen (the menus' fades) */
static void fade(int main_top) {
    u16 mb = IO16((main_top ? 0 : 0x1000) + 0x6C);
    int mode = mb >> 14, f = mb & 31;
    if (f > 16) f = 16;
    if ((mode == 1 || mode == 2) && f) rect(0, 0, 480, 272, (mode == 1 ? 0xFFFFFFu : 0) | (u32)(f * 255 / 16) << 24);
    /* the screen faded out while the game loads the next one: a small LOADING with turning dots in
     * the corner, so a long load does not look like a hang (the user's Go notes) */
    static u32 faded_since, faded_seen;
    if (lay_on > 0) { /* test runs: the fade's register whenever it changes */
        static u16 last_mb = 0xFFFF;
        if (mb != last_mb) last_mb = mb, plat_log("FADE %u mb %04x scene %d screen %d\n", g_frame, mb, ui_scene(), ui_menu_screen());
    }
    /* only a full fade-out: a screen the game merely dims (a question waiting for ×) is not a load */
    if ((mode == 1 || mode == 2) && f >= 16) {
        if (g_frame - faded_seen > 2) faded_since = g_frame;
        faded_seen = g_frame;
        if (g_frame - faded_since > 20) {
            loading_mark(464, 256, mode == 1 ? C_NAVY : C_WHT);
        }
    }
}

/* The lobby: one panel for every way in (quick race, friends' room, nearby) while wm.c steps the
 * game's group screens underneath. Left: where things are (connecting, finding, the countdown);
 * right: who is in (online, the room's players from the node; nearby, the count). */
static void screen_lobby(const WmLobby *lb) {
    extern NetRoom g_net_room;
    static const char *const mode_name[4] = {"", "QUICK RACE", "FRIENDS' ROOM", "NEARBY"};
    header("MULTIPLAYER", lb->mode == 2 ? 0 : mode_name[lb->mode]);
    if (lb->mode == 2 && net_ready()) { /* the room's key, as its icons */
        key_icons_load();
        text(372, 11, 1, "ROOM", C_DIM, AL_RIGHT, 0);
        for (int i = 0; i < 4; i++) {
            const Sprite *ic = &key_icons[g_net_room.key[i] & 15];
            if (ic->tex) sprite_draw(ic, 378 + i * 22, 4, 20, 20);
        }
    }
    stage();
    /* left: the state, large */
    info_box(14, 44, 176, 196); /* the game's text window */
    const char *big = "", *small = "";
    char t[48], t2[48];
    switch (lb->phase) {
    case LOBBY_CONNECTING: big = "CONNECTING", small = lb->mode == 3 ? "LOOKING AROUND" : "TO THE SERVER"; break;
    case LOBBY_FAILED:
        big = "NO CONNECTION", small = lb->mode == 3 ? "NO WIRELESS" : "CHECK THE WI-FI SETTINGS";
        if (!lb->setup && strstr(lb->note, "SERVER DOES NOT")) small = "THE SERVER DOES NOT ANSWER"; /* (the Wi-Fi is up) */
        if (lb->setup && lb->note[0]) big = strncmp(lb->note, "ONLINE", 6) ? "NO CONNECTION" : "NO SERVER", small = lb->note;
        break;
    case LOBBY_FINDING: big = "FINDING", small = "A GROUP TO JOIN"; break;
    case LOBBY_MAKING: big = "MAKING", small = "A GROUP"; break;
    case LOBBY_JOINING: big = "JOINING", small = "THE GROUP"; break;
    case LOBBY_WAITING: big = "WAITING", small = "FOR RACERS"; break;
    case LOBBY_READY:
        if (lb->mode == 1) {
            snprintf(t, sizeof t, "%d", lb->countdown);
            big = "STARTS IN", small = t;
        } else big = "READY", small = "START WHEN ALL ARE IN";
        break;
    case LOBBY_IN_GROUP:
        if (lb->mode == 1 && lb->countdown > 0) {
            snprintf(t, sizeof t, "%d", lb->countdown);
            big = "STARTS IN", small = t;
        } else if (lb->votes) big = "GET READY", small = "";
        else big = "IN THE GROUP", small = lb->mode == 1 ? "WAITING FOR RACERS" : "THE HOST STARTS";
        break;
    case LOBBY_SETTING_UP: big = "GET READY", small = "SETTING UP THE RACE"; break;
    case LOBBY_LEAVING: big = "LEAVING", small = ""; break;
    }
    text_fit(102, 104, 2, big, C_YEL, AL_CENTER, 1, 160);
    int number = (lb->phase == LOBBY_READY || lb->phase == LOBBY_IN_GROUP) && lb->mode == 1 && lb->countdown > 0;
    text_fit(102, 132, number ? 3 : 1.5f, small, C_WHT, AL_CENTER, 1, 160);
    (void)t2;
    /* right: the racers; online the count is the room list's drawn below (the game's own count is
     * already one less on the LEAVING frame while the list still has the leaver) */
    int online = lb->mode != 3 && g_net_room.members > 0;
    int n = online ? (g_net_room.members < 8 ? g_net_room.members : 8) : lb->players;
    snprintf(t, sizeof t, "RACERS %d/8", n > 0 ? n : 1);
    text(212, 46, 1.5f, t, C_WHT, AL_LEFT, 1);
    int rows = 0;
    if (online) { /* online: the room's players by name */
        for (int i = 0; i < g_net_room.members && i < 8; i++) {
            char nm[12];
            int k = 0;
            for (; k < 10; k++) {
                u32 c = g_net_room.member_name[i][2 * k] | g_net_room.member_name[i][2 * k + 1] << 8;
                if (!c) break;
                nm[k] = c >= 32 && c < 127 ? (char)c : '?';
            }
            nm[k] = 0;
            float y = 68 + rows * 22;
            u32 r = g_net_room.member_rating[i];
            const char *tier = r > 1800 ? "STAR" : r > 1600 ? "PRO" : r >= 1400 ? "RACER" : "ROOKIE"; /* the level, as a word */
            tile(212, y, 256, 21, g_net_room.member_id[i] == net_console_id()); /* the game's bar, lit for you */
            text_fit(222, y + 6, 1, nm, g_net_room.member_id[i] == net_console_id() ? C_YEL : C_WHT, AL_LEFT, 0, 160);
            int rdy = lb->votes && wm_member_ready(g_net_room.member_id[i]);
            text(458, y + 6, 1, rdy ? "READY" : tier, rdy ? RGB(0x80, 0xF0, 0x90) : C_DIM, AL_RIGHT, 0);
            rows++;
        }
    } else {
        for (int i = 0; i < (n > 0 ? n : 1) && i < 8; i++) {
            float y = 68 + rows * 22;
            tile(212, y, 256, 21, i == 0); /* the game's bar, lit for you */
            text(222, y + 6, 1, i == 0 ? "YOU" : "RACER", i == 0 ? C_YEL : C_WHT, AL_LEFT, 0);
            rows++;
        }
    }
    static const Prompt p_host[] = {{B_CROSS, "START"}, {B_CIRCLE, "LEAVE"}};
    static const Prompt p_wait[] = {{B_CIRCLE, "LEAVE"}};
    if (lb->votes) { /* a quick race: ready, or 30 s more (wm.c) */
        Prompt p[3];
        int np = 0;
        if (lb->waits > 0) p[np++] = (Prompt){B_TRIANGLE, "WAIT 30 S MORE"};
        p[np++] = (Prompt){B_CROSS, lb->ready ? "NOT READY" : "READY"};
        p[np++] = (Prompt){B_CIRCLE, "LEAVE"};
        text_fit(102, 176, 1, lb->ready ? "WAITING FOR THE OTHERS" : "STARTS WHEN ALL ARE READY", C_WHT, AL_CENTER, 0, 160);
        footer(p, np);
        return;
    }
    int can_start = lb->phase == LOBBY_READY && lb->mode != 1;
    footer(can_start ? p_host : p_wait, can_start ? 2 : 1);
}

/* After the finish outside the Grand Prix the race stays on its top-screen path while the game puts
 * its menu (retry, change course, save ghost, quit...) on the DS's bottom screen, which that path
 * never shows: so once the race is over there, the bottom screen is drawn as a panel on the right,
 * the race still behind (audit X2). Called by the race path after its HUD. */
static u32 tt_panel_frame = 0xFFFF0000u;
/* the race path skips the game's sprites while our time trials finish panel shows (main.c) */
int ui_race_hide_objs(void) { return g_frame - tt_panel_frame <= 2; }
void ui_race_post(void (*draw3d)(const Place *)) {
    if (ui_scene() == 2 && g_frame < quit_cover_until) { /* quitting: the template, not the live race (X4) */
        ui_init();
        sceGuDisable(GU_DEPTH_TEST);
        background();
        menu_scene_blank = 1, screen_main_menu(0, IO16(0x304) & 0x8000, draw3d), menu_scene_blank = 0;
        return;
    }
    if (ui_scene() != 2 || !race_over() || last_mode == 0 || last_mode < 0) return;
    static u32 since, seen;
    if (g_frame - seen > 2) since = g_frame;
    seen = g_frame;
    u32 ids[8];
    int sel, count = race_menu_items(ids, &sel);
    /* the panel once the menu after the finish holds the selection (the manager's menus 1-3), or
     * 2.5 s on: before that the bottom screen still shows the race map (audit nit) */
    static int tt_menu_seen; /* the menu after the finish has been up: the replay's panel does not come back
                              * while the game leaves for the course list (it flashed for ~2 s) */
    if (race_menu_index >= 1) tt_menu_seen = 1;
    if (since == g_frame) tt_menu_seen = 0; /* a new finish */
    if (race_menu_index < 1 && last_mode == 1 && tt_course >= 0 && !tt_menu_seen) {
        /* time trials after GOAL: the replay runs until × (no end of its own); the DS bottom screen
         * lists the course's five best times and its best lap there, which ours replaced: the same
         * from the save, the run just driven marked, and the way on */
        ui_init();
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        /* below the item box; the game's own sprites (GOAL, its time, splits and gap digits, which
         * slid in beside and under this) are not drawn while it is up (ui_race_hide_objs, main.c):
         * everything they said is here */
        tt_panel_frame = g_frame;
        /* the replay behind dimmed: the game's GOAL! is 3D (not among the sprites skipped) and its
         * end showed beside the panel as if ours */
        rect(0, 34, 480, 218, 0xB0100804);
        const float Y = 66;
        info_box(12, Y, 304, 170);
        frame_rect(12, Y, 304, 170, 1, C_EDGE);
        text(110, Y + 8, 1.5f, "BEST TIMES", C_YEL, AL_CENTER, 1);
        u32 res = rd32(RESULTS), rec = res + 0x20; /* the player is racer 0 */
        u32 my_ms = rd16(rec + 0x14), my_mi = rd8(rec + 0x16), my_se = rd8(rec + 0x17);
        static const char *const rk[5] = {"1ST", "2ND", "3RD", "4TH", "5TH"};
        /* this run's row: the first of the course's five the game changed at the finish (the save's
         * records against their copy from while the race ran); none when the run made no record */
        int new_row = -1;
        for (int r = 0; r < 5 && new_row < 0 && tt_rows_ok; r++)
            if (tt_row_word(r) != tt_rows_before[r]) new_row = r;
        for (int r = 0; r < 5; r++) {
            char t[16];
            u32 off = 0x804 + (u32)(r * 32 + tt_course) * 28;
            const char *v = tt_record(off, t);
            int is_me = r == new_row;
            float y = Y + 30 + r * 22;
            if (is_me) rrect(20, y - 3, 180, 19, 4, C_YEL, C_YEL);
            text(30, y + 1, 1.5f, rk[r], is_me ? C_DEEP : C_WHT, AL_LEFT, 0);
            text(196, y + 1, 1.5f, v, is_me ? C_DEEP : C_WHT, AL_RIGHT, 0);
        }
        char bl[16];
        text(30, Y + 148, 1, "BEST LAP", C_DIM, AL_LEFT, 0);
        text(196, Y + 146, 1.5f, tt_record(0x1984 + (u32)tt_course * 28, bl), C_WHT, AL_RIGHT, 0);
        /* the run just driven: its time, its laps and, against a ghost, the gap at the line (H4: the
         * ghost's total at race setup +0x3E8), in the HUD's colours */
        rect(208, Y + 8, 1, 154, C_EDGE);
        char t2[24];
        snprintf(t2, sizeof t2, "%u:%02u.%03u", my_mi > 9 ? 9 : my_mi, my_se % 60, my_ms % 1000);
        text(262, Y + 10, 1, "THIS RUN", C_DIM, AL_CENTER, 0);
        text(262, Y + 24, 1.5f, t2, C_WHT, AL_CENTER, 0);
        for (int l = 0; l < 3; l++) {
            u32 e = rec + (u32)l * 4;
            u32 lms = rd16(e), lmi = rd8(e + 2), lse = rd8(e + 3);
            if (!lms && !lmi && !lse) break;
            snprintf(t2, sizeof t2, "L%d %u:%02u.%03u", l + 1, lmi > 9 ? 9 : lmi, lse % 60, lms % 1000);
            text(262, Y + 46 + l * 14, 1, t2, C_WHT, AL_CENTER, 0);
        }
        u32 rs = rd32(0x021759A0);
        if (cfg_tt_splits() && is_ram_ptr(rs) && rd8(rs + 0x3D0) == 2 && rd32(rs + 0x3E8)) { /* (TT SPLITS off: no gap) */
            u32 g = rs + 0x3E8;
            s32 d = (s32)(my_mi * 60000 + my_se * 1000 + my_ms) - (s32)(rd8(g + 2) * 60000 + rd8(g + 3) * 1000 + rd16(g));
            s32 a = d < 0 ? -d : d;
            snprintf(t2, sizeof t2, "%c%d.%03d", d < 0 ? '-' : '+', (int)(a / 1000) % 1000, (int)(a % 1000));
            text(262, Y + 104, 1, "VS GHOST", C_DIM, AL_CENTER, 0);
            text(262, Y + 118, 1.5f, t2, d < 0 ? RGB(120, 255, 140) : RGB(255, 130, 120), AL_CENTER, 0);
        }
        static const Prompt pc[] = {{B_CROSS, "CONTINUE"}};
        footer(pc, 1);
        return;
    }
    if (race_menu_index < 1 && (last_mode == 1 || last_mode == 4 || g_frame - since < 150)) return; /* TT, missions: the tiles come with their menu */ /* the menu after the finish is up, or 2.5 s on */
    post_panel_frame = g_frame;
    ui_init();
    sceGuDisable(GU_DEPTH_TEST);
    bg_ge_begin();
    static int pm_log = -1, tiles = -1; /* test switches: mkds_postmenu_log, mkds_post_tiles (off) */
    if (pm_log < 0) {
        char path[300];
        snprintf(path, sizeof path, "%s/mkds_postmenu_log", plat_game_dir());
        SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        pm_log = fd >= 0;
        if (fd >= 0) sceIoClose(fd);
        snprintf(path, sizeof path, "%s/mkds_post_tiles", plat_game_dir());
        fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        tiles = fd >= 0;
        if (fd >= 0) sceIoClose(fd);
    }
    if (pm_log) {
        static u32 last;
        u32 h = (u32)count * 977 + (u32)sel;
        for (int i = 0; i < count; i++) h = h * 31 + ids[i];
        if (h != last) {
            last = h;
            plat_log("POSTMENU %u mode %d sel %d:", g_frame, last_mode, sel);
            for (int i = 0; i < count; i++) plat_log(" %u", ids[i]);
            plat_log("\n");
        }
    }
    /* our tiles for the menu after the finish: on in time trials and missions (their items all
     * named and checked), elsewhere only with the test switch; the DS screen otherwise */
    if (last_mode == 1 && tt_menu_hidden) { /* the time trials' menu hidden to watch the replay (△) */
        static const Prompt ph[] = {{B_CROSS, "ANY BUTTON: MENU"}};
        footer(ph, 1);
        return;
    }
    if (count > 0 && race_menu_index >= 1) { /* every mode's menu after the finish, when all its items are named */
        char lab[6][48];
        int known = 1;
        for (int i = 0; i < count && i < 6; i++) known &= race_menu_label(ids[i], lab[i], sizeof lab[i]);
        if (known) {
            info_box(208, 38, 264, 210);
            for (int i = 0; i < count && i < 6; i++) {
                float y = 52 + i * 32;
                int on = (int)ids[i] == sel || (sel <= 0 && i == 0);
                tile(222, y, 236, 26, on);
                text(340, y + 8, 1.5f, lab[i], on ? C_YEL : C_WHT, AL_CENTER, 1);
            }
            /* ○ does nothing in the menus after the finish: not offered */
            static const Prompt pt[] = {{B_TRIANGLE, "HIDE MENU"}, {B_CROSS, "SELECT"}};
            static const Prompt ps[] = {{B_CROSS, "SELECT"}};
            if (last_mode == 1) footer(pt, 2); /* time trials: the menu can be hidden to watch the replay */
            else footer(ps, 1);
            return;
        }
    }
    if (last_mode == 4 && race_menu_index < 1) { /* missions: MISSION CLEAR!/FAILED! holds until a button, the
                                                    * DS's bottom screen keeping its map with no prompt (host:
                                                    * 75 s and on); the strip says what the button does */
        static const Prompt pm[] = {{B_CROSS, "NEXT"}};
        if (!tt_menu_seen) footer(pm, 1);
        return;
    }
    if (last_mode == 2 && race_menu_index < 1) { /* VS: our results until its menu comes (not again once it has
                                                    * been up: leaving, the results flashed back) */
        if (!tt_menu_seen) vs_results_panel();
        return;
    }
    if (last_mode == 3 && race_menu_index < 1) { /* balloon battle: ours as well */
        if (!tt_menu_seen) battle_results_panel(since);
        return;
    }
    int main_top = IO16(0x304) & 0x8000;
    const Place pb = DS_BOX; /* the DS screen at one scale: it filled 264 x 194, 3% wider than tall */
    rrect(204, 42, 272, 202, 6, C_EDGE, C_EDGE);
    sceGuScissor(208, 46, 264, 194);
    bg_ge_draw(main_top ? 1 : 0, &pb, main_top ? 0 : draw3d);
    sceGuScissor(0, 0, 480, 272);
    footer(pr_select_back, 2);
}

/* the game's "OK?" after a first × (it sits on the bottom screen our panel covers), in our words:
 * a card over the right panel's foot and × START / ○ BACK in the footer */
/* the quit question over VS's cup screen or the battle's arena screen after a race (vsq_ask, ui_filter_keys2) */
static void quit_mode_card(const char *q, const char *sub) {
    rect(0, 0, 480, 272, 0x90200A05);
    boxes_reset();
    info_box(96, 80, 288, 120);
    text(240, 100, 1.5f, q, C_WHT, AL_CENTER, 1);
    text(240, 122, 1, sub, C_DIM, AL_CENTER, 0);
    static const char *const ans[2] = {"NO", "YES"};
    for (int i = 0; i < 2; i++) {
        int on = i == vsq_yes;
        if (dialog_button(124 + i * 124, 154, 108, ans[i], on)) continue;
        tile(124 + i * 124, 150, 108, 32, on);
        text(178 + i * 124, 160, 1.5f, ans[i], on ? C_YEL : C_WHT, AL_CENTER, 1);
    }
    static const Prompt pq[] = {{B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
    footer(pq, 2);
}
/* The game's CONTINUE / DISCONNECT: what ○ asks on every screen of a group (the game select, and the driver, kart,
 * cup and course screens) on the DS's bottom screen, which our screens cover: the player could not leave the
 * multiplayer menus (24.12.2026). The list object at *0x0217D3D4: +4 it is up, +0x18 its cursor (host, RAM
 * compared before, on each row and after); the game takes up/down, × and ○ itself (net_question_keys). */
static int net_question_up(void) {
    u32 o = ui_scene() == 1 && wm_session_active() ? rd32(0x0217D3D4) : 0;
    return is_ram_ptr(o) && rd32(o + 4) == 1 && rd32(o + 8) == 1;
}
void ui_leave_card(void);
static void net_question_card(void) {
    int cur = (int)rd32(rd32(0x0217D3D4) + 0x18);
    rect(0, 0, 480, 272, 0xB0200A05);
    boxes_reset();
    info_box(96, 60, 288, 156);
    text(240, 78, 1.5f, "LEAVE THE GROUP?", C_YEL, AL_CENTER, 1);
    static const char *const ans[2] = {"STAY", "LEAVE"};
    for (int i = 0; i < 2; i++) {
        float y = 112 + i * 46;
        if (dialog_button(140, y, 200, ans[i], i == cur)) continue;
        tile(140, y - 4, 200, 34, i == cur);
        text(240, y + 7, 1.5f, ans[i], i == cur ? C_YEL : C_WHT, AL_CENTER, 1);
    }
    static const Prompt p[] = {{B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
    footer(p, 2);
}
static void confirm_card_at(const char *q, float x, float y, float w);
static void confirm_card(const char *q) { confirm_card_at(q, 222, 204, 236); }
/* the card at (x, y), w wide: the arena list has bars down to the footer, so its card sits at the
 * left under the arena's picture and name */
static void confirm_card_at(const char *q, float x, float y, float w) {
    nboxes = 0; /* the card sits over the screen's tiles: its own box sets the room, not a tile's */
    info_box(x, y, w, 34); /* the game's text window */
    text(x + w / 2, y + 10, 1.5f, q, C_YEL, AL_CENTER, 1);
    static const Prompt pc[] = {{B_CROSS, "START"}, {B_CIRCLE, "BACK"}};
    footer_card = 2;
    footer(pc, 2);
    footer_card = 0;
}

int ui_menu_draw(void (*draw3d)(const Place *)) {
    int sc = ui_scene();
    boxes_reset();
    if (hidden_question()) {
        ui_init();
        int top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        fit_screen(top ? 1 : 0, 8, 8, 464, 240, top ? 0 : draw3d);
        footer(pr_select_back, 2);
        fade(top);
        return 1;
    }
    if (sc == 1) item_icons_load(), sg_faces_load(); /* the race HUD's item icons and Shy Guy's race faces, read before any race */
    if (sc == 2) { /* the race's 2D screens are up: the pause menu */
        /* the race scene's first frames still have the loading screen's 2D layers on, before the race
         * turns them off: not a pause. Left black, as the fade the race comes out of (the PAUSE panel
         * was drawn there for a frame: every race start in the audit's dumps of 22.10 and 25.11) */
        if (g_frame - race_scene_at < 30 && !race_over()) return 1;
        race_menu_at = g_frame;
        ui_init();
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        if (race_over()) screen_results(draw3d);
        else if (online_race && !wm_session_active()) screen_link_ended(draw3d);
        else screen_pause(draw3d);
        return 1;
    }
    static int boot_seen; /* the game has shown its first screen (the Nintendo logo) */
    if (sc == 9) { /* boot: the Nintendo logo and the notices, one DS screen on black */
        boot_seen = 1;
        ui_init();
        int main_top = IO16(0x304) & 0x8000, top = main_top ? 0 : 1;
        int top_on = (IO32(top ? 0x1000 : 0) & 0x1F00) != 0, bot_on = (IO32(top ? 0 : 0x1000) & 0x1F00) != 0;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        rect(0, 0, 480, 272, 0xFF000000);
        if (top_on || bot_on) fit_screen(top_on ? top : !top, 0, 0, 480, 272, draw3d);
        fade(main_top);
        return 1;
    }
    if (sc == 0 || sc == 11) {
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        if (!boot_seen && g_frame < 600) { /* the first frames read scene 0 before the game sets 9: black, not the menus' checker */
            rect(0, 0, 480, 272, 0xFF000000);
            return 1;
        }
        int mm = sc == 0 ? main_menu_cursor() : -1;
        /* scene 0 entered from anywhere but the boot (options, records, the name scene, a race quit,
         * the lobby...) is the way back to the main menu: never the title (it flashed) until the menu
         * is up; from the boot, and once the menu has been up (○ from it goes to the title), the
         * screens are the game's */
        /* the menu comes whole, as the original fades its buttons and its picture in together: the
         * game fades its screens out to black and in again (master brightness, host: the logo shows
         * as the fade-in starts, the buttons a few frames later); until that fade-in has begun the
         * cover is the bare template, our menu then fading in with the game's picture (fade()) */
        u16 mb = IO16((main_top ? 0 : 0x1000) + 0x6C);
        int lifting = (mb >> 14) != 2 || (mb & 31) < 16; /* not held at full black */
        if (mm >= 0 && lifting) cover_menu = 0;
        if (sc == 0 && cover_menu) {
            background();
            header("MAIN MENU", 0);
            footer(0, 0);
        } else if (mm >= 0) {
            background();
            screen_main_menu(mm, main_top, draw3d);
        } else {
            screen_title(sc, main_top, draw3d);
        }
        fade(main_top);
        return 1;
    }
    static u32 last_opt; /* the options object stays where it was while the pointer is cleared */
    if (sc != 7) last_opt = 0; /* a new visit: the last one's is freed memory */
    u32 opt = sc == 7 ? rd32(0x021A9BB4) : 0;
    if (is_ram_ptr(opt)) last_opt = opt;
    /* the game's own SETTINGS page is no longer offered (SOUND is ours): this stays for nothing but a
     * stale options pointer, so not while EDIT or EMBLEM (whose objects reuse its memory) are up (N4) */
    int edit_up = is_ram_ptr(rd32(0x021A9BCC)) || is_ram_ptr(rd32(0x021A9BDC));
    if (sc == 7 && snd_saving) { /* the game's SETTINGS page saving under our SOUND page */
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        sound_page();
        fade(main_top);
        return 1;
    }
    if (sc == 7 && !edit_up && !is_ram_ptr(opt) && is_ram_ptr(last_opt) && rd32(last_opt) == 2 && rd32(last_opt + 8) <= 2) {
        /* 23: settings (the options object's state 2): +8 the row (sound, locate friend, OK),
         * +0xC sound, +0x10 locate friend (0 on) */
        static const char *const snd[3] = {"SURROUND", "STEREO", "HEADPHONES"};
        int row = (int)rd32(last_opt + 8), sv = (int)rd32(last_opt + 0xC), lf = (int)rd32(last_opt + 0x10);
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        header("OPTIONS", "SETTINGS");
        (void)lf;
        const char *lab[1] = {"SOUND"}, *val[1] = {snd[sv >= 0 && sv < 3 ? sv : 0]};
        for (int i = 0; i < 1; i++) { /* Locate Friend (Nintendo WFC) is not shown; the cursor skips it */
            float y = 60 + i * 56;
            int on = i == row;
            tile(80, y, 320, 44, on);
            if (i == 1) rrect(80, y, 320, 44, 4, 0x90806050, 0x90806050); /* greyed: Nintendo WFC */
            text(98, y + 16, 1.5f, lab[i], on ? C_YEL : C_WHT, AL_LEFT, 1);
            float vx = picker_arrows(250, 80 + 320, y + 22, on); /* the game's arrows, inside the bar */
            text(vx, y + 16, 1.5f, val[i], on ? C_WHT : C_DIM, AL_CENTER, 0);
        }

        tile(192, 196, 96, 28, row == 2);
        text(240, 205, 1.5f, "OK", row == 2 ? C_YEL : C_WHT, AL_CENTER, 1);
        footer(pr_select_back, 2);
        arrows_hint("CHANGE");
        fade(main_top);
        return 1;
    }
    static u32 opt_gone_at;
    if (is_ram_ptr(opt)) opt_gone_at = g_frame;
    if (sc == 7 && !edit_up && !is_ram_ptr(opt) && is_ram_ptr(last_opt) && rd32(last_opt) != 2 && g_frame - opt_gone_at < 24) {
        /* the frames between the options list and one of its pages (A9): the template, not the
         * DS screens; after that the page shows (the erase confirmation, for one) */
        ui_init();
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        header("OPTIONS", 0);
        footer(pr_select_back, 2);
        fade(IO16(0x304) & 0x8000);
        return 1;
    }
    if (sc == 7 && is_ram_ptr(opt) && rd32(opt + 8) <= 2) {
        /* 23: options. Cursor at +8 of the options object (pointer at 0x021A9BB4, cleared while a
         * sub-screen is open): 0 settings, 1 edit (name, emblem), 2 erase data */
        /* the game's rows 0 settings and 2 erase data, then ours; its row 1 (edit) is passed over */
        static const char *const name[5] = {"SOUND", "NAME & EMBLEM", "CONTROLS", "RACE SCREEN", "RACES"};
        static const char *const sub[5] = {"MUSIC AND SOUND EFFECTS", "YOUR NICKNAME, YOUR KART'S EMBLEM", "BUTTONS, AUTO GAS", "MAP, PLACES, SPEED, ALERTS", SHYGUY_OFFERED ? "VS RULES, SHY GUY" : "VS RULES"};
        int gc = (int)rd32(opt + 8);
        int cur = ours_row ? 1 + ours_row : gc == 0 ? 0 : gc == 1 ? 1 : -1;
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        if (page_open == 2) {
            sound_page();
            fade(main_top);
            return 1;
        }
        if (page_open == 3) {
            vs_page();
            fade(main_top);
            return 1;
        }
        if (page_open) {
            settings_page();
            fade(main_top);
            return 1;
        }
        header("OPTIONS", 0);
        for (int i = 0; i < 5; i++) { /* (layout: five rows; the look thread's to restyle) */
            float y = 42 + i * 41;
            int on = i == cur;
            tile(80, y, 320, 38, on);
            text(100, y + 7, 2, name[i], on ? C_YEL : C_LETTER, AL_LEFT, 0); /* the game's lettering, as its bars' */
            text(100, y + 24, 1, sub[i], C_DIM, AL_LEFT, 0);
        }
        footer(pr_select_back, 2);
        fade(main_top);
        return 1;
    }
    u32 rec = sc == 8 ? rd32(0x021A9BD0) : 0;
    if (sc == 8 && is_ram_ptr(rec) && rd16(rec + 0x40) <= 2) rec_kind = (int)rd16(rec + 0x40), rec_page = 0;
    if (sc == 8 && !is_ram_ptr(rec) && !rec_leaving && rec_kind >= 0 && rec_kind <= 1) { /* a table (R1b): ours, from the save */
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        screen_records_table(rec_kind);
        fade(main_top);
        return 1;
    }
    if (sc == 8 && is_ram_ptr(rec) && rd16(rec + 0x40) <= 2) {
        /* 22: records. Cursor at +0x40 of the records object (pointer at 0x021A9BD0): 0 Grand
         * Prix, 1 time trials (2 friends, the Wi-Fi roster, is skipped); the game's totals table
         * stays in the scene box */
        static const char *const name[2] = {"GRAND PRIX", "TIME TRIALS"};
        static const char *const sub[2] = {"EACH CUP'S BEST RESULT PER CLASS", "BEST TIMES AND LAPS"};
        int cur = (int)rd16(rec + 0x40);
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        header("RECORDS", 0);
        stage();
        (void)draw3d;
        /* what the row opens, in the box (the game's own screen there showed its Wi-Fi wins/losses) */
        if (cur == 0) {
            cups_load();
            for (int c = 0; c < 8; c++)
                if (cup_marks[c].tex) sprite_draw(&cup_marks[c], 30 + (c % 4) * 38, 92 + (c / 4) * 44, 34, 34);
            text(102, 196, 1, "8 CUPS, 3 CLASSES", C_DIM, AL_CENTER, 0);
        } else if (course_picture(0)) {
            float w = course_pic_w * 1.2f, h = course_pic.h * 1.2f;
            if (!pic_frame(102 - w / 2, 80, w, h)) rrect(102 - w / 2 - 3, 80 - 3, w + 6, h + 6, 3, C_EDGE, C_EDGE); /* the cup screen's picture frame */
            sprite_draw_uv(&course_pic, (float)course_pic_w, (float)course_pic.h, 102 - w / 2, 80, w, h);
            text(102, 196, 1, "32 COURSES", C_DIM, AL_CENTER, 0);
        }
        for (int i = 0; i < 2; i++) {
            float y = 60 + i * 72;
            int on = i == cur;
            tile(212, y, 256, 52, on);
            float yy = y;
            if (!records_label(i, 224, yy + 17)) text(226, yy + 12, 2, name[i], on ? C_YEL : C_WHT, AL_LEFT, 1);
            text(226, yy + 34, 1, sub[i], C_DIM, AL_LEFT, 0);
        }
        footer(pr_select_back, 2);
        fade(main_top);
        return 1;
    }
    if (sc == 10 && is_ram_ptr(rd32(GP_STATE))) {
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        if (last_mode == 2 || last_mode == 3) screen_vs_set_result(); /* the mode the race config said in the race */
        else screen_cup_result(draw3d);
        fade(main_top);
        return 1;
    }
    if (sc == 6) { /* the game's wireless group screens: our lobby panel over them (wm.c drives them) */
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        WmLobby lb;
        wm_lobby(&lb);
        if (lb.mode) screen_lobby(&lb); /* also while the profiles go round after the cut-off */
        else { /* no lobby (the network did not start): the game's own screens */
            header("MULTIPLAYER", 0);
            stage();
            fit_screen(main_top ? 0 : 1, 12, 40, 180, 204, draw3d);
            const Place pb = {208, 46, 258.0f / 256.0f, 194.0f / 192.0f};
            sceGuScissor(208, 46, 258, 194);
            bg_ge_draw(main_top ? 1 : 0, &pb, main_top ? 0 : draw3d);
            sceGuScissor(0, 0, 480, 272);
            footer(0, 0);
        }
        fade(main_top);
        return 1;
    }
    if (sc == 3 && emb_canvas()) { /* the emblem editor: ours (screen_emblem_editor) */
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        screen_emblem_editor();
        fade(main_top);
        return 1;
    }
    if (sc == 14 && !osk_failed && !kb_question()) { /* the PSP's keyboard is drawn over this; the game's
                                                       * own keyboard is never shown while ours is in use */
        ui_init();
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        header("NAME", "YOUR NICKNAME");
        fade(IO16(0x304) & 0x8000); /* the game's own fade as it leaves (cancel) shows on ours */
        return 1;
    }
    if (sc == 14) { /* the nickname keyboard (the game's; the D-pad walks its keys, × types): its keys
                      * and the name, enlarged to the screen's width so they read on the PSP */
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        header("NAME", "YOUR NICKNAME");
        if (kb_question()) { /* after OK: the game's question ("During races NAME will appear on-screen.
                                 * Is this OK?") or its "registered" message: the whole screen, so
                                 * every line reads (N1), keyed on the question itself (kb_question) */
            fit_screen(main_top ? 1 : 0, 8, 34, 464, 216, 0);
            static const Prompt pq[] = {{B_CROSS, "SELECT"}}; /* ○ does nothing on the question or its message (host) */
            footer(pq, 1);
            fade(main_top);
            return 1;
        }
        const float k = 1.8f;
        const Place pb = {240 - 128 * k, 48 - 92 * k, k, k}; /* DS rows 92..192: the name, the tabs, the keys, OK */
        info_box(8, 44, 464, 188); /* the game's keyboard in its text window */
        sceGuScissor(10, 46, 460, 184);
        bg_ge_draw(main_top ? 1 : 0, &pb, main_top ? 0 : draw3d);
        sceGuScissor(0, 0, 480, 272);
        static const Prompt pk[] = {{B_CROSS, "TYPE"}, {B_CIRCLE, "DELETE"}, {B_START, "OK"}}; /* the game's keys (host) */
        footer(pk, 3);
        fade(main_top);
        return 1;
    }
    if (sc == 7 && !is_ram_ptr(rd32(0x021A9BB4)) && !page_open && (is_ram_ptr(rd32(0x021A9BCC)) || is_ram_ptr(rd32(0x021A9BDC)))) {
        /* NAME & EMBLEM (N2), keyed on the game's own objects for the whole time each screen is up
         * (EDIT at *0x021A9BCC, EMBLEM at *0x021A9BDC: N5, N6): the game's EDIT menu (NICKNAME, EMBLEM: cursor +2 of the menu state at
         * *0x02175604) and its EMBLEM screen (object *0x021A9BDC: +0xC 0 use, 1 don't), drawn natively.
         * The emblem itself: the save's NKEM block, its pixels from +0x108 (32x32, 4 bpp, 16 bytes a row, the left pixel in the low nibble) */
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0;
        int has = 0;
        for (u32 i = 0; is_ram_ptr(sb) && i < 512 && !has; i += 4) has = rd32(sb + 0x104 + i) != 0;
        u32 eo = rd32(0x021A9BDC), ms = rd32(0x02175604);
        if (is_ram_ptr(eo) && rd32(eo) != 3) { /* the EMBLEM object's state: 3 the screen, 6 its message
                                 * ("Use the original emblem." with an OK): the whole screen then (host runs) */
            header("NAME & EMBLEM", 0);
            fit_screen(main_top ? 1 : 0, 8, 34, 464, 216, 0);
            static const Prompt po[] = {{B_CROSS, "OK"}};
            footer(po, 1);
            fade(main_top);
            return 1;
        }
        stage();
        text(102, 52, 1, "YOUR EMBLEM", C_DIM, AL_CENTER, 0);
        info_box(66, 64, 72, 72);
        for (int y = 0; has && y < 32; y++)
            for (int x = 0; x < 32; x++) {
                u8 b = (u8)rd8(sb + 0x108 + (u32)(y * 16 + x / 2));
                int v = x & 1 ? b >> 4 : b & 15;
                if (v) rect(70 + x * 2, 68 + y * 2, 2, 2, emb_rgb[v] | 0xFF000000u);
            }
        if (!has) text(102, 94, 1, "NONE YET", C_DIM, AL_CENTER, 0);
        if (is_ram_ptr(eo)) { /* the EMBLEM screen: use it on the kart or not */
            header("NAME & EMBLEM", "EMBLEM");
            /* the game's rows: PAINT above, ON YOUR KART (left/right: USE / DON'T USE) below; tiles
             * as in EDIT (title, a line under it, left-aligned) */
            int use = rd32(eo + 0xC) == 0, row = rd32(eo + 8) ? 1 : 0;
            for (int i = 0; i < 2; i++) {
                float y = 70 + i * 72;
                tile(212, y, 256, 56, row == i);
                text(230, y + 12, 2, i == 0 ? "PAINT" : "ON YOUR KART", row == i ? C_YEL : C_WHT, AL_LEFT, 1);
                text(230, y + 38, 1, i == 0 ? "DRAW OR CHANGE YOUR EMBLEM" : use ? "USE" : "DON'T USE", i == 1 ? C_WHT : C_DIM, AL_LEFT, 0);
            }
            if (row == 1) picker_arrows(426, 212 + 256, 187, 1); /* left/right change it: the game's arrows, inside the bar */
            static const Prompt pe[] = {{B_CROSS, "SELECT"}, {B_CIRCLE, "BACK"}};
            footer(row == 0 ? pe : pe + 1, row == 0 ? 2 : 1);
            if (row == 1) arrows_hint("CHANGE");
        } else { /* the EDIT menu */
            header("NAME & EMBLEM", 0);
            u32 eobj = rd32(0x021A9BCC); /* the EDIT object: +8 the row, 0 NICKNAME, 1 EMBLEM (host runs, settled) */
            int cur = is_ram_ptr(eobj) ? (rd32(eobj + 8) ? 1 : 0) : (is_ram_ptr(ms) ? rd8(ms + 2) : 0);
            char nm[24] = {0};
            for (int i = 0; is_ram_ptr(sb) && i < 10; i++) {
                u32 ch = rd16(sb + 0x0C + (u32)i * 2);
                if (!ch) break;
                nm[i] = ch >= 32 && ch < 127 ? (char)ch : '?';
            }
            static const char *const nmn[2] = {"NICKNAME", "EMBLEM"};
            for (int i = 0; i < 2; i++) {
                float y = 70 + i * 72;
                int on = i == cur, off = 0;
                tile(212, y, 256, 56, on && !off);
                if (off) rrect(212, y, 256, 56, 4, 0x90806050, 0x90806050);
                text(230, y + 12, 2, nmn[i], off ? C_DIM : on ? C_YEL : C_WHT, AL_LEFT, 1);
                text(230, y + 38, 1, i == 0 ? nm : has ? "USE IT ON YOUR KART OR NOT" : "NONE YET: PAINT ONE", C_DIM, AL_LEFT, 0);
            }
            footer(pr_select_back, 2);
        }
        fade(main_top);
        return 1;
    }
    if (sc == 7 || sc == 8 || sc == 13) { /* options' sub-screens, records' tables, ghost exchange: not native yet */
        static const char *const title[16] = {[7] = "OPTIONS", [8] = "RECORDS", [13] = "GHOST"};
        ui_init();
        int main_top = IO16(0x304) & 0x8000;
        sceGuDisable(GU_DEPTH_TEST);
        bg_ge_begin();
        background();
        header(title[sc], 0);
        stage();
        fit_screen(main_top ? 0 : 1, 12, 40, 180, 204, draw3d);
        if (sc == 8) {
            /* the records' tables: the DS screen enlarged so its touch controls fall outside the panel
             * (the arrows at its sides, the back arrow and "(X) Erase data." along its bottom: audit
             * R1); the D-pad still changes the table, as the hint says */
            const float k = 1.155f;
            const Place pb = {208 - 14 * k, 46, k, k};
            sceGuScissor(214, 46, 252, 182); /* the arrows' last pixels too */
            bg_ge_draw(main_top ? 1 : 0, &pb, main_top ? 0 : draw3d);
            sceGuScissor(0, 0, 480, 272);
            footer(pr_back, 1);
            arrows_hint("CHANGE"); /* the D-pad pages the tables (cups, courses) */
        } else {
            const Place pb = DS_BOX; /* the DS screen at one scale: it filled 264 x 194, 3% wider than tall */
            sceGuScissor(208, 46, 264, 194);
            bg_ge_draw(main_top ? 1 : 0, &pb, main_top ? 0 : draw3d);
            sceGuScissor(0, 0, 480, 272);
            footer(pr_select_back, 2);
        }
        fade(main_top);
        return 1;
    }
    if (sc != 1) return 0;
    ui_init();
    int scr = ui_menu_screen();
    int main_top = IO16(0x304) & 0x8000;
    sceGuDisable(GU_DEPTH_TEST);
    sceGuShadeModel(GU_SMOOTH);
    bg_ge_begin();
    background();
    footer_leave = wm_session_active();
    footer_card = confirm_scr && confirm_scr == scr; /* the card's footer only, from the first frame */
    switch (scr) {
    case 1: screen_mode(); break;
    case 4: screen_class(); break;
    /* the same screens in each mode: Grand Prix, VS, battle, time trials */
    case 5: case 8: case 15: case 21: screen_driver(draw3d); break;
    case 6: case 9: case 22: if (sg_covering()) screen_driver(draw3d); else screen_kart(draw3d); break; /* Shy Guy: the stand-in's kart select stays under ours */
    case 7: case 23: case 11: case 24:
        if (rnd_jump && scr != 7) { /* L/R's walk through the cup screen: our list stays up over it */
            screen_course_list(rnd_jump_vs);
            break;
        }
        if (scr == 24) goto passing;
        scr == 11 ? screen_cup(2) : screen_cup(scr == 23);
        if (scr == 11 && vsq_ask) quit_mode_card("QUIT VS?", "BACK TO THE MODE SELECT.");
        break;
    case 12: /* between the wireless cup and course screens the cups stay up rather than an empty body */
        if (wm_session_active()) {
            screen_cup(2);
            break;
        }
        /* fall through: VS's course list */
    case 13: screen_course_list(1); if (confirm_scr == 13) confirm_card("START THIS COURSE?"); break;
    case 10: screen_vs_rules(0); break;
    case 26: screen_ghost(); if (confirm_scr == 26) confirm_card("START THIS RUN?"); break;
    case 25: screen_course_list(0); if (confirm_scr == 25) confirm_card("START THIS COURSE?"); break;
    case 20: screen_tt_menu(); break;
    case 19: screen_mission_grid(main_top, draw3d); if (confirm_scr == 19) confirm_card("START THIS MISSION?"); break;
    case 16: screen_vs_rules(1); break;
    case 14: if (wm_session_active() || online_race) screen_mp_game(); /* (the group's end: its card comes over it) */ else screen_battle_mode(); break;
    case 17:
        screen_arena();
        if (confirm_scr == 17) confirm_card_at("BATTLE HERE?", 14, 200, 176);
        if (vsq_ask) quit_mode_card("QUIT BATTLE?", "BACK TO THE GAME SELECT.");
        break; /* under the name, over its NITRO/RETRO line */
    case 0: case 2: case 3: case 29: case 31: /* passing screens between two others: the last header
                                              stays, and the body says it is loading (G9-G11) */
    passing:
        header(last_title, last_right[0] ? last_right : 0);
        loading_mark(300, 140, C_WHT);
        footer(0, 0);
        break;
    case 18: screen_mission_levels(); break;
    default: screen_fallback(scr, main_top, draw3d); break;
    }
    footer_card = footer_leave = 0;
    if (net_question_up()) net_question_card();
    else if (leave_card) ui_leave_card();
    else if (online_race && !self_left && !wm_session_active() && g_frame - link_lost_at > 60) link_ended_box("GROUP CLOSED");
    fade(main_top);
    return 1;
}


/* --- autopilot for emulator runs of whole races (switch mkds_autopilot, after the input script):
 * gas, and steer along the CPU route (racer one place ahead without one); A every second
 * outside the race so results and menus move on. Exploration only. */
u32 ui_autopilot_keys(void) {
    if (ui_scene() != 2 || race_over()) return (g_frame % 60) < 4 ? 1u : 0u;
    u32 res = rd32(RESULTS), karts = rd32(KARTS), c = rd32(0x02175600);
    if (!is_ram_ptr(res) || !is_ram_ptr(karts)) return 1;
    const u32 all = karts;
    karts += (u32)my_racer() * 0x5A8;
    float kx = (float)(s32)rd32(karts + 0x80), kz = (float)(s32)rd32(karts + 0x88);
    float tx, tz;
    u32 pts = is_ram_ptr(c) ? rd32(c + 0x64) : 0, n = is_ram_ptr(c) ? rd32(c + 0x68) : 0;
    if (is_ram_ptr(pts) && n > 2 && n < 512) {
        /* the CPU route, followed in order (figure-8 courses cross themselves, so the nearest point
         * alone can be on the other branch): from the last point passed, look a few points ahead
         * for the nearest, aim two past it */
        static u32 at, race_frame;
        if (g_frame - race_frame > 120) at = 0; /* a new race */
        race_frame = g_frame;
        u32 best = at;
        float bd = 1e30f;
        for (u32 k = 0; k < 4; k++) {
            u32 i = (at + k) % n;
            float dx = (float)(s32)rd32(pts + i * 24) - kx, dz = (float)(s32)rd32(pts + i * 24 + 8) - kz;
            float d = dx * dx + dz * dz;
            if (d < bd) bd = d, best = i;
        }
        at = best;
        u32 t = (best + 2) % n;
        tx = (float)(s32)rd32(pts + t * 24), tz = (float)(s32)rd32(pts + t * 24 + 8);
    } else {
        int myp = rd16(res + 0x50) & 15, tgt = 1;
        for (int i = 1; i < 8; i++)
            if ((race_place(res, i)) == (myp > 1 ? myp - 1 : 2)) tgt = i;
        tx = (float)(s32)rd32(all + (u32)tgt * 0x5A8 + 0x80), tz = (float)(s32)rd32(all + (u32)tgt * 0x5A8 + 0x88);
    }
    float fx = (float)(s32)rd32(karts + 0x50), fz = (float)(s32)rd32(karts + 0x58);
    float dx = tx - kx, dz = tz - kz;
    float len = sqrtf(dx * dx + dz * dz) * 4096.0f;
    float cross = len > 0 ? (fx * dz - fz * dx) / len : 0;
    u32 k = 1; /* A */
    if (cross > 0.06f) k |= 1u << 4;       /* right */
    else if (cross < -0.06f) k |= 1u << 5; /* left */
    return k;
}

/* --- the player's profile: the PSP's nickname and language in the DS firmware user settings
 * (0x06 nickname UTF-16, 10 characters, 0x1A its length; 0x64 bits 0-2 the language) -------- */
void plat_user_profile(u8 *u) {
    char nick[128] = {0};
    int r = sceUtilityGetSystemParamString(PSP_SYSTEMPARAM_ID_STRING_NICKNAME, nick, sizeof nick);
    if (r != 0 || !nick[0]) strcpy(nick, "PLAYER"); /* never the reference emulator's name: other players see it */
    {
        int n = 0;
        for (const u8 *p = (const u8 *)nick; *p && n < 10;) { /* UTF-8 to UTF-16, BMP only */
            u32 c = *p++;
            if (c >= 0xE0 && p[0] && p[1]) c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63), p += 2;
            else if (c >= 0xC0 && p[0]) c = (c & 31) << 6 | (p[0] & 63), p += 1;
            u[0x06 + n * 2] = (u8)c, u[0x07 + n * 2] = (u8)(c >> 8);
            n++;
        }
        for (int k = n; k < 10; k++) u[0x06 + k * 2] = u[0x07 + k * 2] = 0;
        u[0x1A] = (u8)n, u[0x1B] = 0;
    }
    int lang = 1;
    static const signed char ds_lang[8] = {1, 1, 2, 5, 3, 4, 1, 1}; /* PSP -> DS: EN FR ES DE IT (the USA image has no Japanese), others English */
    if (sceUtilityGetSystemParamInt(PSP_SYSTEMPARAM_ID_INT_LANGUAGE, &lang) == 0 && lang >= 0 && lang < 8)
        u[0x64] = (u8)((u[0x64] & ~7) | ds_lang[lang]);
}

/* --- the player's settings (our own, not the game's): kept in portablekart.cfg next to the EBOOT,
 * read at boot and written by a low-priority thread when the settings page closes (in the menus,
 * never during a race) ------------------------------------------------------------------------- */
typedef struct {
    u8 version, confirm_circle, scheme, hud, map, speedo, shell_warn; /* version 1 had no speedo, 2 no shell warning */
    u8 music, sfx; /* volumes 0..10; version 3 had none */
    u8 autogas; /* the game is given the gas until the brake (version 4 had none: off) */
    u8 vs_items; /* VS races' items: 0 as the game, 1 no blue shell, 2 shells only, 3 bananas only, 4 none (version 5 had none: as the game) */
    u8 vs_pace;  /* VS races' CPUs: 0 as the game (they wait for and catch up with the field), 1 steady */
    u8 vs_courses; /* VS's cups: 0 the open ones (as the game), 1 all, on the VS cup screen only */
    u8 boost;      /* the boost meter: the mini-turbo's charge while drifting (version 8 had none: off) */
    u8 shyguy;     /* Shy Guy on the driver screens (the original has him in multiplayer only; version 9: off) */
    u8 places;     /* the places column on the race screen (version 10 had none: on, as FULL showed it) */
    u8 rivals;     /* the rivals' items beside their places (version 10: off, they are our addition) */
    u8 hitfeed;    /* who hit whom on the race screen (version 12; off unless chosen) */
    u8 tt_splits;  /* time trials: the finished laps' splits and the ghost gap (version 13; on, as before) */
} UiConfig;
enum { SCHEME_PSP, SCHEME_CLASSIC };
enum { HUD_FULL, HUD_CLEAN, HUD_CLASSIC };
static UiConfig cfg_ui = {13, 0, SCHEME_PSP, HUD_FULL, 0, 0, 1, 8, 8, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1}; /* map 0: the whole track; no speedometer; the shell warning on */

/* the native audio player's volumes (percent), when the player is linked in */
void snd_set_volume(int music, int sfx) __attribute__((weak));
/* whether the game's sound is actually playing (snd.c: 0 when muted, e.g. by mkds_no_sound, or
 * when it did not start); without it linked, no sound at all */
int snd_running(void) __attribute__((weak));
static void snd_apply(void) {
    if (snd_set_volume) snd_set_volume(cfg_ui.music * 10, cfg_ui.sfx * 10);
}

static int cfg_speedo(void) { return cfg_ui.speedo; }
static int cfg_boost(void) { return cfg_ui.boost; }
static int cfg_shyguy(void) { return SHYGUY_OFFERED && cfg_ui.shyguy; }
static int cfg_places(void) { return cfg_ui.places; }
static int cfg_rivals(void) { return cfg_ui.rivals; }
static int cfg_hitfeed(void) { return cfg_ui.hitfeed; }
static int cfg_tt_splits(void) { return cfg_ui.tt_splits; }
static int cfg_vs_courses_all(void) { return cfg_ui.vs_courses; }
static int cfg_autogas(void) { return cfg_ui.autogas; }
static void cfg_autogas_toggle(void) { cfg_ui.autogas ^= 1, cfg_save(); } /* from a menu only */
static int cfg_shell_warn(void) { return cfg_ui.shell_warn; }

static void cfg_path(char *p, int n) { snprintf(p, (size_t)n, "%s/portablekart.cfg", plat_game_dir()); }

/* a newer build's settings past ours (its version and bytes), written back unchanged */
static u8 cfg_newer[64], cfg_newer_version;
static int cfg_newer_n;

static void cfg_load(void) {
    char path[300];
    cfg_path(path, sizeof path);
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return;
    UiConfig c = {0};
    u8 buf[sizeof c + sizeof cfg_newer];
    int n = sceIoRead(fd, buf, sizeof buf);
    memcpy(&c, buf, n < (int)sizeof c ? (n > 0 ? n : 0) : sizeof c);
    if (n >= (int)sizeof c && c.version > 13) {
        /* a newer build's file: its fields come after ours, kept as read and written back behind ours
         * under its version, so going back to this build loses none of its settings */
        cfg_newer_version = c.version, cfg_newer_n = n - (int)sizeof c;
        memcpy(cfg_newer, buf + sizeof c, (size_t)cfg_newer_n);
        c.version = 13, n = sizeof c;
    }
    if (n >= 5 && (c.version == 1 || (c.version == 2 && n >= 6) || (c.version == 3 && n >= 7) || (c.version == 4 && n == sizeof c - 10) || (c.version == 5 && n == sizeof c - 9) || (c.version == 6 && n == sizeof c - 8) || (c.version == 7 && n == sizeof c - 7) || (c.version == 8 && n == sizeof c - 6) || (c.version == 9 && n == sizeof c - 5) || (c.version == 10 && n == sizeof c - 4) || (c.version == 11 && n == sizeof c - 2) || (c.version == 12 && n == sizeof c - 1) || (c.version == 13 && n == sizeof c)) && c.scheme <= 1 && c.hud <= 2 && c.map <= 2) {
        if (c.version == 1) c.speedo = 0;
        if (c.version < 3) c.shell_warn = 1; /* on: it fired on real chases and stayed quiet in a normal race */
        if (c.version < 4) c.music = c.sfx = 8;
        if (c.version < 5) c.autogas = 0; /* off unless the player turns it on (the user's call) */
        if (c.version < 6) c.vs_items = 0; /* the game's items unless the player changes them */
        if (c.version < 7) c.vs_pace = 0;
        if (c.version < 8) c.vs_courses = 0;
        if (c.version < 9) c.boost = 0;
        if (c.version < 10) c.shyguy = 0;
        if (c.version < 11) c.places = 1, c.rivals = 0;
        if (c.version < 12) c.hitfeed = 0;
        if (c.version < 13) c.tt_splits = 1;
        c.version = 13, c.speedo &= 1, c.shell_warn &= 1, c.autogas &= 1;
        if (c.vs_items > 4) c.vs_items = 0;
        if (c.vs_pace > 1) c.vs_pace = 0;
        if (c.vs_courses > 1) c.vs_courses = 0;
        c.boost &= 1, c.shyguy &= 1, c.places &= 1, c.rivals &= 1, c.hitfeed &= 1, c.tt_splits &= 1;
        if (!SHYGUY_OFFERED) c.shyguy = 0; /* PLAYABLE saved by an earlier build: AS THE GAME */
        if (c.music > 10) c.music = 8;
        if (c.sfx > 10) c.sfx = 8;
        cfg_ui = c;
    }
    sceIoClose(fd);
    snd_apply();
}

static int cfg_writer(SceSize args, void *argp) {
    (void)args, (void)argp;
    char path[300];
    cfg_path(path, sizeof path);
    SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd >= 0) {
        UiConfig c = cfg_ui;
        if (cfg_newer_version) c.version = cfg_newer_version;
        sceIoWrite(fd, &c, sizeof c);
        if (cfg_newer_n) sceIoWrite(fd, cfg_newer, cfg_newer_n);
        sceIoClose(fd);
    }
    sceKernelExitDeleteThread(0);
    return 0;
}

static void cfg_save(void) {
    SceUID t = sceKernelCreateThread("cfgsave", cfg_writer, 0x70, 0x2000, PSP_THREAD_ATTR_USER, 0);
    if (t >= 0) sceKernelStartThread(t, 0, 0);
}

/* The stick moves like the D-pad: past 48 from the centre a direction starts, under 32 it stops
 * (a worn nub that rests near the edge does not repeat). */
static u32 stick_dirs(int lx, int ly) {
    static u32 held;
    int dx = lx - 128, dy = ly - 128;
    u32 r = 0;
    if (dx > 48 || (dx > 32 && (held & 0x10))) r |= 0x10;
    if (dx < -48 || (dx < -32 && (held & 0x20))) r |= 0x20;
    if (dy < -48 || (dy < -32 && (held & 0x40))) r |= 0x40;
    if (dy > 48 || (dy > 32 && (held & 0x80))) r |= 0x80;
    held = r;
    return r;
}

static int leave_card;
u32 ui_map_buttons(u32 b, int lx, int ly) {
    cfg_boot();
    /* driving buttons only while driving: over the pause menu, its quit card and the menus after the
     * finish the buttons are the menus' (× select, ○ back; ○ was the item, so BACK did nothing) */
    int race = ui_scene() == 2 && g_frame - race_menu_at > 2 && !leave_card; /* (LEAVE THE RACE? too: its ○ threw the item) */
    ui_swap = cfg_ui.confirm_circle;
    ui_race_input(b);
    u32 k = stick_dirs(lx, ly);
    if (b & 0x0020) k |= 1 << 4; /* right */
    if (b & 0x0080) k |= 1 << 5; /* left */
    if (b & 0x0010) k |= 1 << 6; /* up */
    if (b & 0x0040) k |= 1 << 7; /* down */
    if (b & 0x0001) k |= 1 << 2; /* SELECT */
    if (b & 0x0008) k |= 1 << 3; /* START */
    if (b & 0x0200) k |= 1 << 8; /* R: hop, drift */
    if (b & 0x0100) k |= 1 << 9; /* L: item */
    u32 cross = b & 0x4000, circle = b & 0x2000, square = b & 0x8000, triangle = b & 0x1000;
    if (race) {
        if (cfg_ui.scheme == SCHEME_CLASSIC) { /* the DS layout: × gas, ○ brake, □ item */
            if (cross) k |= 1 << 0;
            if (circle) k |= 1 << 1;
            if (square) k |= 1 << 9;
        } else { /* SPEC 3: × gas, □ brake, ○ (or L) item */
            if (cross) k |= 1 << 0;
            if (square) k |= 1 << 1;
            if (circle) k |= 1 << 9;
        }
        if (triangle) k |= 1 << 10; /* look back */
    } else {
        u32 ok = cfg_ui.confirm_circle ? circle : cross, back = cfg_ui.confirm_circle ? cross : circle;
        if (ok) k |= 1 << 0;
        if (back) k |= 1 << 1;
        if (triangle) k |= 1 << 10;
        if (square) k |= 1 << 11; /* Y: the emblem editor's eraser */
    }
    return k;
}

/* the settings page (research H5, user rule: a few named choices, each shown at once) */
static void settings_change(int row, int d) {
    if (row == 3 && cfg_ui.hud == HUD_CLEAN) return; /* no map on the clean screen */
    if (row == 0) cfg_ui.confirm_circle ^= 1;
    if (row == 1) cfg_ui.scheme ^= 1;
    if (row == 2) cfg_ui.hud = (u8)((cfg_ui.hud + 3 + d) % 3);
    if (row == 3) cfg_ui.map = (u8)((cfg_ui.map + 3 + d) % 3);
    if (row == 4) cfg_ui.speedo ^= 1;
    if (row == 5) cfg_ui.shell_warn ^= 1;
    if (row == 6) cfg_ui.autogas ^= 1;
    if (row == 7) cfg_ui.boost ^= 1;
    if (row == 8 && cfg_ui.hud == HUD_FULL) cfg_ui.places ^= 1; /* (the places column is FULL's) */
    if (row == 9 && cfg_ui.hud == HUD_FULL && cfg_ui.places) cfg_ui.rivals ^= 1;
    if (row == 10) cfg_ui.hitfeed ^= 1;
    if (row == 11) cfg_ui.tt_splits ^= 1;
}
/* the two pages' rows, as settings_change and settings_page number them: CONTROLS (confirm, buttons,
 * auto gas) and RACE SCREEN (style, map, places, rival items, speedometer, boost meter, shell alert,
 * hit feed, time trials splits) */
static const signed char page_rows[2][9] = {{0, 1, 6, -1, -1, -1, -1, -1, -1}, {2, 3, 8, 9, 4, 7, 5, 10, 11}};
static int page_count(int pg) { return pg == 4 ? 9 : 3; }
static int page_lrow(int pg, int r) { return page_rows[pg == 4][r]; }

static void settings_closed(void) {
    radar_mode = cfg_map_mode(); /* the race starts with the chosen map */
    cfg_save();
}

/* the game's own sound setting (SURROUND, STEREO, HEADPHONES): bits 1..2 of the save's byte +0x31
 * (host: 1, 3, 5 after the game's own SETTINGS page with each; bit 0 kept), the field the game saves,
 * and the options object's +0xC, which its settings page shows */
static u32 sound_save_byte(void) {
    u32 sv = rd32(0x0217A9E8), sb = is_ram_ptr(sv) ? rd32(sv) : 0;
    return is_ram_ptr(sb) ? sb + 0x31 : 0;
}
static int sound_mode(void) {
    u32 a = sound_save_byte();
    int m = a ? (rd8(a) >> 1) & 3 : 0;
    return m < 3 ? m : 0;
}
/* Leaving SOUND with the game's setting changed: the game's own SETTINGS page is opened under ours and
 * its OK pressed, so the game writes the save as it does after its own page ("Setup complete"); host:
 * the save chip the same byte for byte as after the game's own page with the same choice. Menus only.
 * Each press waits for the game: × on the list's SETTINGS once the list is still (+0 == +4, row 0);
 * on the page (the same memory, +0 2 while it takes keys, +8 its row: 0 SOUND, 1 LOCATE FRIEND, 2 OK)
 * down to OK, never × on a row, so no value can change, then × on OK. Nothing taken for 5 s: ○ (the
 * page's own cancel, nothing saved) and a log line. */
static u32 snd_save_keys(u32 opt) {
    static u32 mem, held_until, key, still_at, last_sum, moved_at;
    if (is_ram_ptr(opt)) mem = opt;
    if (!is_ram_ptr(opt)) snd_on_page = 1;
    else if (snd_on_page) { /* back on the list: saved (or cancelled) */
        plat_log("SOUND save: back on the list after %u frames\n", g_frame - snd_at);
        return snd_saving = 0, 0;
    }
    if (g_frame < held_until) return key; /* a press held 4 frames */
    if (g_frame - snd_at < 2) still_at = moved_at = g_frame, last_sum = 0;
    u32 sum = is_ram_ptr(mem) ? rd32(mem) * 31 + rd32(mem + 4) * 7 + rd32(mem + 8) : 0;
    if (sum != last_sum) last_sum = sum, still_at = g_frame, moved_at = g_frame;
    if (g_frame - moved_at > 300 && snd_on_page) { /* the page did not take our keys: out, unsaved */
        plat_log("SOUND save: the game's SETTINGS page did not answer in 5 s (row %u); left with its cancel\n", rd32(mem + 8));
        moved_at = g_frame;
        return held_until = g_frame + 4, key = 2;
    }
    if (!is_ram_ptr(mem) || g_frame - still_at < 8) return 0; /* the game still moving: wait */
    if (!snd_on_page) { /* the list: × on SETTINGS */
        if (rd32(mem) != rd32(mem + 4) || rd32(mem + 8) != 0) return 0;
        return held_until = g_frame + 4, still_at = g_frame, key = 1;
    }
    if (rd32(mem) == 5) return g_frame - still_at < 20 ? 0 : (held_until = g_frame + 4, still_at = g_frame, key = 1); /* "Setup complete." with its OK
                                                                                     * (host: 3, 4 while it saves, 5 asking; a × in its first ~15 frames is not taken): × */
    if (rd32(mem) != 2) return 0; /* the page not taking keys yet (or saving) */
    u32 row = rd32(mem + 8);
    key = row < 2 ? 0x80u : row == 2 ? 1u : 0u; /* down to OK, then × */
    if (key) held_until = g_frame + 4, still_at = g_frame;
    return key;
}
static void sound_step(int row, int d) {
    if (row == 0) { /* the game's setting: no wrap, as its own arrows */
        u32 a = sound_save_byte();
        int m = sound_mode() + d;
        if (!a || m < 0 || m > 2) return;
        wr8(a, (u8)((rd8(a) & ~6u) | (u32)m << 1)); /* (the options list's +0xC is a counter of its own; the
                                                      * SETTINGS page takes its copy from here when it opens) */
        return;
    }
    u8 *v = row == 2 ? &cfg_ui.sfx : &cfg_ui.music;
    int nv = *v + d;
    if (nv >= 0 && nv <= 10) *v = (u8)nv, snd_apply();
}

/* our SOUND page: two volume sliders, heard at once (the user asked for sliders here) */
static void sound_page(void) {
    header("OPTIONS", "SOUND");
    /* the game's SOUND first, in its words and order, with what each is for */
    static const char *const snd[3] = {"SURROUND", "STEREO", "HEADPHONES"};
    static const char *const snd_line[3] = {"SOUND ALL AROUND YOU, AS THE GAME SETS IT", "LEFT AND RIGHT SPEAKERS", "MIXED FOR HEADPHONES"};
    {
        int on = page_row == 0, m = sound_mode();
        tile(40, 46, 400, 30, on);
        text(58, 56, 1.5f, "SOUND", on ? C_YEL : C_WHT, AL_LEFT, 1);
        float vx = picker_arrows(250, 40 + 400, 61, on);
        text(vx, 56, 1.5f, snd[m], on ? C_WHT : C_DIM, AL_CENTER, 0);
        text(240, 82, 1, snd_line[m], C_WHT, AL_CENTER, 0);
    }
    static const char *const lab[2] = {"MUSIC", "SOUND EFFECTS"};
    int val[2] = {cfg_ui.music, cfg_ui.sfx};
    for (int i = 0; i < 2; i++) {
        float y = 102 + i * 60;
        int on = i + 1 == page_row;
        tile(40, y, 400, 50, on);
        text(58, y + 10, 1.5f, lab[i], on ? C_YEL : C_WHT, AL_LEFT, 1);
        char t[8];
        snprintf(t, sizeof t, "%d", val[i]);
        text(422, y + 10, 1.5f, t, on ? C_WHT : C_DIM, AL_RIGHT, 1);
        level_bar(60, y + 31, 360, 8, val[i], on); /* the level as the game's stat bars */
    }
    if (!snd_saving) text(240, 224, 1, snd_running && snd_running() ? "" : "SOUND IS OFF IN THIS BUILD", C_DIM, AL_CENTER, 0); /* (under the SFX row, 162..212) */
    if (snd_saving) { /* the game is saving the SOUND setting under this page */
        text(240, 224, 1, "SAVING...", C_WHT, AL_CENTER, 0);
        footer(0, 0);
        return;
    }
    static const Prompt pc[] = {{B_CIRCLE, "DONE"}};
    footer(pc, 1);
    arrows_hint("CHANGE");
}

/* VS RACES: the items of VS races (the user's fair-rivals list, PLAYER_NEEDS 1a no. 2). Only VS: a
 * Grand Prix keeps the game's rules, so trophies and what they unlock come as the game gives them;
 * nothing here writes the save. */
static void vs_page(void) {
    header("OPTIONS", "RACES");
    static const char *const lab[4] = {"VS ITEMS", "VS CPU PACE", "VS COURSES", "SHY GUY"};
    static const char *const items_val[5] = {"AS THE GAME", "NO BLUE SHELL", "SHELLS ONLY", "BANANAS ONLY", "NO ITEMS"};
    static const char *const val[4][2] = {{"AS THE GAME", "NO BLUE SHELL"}, {"AS THE GAME", "STEADY"}, {"AS THE GAME", "ALL + MIRROR"}, {"AS THE GAME", "PLAYABLE"}};
    int v[4] = {cfg_ui.vs_items, cfg_ui.vs_pace, cfg_ui.vs_courses, cfg_ui.shyguy};
    for (int i = 0; i < (SHYGUY_OFFERED ? 4 : 3); i++) {
        float y = 44 + i * 32; /* 7 px under the title's line */
        int on = i == page_row;
        tile(14, y, 250, 26, on);
        text(26, y + 8, 1, lab[i], on ? C_YEL : C_WHT, AL_LEFT, 1);
        /* the arrows wider apart than CONTROLS & DISPLAY's (the labels here are short): NO BLUE SHELL
         * between them with room on both sides */
        float vx = picker_arrows(130, 14 + 250, y + 13, on); /* both arrows inside the bar, 8 px clear of VS CPU PACE */
        text(vx, y + 8, 1, i == 0 ? items_val[v[0]] : val[i][v[i]], on ? C_WHT : C_DIM, AL_CENTER, 0);
    }
    info_box(272, 44, 200, 198); /* the preview: what the choice does */
    int r = page_row, cv = v[r];
    text(284, 56, 1, r == 0 ? items_val[cv] : val[r][cv], C_YEL, AL_LEFT, 1);
    static const char *const ln[4][2][5] = {
        {{"THE ITEM BOXES GIVE WHAT", "THE ORIGINAL GIVES, BY", "YOUR PLACE.", "", ""},
         {"THE BLUE SHELL NEVER COMES", "OUT OF AN ITEM BOX: THE", "LEADER IS NOT HIT IN THE", "LAST STRETCH. THE REST IS", "AS THE ORIGINAL."}},
        {{"AS THE ORIGINAL: CPUS AHEAD", "OF YOU EASE OFF, CPUS", "BEHIND ARE PULLED BACK UP", "TO THE FIELD.", ""},
         {"EVERY CPU DRIVES ITS OWN", "PACE: NONE WAITS FOR YOU,", "NONE IS PULLED TO YOU.", "THE CPU KART LEVEL IN", "THE VS RULES STILL COUNTS."}},
        {{"VS OFFERS THE CUPS AND THE", "CLASSES YOU HAVE OPENED IN", "THE GRAND PRIX.", "", ""},
         {"VS OFFERS ALL 32 COURSES", "AND THE MIRROR CLASS. ONLY", "VS: THE GRAND PRIX STILL", "OPENS THEM BY ITS TROPHIES;", "NOTHING IS SAVED."}},
        {{"SHY GUY RACES IN MULTI-", "PLAYER ONLY, AS THE", "ORIGINAL.", "", ""},
         {"SHY GUY ON THE DRIVER", "SCREEN OF THE GRAND PRIX,", "TIME TRIALS AND VS, IN HIS", "OWN STANDARD KART. HIS", "RECORDS STAY IF TURNED OFF."}}};
    static const char *const ln_items[3][5] = {
        {"ITEM BOXES GIVE ONLY GREEN", "AND RED SHELLS, SINGLE OR", "THREE, AND THE BLUE ONE,", "BY YOUR PLACE.", ""},
        {"ITEM BOXES GIVE ONLY", "BANANAS, ONE OR THREE.", "", "", ""},
        {"THE ITEM BOXES ARE EMPTY:", "NOBODY HOLDS AN ITEM. A", "RACE OF DRIVING ONLY.", "", ""}};
    text_lines(284, 80, 17, r == 0 && cv >= 2 ? ln_items[cv - 2] : ln[r][cv > 1 ? 1 : cv], 5, 178, C_WHT);
    if (r == 0 && cv >= 2) { /* what the boxes give: the shells, the bananas, or nothing */
        item_icons_load();
        static const signed char show[3][3] = {{5, 3, 14}, {10, -1, -1}, {-1, -1, -1}};
        for (int q = 0; q < 3; q++) {
            int ic = show[cv - 2][q];
            if (ic >= 0 && item_icons[ic].tex) sprite_draw(&item_icons[ic], 318 + q * 40, 162, 36, 36);
        }
    }
    if (r == 0 && cv <= 1) {
        item_icons_load();
        if (item_icons[14].tex) { /* the blue shell, struck through when it is out */
            sprite_draw(&item_icons[14], 354, 162, 36, 36); /* (its bar 3 px under the text above) */
            if (cv == 1) strike(372, 180, 22); /* a red bar in the lettering's navy outline */
        }
    }
    /* the two notes as one block, in one window font (the longer would have dropped to the smaller alone) */
    static const char *const note[2] = {"GRAND PRIX STAYS AS THE GAME", "MULTIPLAYER USES THE GAME'S RULES"};
    static const char *const note_sg[2] = {"NOT IN BATTLE", "MULTIPLAYER USES THE GAME'S RULES"};
    if (r == 3 && cv == 1) { /* his face, as the preview of what the driver screen will offer */
        faces_load();
        if (faces[12].tex) sprite_draw(&faces[12], 352, 160, 40, 40);
    }
    text_lines_al(372, 212, 15, r == 3 ? note_sg : note, 2, 178, C_WHT, AL_CENTER);
    static const Prompt p[] = {{B_CIRCLE, "DONE"}};
    footer(p, 1);
    arrows_hint("CHANGE");
}

static void vs_items_step(int d) {
    if (page_row == 0) cfg_ui.vs_items = (u8)((cfg_ui.vs_items + 5 + d) % 5);
    else if (page_row == 1) cfg_ui.vs_pace ^= 1;
    else if (page_row == 2) cfg_ui.vs_courses ^= 1;
    else cfg_ui.shyguy ^= 1;
}

/* in a VS race, the item boxes' odds as chosen (VS RACES): the roulette (0x020F8A04) weighs 18 items
 * (u16 each, a row of 36 bytes per place) from the tables at *(0x0217BC44 + 4) and *(0x0217BC4C + 4),
 * built anew at each race's start; item 7 is the blue shell (host: a table of only it gives blue
 * shells, then bananas while one is out). Rewritten every frame of the race, cheap. */
static void vs_items_apply(void) {
    /* VS COURSES ALL: on the VS cup screen (11) every cup is open in that screen's object (+0x48, a
     * word per cup, bit 0 as the game set it from the save): the game then lets the cursor in and
     * races the course; the save is not touched (host: a VS race on a locked cup's course and on an
     * open one leave byte-identical saves) */
    give_switches_read();
    int mp = multiplayer_on(); /* every VS RACES option is the game's in multiplayer (audit, t10) */
    sg_menu_state();
    if (cfg_ui.vs_courses && !mp && ui_scene() == 1 && ui_menu_screen() == 11) {
        u32 co = select_obj(0x0217D340);
        for (u32 c = 0; co && c < 8; c++) wr32(co + 0x48 + c * 4, rd32(co + 0x48 + c * 4) | 1);
    }
    /* the CPUs' pace (runtime/src/race_rules.c, builds with it): steady only in a VS race */
    if (&g_race_no_rubber) g_race_no_rubber = ui_scene() == 2 && last_mode == 2 && cfg_ui.vs_pace && !mp;
    int set = cfg_ui.vs_items;
    /* NO ITEMS: the boxes' gift itself not run (race_rules.c, builds with it): no roulette starts */
    if (&g_race_no_items) g_race_no_items = ui_scene() == 2 && last_mode == 2 && set == 4 && !mp;
    if (ui_scene() != 2 || last_mode != 2 || !set || mp) return;
    if (set == 4) { /* NO ITEMS: with race_rules.c the boxes' gift is not run at all; this per-frame
                     * clear stays as the safety net (a build without it: the roulette stopped the
                     * frame it starts, which may show one frame of it). Zero odds alone are not
                     * enough (the roulette's fallback is a banana). Each slot (item id at *0x0217BC2C + 0x4C + 0x210 i) has, 0x30
                     * before it, the roulette's spinning flag, then its timer (- 0x2C) and the item it
                     * will give (- 0x20) (host: each roulette stopped once, the item frame empty, a
                     * 3-lap VS race to its results) */
        u32 m = rd32(0x0217BC2Cu);
        for (u32 i = 0; is_ram_ptr(m) && i < 8; i++) {
            u32 a = m + 0x4C + i * 0x210;
            wr32(a - 0x30, 0), wr32(a - 0x2C, 0), wr32(a - 0x20, 19);
            wr32(a, 19), wr32(a + 8, 0);
        }
        return;
    }
    /* the roulette's items: 0 green, 1 red, 2 banana, 3 fake box, 4 mushroom, 5 three mushrooms,
     * 6 bob-omb, 7 blue, 8 lightning, 9 three greens, 10 three reds, 11 three bananas, 12 star,
     * 13 golden mushroom, 14 bullet bill, 15 blooper, 16 boo (17 unused). A place row left with no
     * weight would fall back to a banana: its first kept item gets 1 then */
    static const u32 keep[4] = {0, ~(1u << 7), (1u << 0) | (1u << 1) | (1u << 7) | (1u << 9) | (1u << 10), (1u << 2) | (1u << 11)};
    static const u32 tables[2] = {0x0217BC44u, 0x0217BC4Cu};
    for (int t = 0; t < 2; t++) {
        u32 rows = rd32(tables[t] + 4), n = rd32(tables[t]);
        if (!is_ram_ptr(rows) || n > 16) continue;
        for (u32 r = 0; r < n; r++) {
            u32 sum = 0, first = 99;
            for (u32 i = 0; i < 18; i++) {
                u32 a = rows + r * 36 + i * 2;
                if (!(keep[set] >> i & 1)) wr16(a, 0);
                else if (first == 99) first = i;
                sum += rd16(a);
            }
            if (!sum && first < 18) wr16(rows + r * 36 + first * 2, 1);
        }
    }
}

/* the boost meter (CONTROLS & DISPLAY): the player's mini-turbo as the game counts it (kart +0x2FC,
 * read only: 0 no drift, 1 drifting, 2 the blue sparks, 3 and on the red ones, host), three cells lit
 * up to it: white drifting, blue, red */
static void boost_meter(float x, float y, int stage) {
    if (spark_meter(x, y + 4, stage)) return; /* the game's own sparks (look layer), 24 px tall above y + 4 */
    static const u32 lit[3] = {RGB(0xF0, 0xF0, 0xF0), RGB(0x40, 0x90, 0xFF), RGB(0xFF, 0x40, 0x30)};
    for (int i = 0; i < 3; i++) {
        rrect(x + i * 34, y, 30, 8, 2, C_DEEP, C_DEEP);
        if (stage > i) rrect(x + i * 34 + 1, y + 1, 28, 6, 2, lit[i], lit[i]);
    }
}

static void settings_page(void) {
    int pg = page_open, nrow = page_count(pg), lrow = page_lrow(pg, page_row);
    header(pg == 4 ? "RACE SCREEN" : "CONTROLS", 0);
    static const char *const lab[12] = {"CONFIRM", "BUTTONS", "STYLE", "MAP", "SPEEDOMETER", "SHELL ALERT", "AUTO GAS", "BOOST METER", "PLACES", "RIVAL ITEMS", "HIT FEED", "TT SPLITS"};
    int clean = cfg_ui.hud == HUD_CLEAN, full = cfg_ui.hud == HUD_FULL;
    const char *val[12] = {cfg_ui.confirm_circle ? "CIRCLE" : "CROSS", cfg_ui.scheme ? "CLASSIC" : "STANDARD",
                           full ? "FULL" : clean ? "CLEAN" : "CLASSIC",
                           clean ? "OFF" : cfg_ui.map == 0 ? "WHOLE TRACK" : cfg_ui.map == 1 ? "RADAR" : "OFF",
                           cfg_ui.speedo ? "ON" : "OFF", cfg_ui.shell_warn ? "ON" : "OFF", cfg_ui.autogas ? "ON" : "OFF", cfg_ui.boost ? "ON" : "OFF",
                           full && cfg_ui.places ? "ON" : "OFF", full && cfg_ui.places && cfg_ui.rivals ? "ON" : "OFF", cfg_ui.hitfeed ? "ON" : "OFF", cfg_ui.tt_splits ? "ON" : "OFF"};
    for (int i = 0; i < nrow; i++) {
        /* rows of 22 at 26 (nine: 20 at 23, as tight as the strip allows): 4 px under the title's line (37) */
        float pitch = nrow > 8 ? 23 : 26, rh = nrow > 8 ? 20 : 22;
        float y = 41 + i * pitch;
        int li = page_lrow(pg, i);
        int on = i == page_row, off = (li == 3 && clean) || ((li == 8 || li == 9) && !full) || (li == 9 && !cfg_ui.places); /* rows the chosen style has no room for */
        tile(14, y, 250, rh, on); /* inset: the lit tile's glow stays clear of the screen's edge */
        if (off) rrect(14, y, 250, rh, 4, 0x90806050, 0x90806050);
        text(26, y + rh / 2 - 5, 1, lab[li], on ? C_YEL : C_WHT, AL_LEFT, 1);
        float vx = picker_arrows(128, 14 + 250, y + rh / 2, on && !off); /* the game's arrows inside the bar, clear of the longest value */
        text(vx, y + rh / 2 - 5, 1, val[li], off ? C_DIM : on ? C_WHT : C_DIM, AL_CENTER, 0);
    }
    const int page_row = lrow; /* below, the preview by the row's meaning (settings_change's numbers) */
    /* the preview: what the row changes, drawn as it will look */
    info_box(272, 44, 200, 198);
    if (page_row == 11) { /* time trials' splits: what the race and the finish show */
        text(284, 52, 1, "TT SPLITS", C_YEL, AL_LEFT, 1);
        static const char *const on_ln[4] = {"IN TIME TRIALS, EACH LAP'S", "TIME UNDER THE CLOCK, AND", "AGAINST A GHOST HOW FAR", "AHEAD OR BEHIND YOU ARE."};
        static const char *const off_ln[4] = {"THE CLOCK ONLY, AS IN THE", "ORIGINAL. THE FINISH STILL", "SHOWS YOUR TIME AND LAPS,", "WITHOUT THE GHOST GAP."};
        text_lines(284, 78, 18, cfg_ui.tt_splits ? on_ln : off_ln, 4, 178, C_WHT);
        if (cfg_ui.tt_splits) { /* a sample: two laps, the second with its gap */
            text(400, 168, 1, "L1  0:31.532", C_WHT, AL_RIGHT, 1);
            text(400, 184, 1, "L2  0:30.904", C_WHT, AL_RIGHT, 1);
            text(458, 184, 1, "-0.412", RGB(120, 255, 140), AL_RIGHT, 1);
        } else
            text(372, 176, 1, "NO SPLITS", C_WHT, AL_CENTER, 0);
    } else if (page_row == 7) { /* the boost meter: what it shows, cycling through the game's three stages */
        text(284, 52, 1, "BOOST METER", C_YEL, AL_LEFT, 1);
        static const char *const ln[5] = {"WHILE YOU DRIFT, YOUR MINI-", "TURBO'S CHARGE ABOVE YOUR", "PLACE: BLUE, THEN RED", "AFTER COUNTER-STEERS. LET", "GO OF R ON RED FOR A BOOST."};
        text_lines(284, 78, 18, ln, 5, 178, C_WHT);
        if (cfg_ui.boost) boost_meter(330, 186, 1 + (int)(g_frame / 40 % 3)); /* (centred in the box: 84 px of sparks) */
        else text(372, 182, 1, "NO BOOST METER", C_WHT, AL_CENTER, 0);
    } else if (page_row == 6) { /* auto gas: what it does, in the box */
        text(284, 52, 1, "AUTO GAS", C_YEL, AL_LEFT, 1);
        static const char *const ln[6] = {"THE KART DRIVES ON BY", "ITSELF ONCE THE RACE IS ON.", "BRAKE STOPS IT; HOLD IT", "STILL TO BACK UP.", "AT THE START COUNT, PRESS", "YOURSELF FOR THE BOOST."};
        text_lines(284, 78, 18, ln, 6, 178, C_WHT);
    } else if (page_row <= 1) {
        text(284, 52, 1, page_row == 0 ? "IN THE MENUS" : "IN THE RACE", C_YEL, AL_LEFT, 1);
        struct { int b; const char *what; } rows[5];
        int nr = 0;
        if (page_row == 0) {
            rows[nr++] = (typeof(rows[0])){cfg_ui.confirm_circle ? B_CIRCLE : B_CROSS, "SELECT"};
            rows[nr++] = (typeof(rows[0])){cfg_ui.confirm_circle ? B_CROSS : B_CIRCLE, "BACK"};
        } else {
            rows[nr++] = (typeof(rows[0])){B_CROSS, "GAS"};
            rows[nr++] = (typeof(rows[0])){cfg_ui.scheme ? B_CIRCLE : B_SQUARE, "BRAKE"};
            rows[nr++] = (typeof(rows[0])){cfg_ui.scheme ? B_SQUARE : B_CIRCLE, "ITEM (ALSO L)"};
            rows[nr++] = (typeof(rows[0])){B_R, "JUMP, DRIFT"};
            rows[nr++] = (typeof(rows[0])){B_TRIANGLE, "LOOK BACK"};
        }
        for (int i = 0; i < nr; i++) { /* one button per line, as the PSP's own glyphs */
            button(286, 84 + i * 24, rows[i].b);
            text(310, (float)(int)(84 + i * 24 - text_cap_h(1) / 2 + 0.5f), 1, rows[i].what, C_WHT, AL_LEFT, 0); /* centred on the glyph */
        }
    } else { /* a small race screen with what stays on it */
        float x = 282, y = 58, w = 180, h = 102, k = w / 480;
        vgrad(x, y, w, h * 0.45f, RGB(0x60, 0xA8, 0xF0), RGB(0xB8, 0xDC, 0xF8));
        vgrad(x, y + h * 0.45f, w, h * 0.55f, RGB(0x60, 0x68, 0x78), RGB(0x40, 0x48, 0x58));
        if (!hud_frame(x + 8 * k, y + 8 * k, 46 * k, 46 * k)) { /* item slot: the race's own item frame */
            rrect(x + 8 * k, y + 8 * k, 46 * k, 46 * k, 2, C_DEEP, C_DEEP);
            frame_rect(x + 8 * k, y + 8 * k, 46 * k, 46 * k, 1, C_WHT);
        }
        text_raw(x + w - 46, y + 3, 1, "1/3", RGB(0xFF, 0x90, 0x30)); /* lap */
        if (!big_number(x + 10, y + h - 13, 10, "1", RGB(0xFF, 0x70, 0x30), C_DEEP, AL_CENTER)) /* (10 px: under the speedometer line, 4 px clear) */ text_raw(x + 4, y + h - 13, 1, "1ST", RGB(0xFF, 0x50, 0x30)); /* place, in the game's bold digits */
        if (cfg_ui.speedo) text_raw(x + 4, y + h - 27, 1, "78 KM/H", C_WHT);
        if (cfg_ui.shell_warn && page_row == 5) { /* the red warning at the bottom centre */
            item_icons_load();
            if (!hud_frame(x + w / 2 - 10, y + h - 21, 20, 20)) rrect(x + w / 2 - 9, y + h - 19, 18, 16, 3, 0xC0200AE0, 0xC0200AE0); /* as in the race: the item frame */
            if (item_icons[3].tex) sprite_draw(&item_icons[3], x + w / 2 - 8, y + h - 19, 16, 16);
        }
        int classic = cfg_ui.hud == HUD_CLASSIC;
        if (full || classic) text_raw(x + w - 46, y + 15, 1, "0:42", C_WHT);
        faces_load();
        item_icons_load();
        if (full && cfg_ui.places)
            for (int i = 0; i < 3; i++) {
                rrect(x + w - 20, y + 30 + i * 13, 18, 11, 2, i == 2 ? C_YEL : 0xE8401808, i == 2 ? C_YEL : 0xE8401808); /* as the race's chips */
                frame_rect(x + w - 20, y + 30 + i * 13, 18, 11, 1, i == 2 ? C_WHT : RGB(0x90, 0xA8, 0xE0));
                int ch = i == 2 ? 0 : i ? 7 : 5;
                if ((*face_of(ch)).tex) sprite_draw(&(*face_of(ch)), x + w - 12, y + 29 + i * 13, 11, 11);
                if (cfg_ui.rivals && i < 2 && item_icons[i ? 10 : 3].tex) sprite_draw(&item_icons[i ? 10 : 3], x + w - 33, y + 29 + i * 13, 11, 11); /* a rival's item left of its chip */
            }
        int map = page_row == 3 ? (clean ? 2 : cfg_ui.map) : (clean ? 2 : cfg_ui.map);
        if (map == 0) { /* a small loop with a dot */
            for (int i = 0; i < 24; i++) {
                float a = i * 0.2618f;
                disc(x + w - 32 + 22 * cosf(a), y + h - 22 + 12 * sinf(a), 1.6f, C_WHT);
            }
            disc(x + w - 10, y + h - 22, 3, C_YEL);
        }
        if (map == 1) disc(x + w - 26, y + h - 24, 20, 0xC0301008);
        static const char *const what[3] = {"PLACES, TIME AND MAP", "ITEM, LAP AND PLACE ONLY", "TIME AND MAP, LIKE THE ORIGINAL"};
        if (page_row == 10 && cfg_ui.hitfeed) { /* a hit: who threw, the item, who it hit, as in the race */
            int fa = 7, fv = 0; /* Luigi's red shell on Mario */
            rrect(x + w / 2 - 30, y + h - 22, 60, 18, 4, 0xB0301008, 0xB0301008);
            if (faces[fa].tex) sprite_draw(&faces[fa], x + w / 2 - 28, y + h - 21, 16, 16);
            if (item_icons[3].tex) sprite_draw(&item_icons[3], x + w / 2 - 8, y + h - 21, 16, 16);
            if (faces[fv].tex) sprite_draw(&faces[fv], x + w / 2 + 12, y + h - 21, 16, 16);
        }
        const char *line1 = page_row == 10 ? (cfg_ui.hitfeed ? "WHO HIT WHOM, FOR 3 SECONDS" : "NO HIT FEED") : page_row == 8 ? (!full ? "PLACES: FULL STYLE ONLY" : cfg_ui.places ? "WHO IS AHEAD AND BEHIND" : "NO PLACES COLUMN")
                          : page_row == 9 ? (!full || !cfg_ui.places ? "WITH THE PLACES COLUMN ONLY" : cfg_ui.rivals ? "WHAT YOUR RIVALS HOLD" : "NO RIVAL ITEMS")
                          : page_row == 5 ? (cfg_ui.shell_warn ? "RED SHELL BEHIND YOU" : "NO SHELL WARNING") : page_row == 4 ? (cfg_ui.speedo ? "YOUR SPEED ABOVE THE PLACE" : "NO SPEEDOMETER") : page_row == 2 ? what[cfg_ui.hud] : clean ? "CLEAN: NO MAP" : cfg_ui.map == 0 ? "THE WHOLE COURSE" : cfg_ui.map == 1 ? "AROUND YOU" : "NO MAP";
        text(372, 176, 1, line1, C_WHT, AL_CENTER, 0);
        if (page_row == 2 || page_row == 3) { /* only where the map is the subject (audit C1) */
            text(372, 196, 1, "SELECT CHANGES THE MAP", C_DIM, AL_CENTER, 0);
            text(372, 212, 1, "IN THE RACE", C_DIM, AL_CENTER, 0);
        }
    }
    static const Prompt p[] = {{B_CIRCLE, "DONE"}};
    footer(p, 1);
    arrows_hint("CHANGE");
}

/* test switch mkds_sprite_check (with an input script; read at boot, menus only): every picture we
 * take from the game's files is checked against what the file holds, so nothing is cut at the right or
 * bottom (the user: too many "right and bottom" faults). Per sprite: its texture against the full
 * extent of the cell's OBJs, and its opaque pixels' box; per course photo and arena picture: the
 * part kept against the tiles the file has. "CUT" lines are faults; "EDGE" lines are art reaching the
 * texture's edge (expected only where the art itself does). */
static int sprite_box(const Sprite *sp, int *l, int *t, int *r, int *b) {
    *l = *t = 9999, *r = *b = -1;
    for (int y = 0; sp->tex && y < sp->h; y++)
        for (int x = 0; x < sp->w; x++)
            if (sp->tex[y * sp->w + x] >> 24) {
                if (x < *l) *l = x;
                if (y < *t) *t = y;
                if (x > *r) *r = x;
                if (y > *b) *b = y;
            }
    return *r >= 0;
}
static int sprite_check_set(const char *name, const Sprite *set, int n, const u8 *ncer, u32 ncer_n, int first_cell, int centre) {
    int bad = 0;
    for (int i = 0; i < n; i++) {
        const Sprite *sp = &set[i];
        int x0, y0, x1, y1, l, t, r, b;
        if (!sp->tex) { plat_log("sprite check %s %d: not loaded\n", name, i); continue; }
        int ext = ncer && cell_extent(ncer, ncer_n, first_cell + i, &x0, &y0, &x1, &y1);
        int need_w = ext ? (centre ? 2 * (x1 > -x0 ? x1 : -x0) : x1 - x0) : 0, need_h = ext ? (centre ? 2 * (y1 > -y0 ? y1 : -y0) : y1 - y0) : 0;
        sprite_box(sp, &l, &t, &r, &b);
        int cut = ext && (sp->w < need_w || sp->h < need_h);
        bad += cut;
        plat_log("sprite check %s %d: %s tex %dx%d, cell extent %dx%d, art %d..%d x %d..%d%s\n", name, i, cut ? "CUT" : "ok",
                 sp->w, sp->h, need_w, need_h, l, r, t, b, (r == sp->w - 1 || b == sp->h - 1) ? " EDGE" : "");
    }
    return bad;
}
static void sprite_check(void) {
    int bad = 0;
    Narc a, b2;
    faces_load(), heads_load(), cups_load(), item_icons_load(), map_items_load();
    if (narc_open(&a, "data/Main2D_us.carc")) {
        u32 n;
        const u8 *e = narc_file(&a, "player_character_L.nce.ncer", &n);
        bad += sprite_check_set("face", faces, 12, e, n, 0, 0);
        e = narc_file(&a, "player_character_M.nce.ncer", &n);
        bad += sprite_check_set("head", heads, 12, e, n, 0, 0);
        free(a.data);
    }
    if (narc_open(&a, "data/Scene/Menu.carc")) {
        u32 n;
        const u8 *e = narc_file(&a, "common/cup_mark.nce.ncer", &n);
        bad += sprite_check_set("cup", cup_marks, 8, e, n, 0, 0);
        e = narc_file(&a, "common/trophy_icon.nce.ncer", &n);
        for (int m = 0; m < 3; m++) {
            Sprite col[8];
            for (int i = 0; i < 8; i++) col[i] = trophies[i][m];
            bad += sprite_check_set("trophy", col, 8, e, n, 0, 0);
        }
        free(a.data);
    }
    if (narc_open(&a, "data/Scene/Race.carc")) {
        u32 n;
        const u8 *e = narc_file(&a, "race_m.NCER", &n);
        bad += sprite_check_set("item", item_icons, 18, e, n, 13, 1);
        e = narc_file(&a, "race_s.NCER", &n);
        static const short cell[6] = {76, 77, 75, 84, 85, 86};
        for (int i = 0; i < 6; i++) bad += sprite_check_set("mapitem", &map_items[i], 1, e, n, cell[i], 0);
        free(a.data);
    }
    (void)b2;
    for (int c = 0; c < 32; c++) /* course photos: the part kept (64 x 64) against the tiles drawn */
        if (course_picture(c)) {
            int l, t, r, b;
            sprite_box(&course_pic, &l, &t, &r, &b);
            int cut = r >= course_pic_w && t < course_pic.h; /* art right of the kept width, in the kept rows */
            plat_log("sprite check course %d: tex %dx%d kept %dx%d, art %d..%d x %d..%d%s\n", c, course_pic.w, course_pic.h,
                     course_pic_w, course_pic.h, l, r, t, b, cut ? " (frame columns past the photo)" : "");
        }
    for (int i = 0; i < 6; i += 2)
        if (arena_picture(i)) {
            int l, t, r, b;
            sprite_box(&arena_pic, &l, &t, &r, &b);
            plat_log("sprite check arena %d: art %d..%d x %d..%d in a 106 x 80 window%s\n", i, l, r, t, b,
                     (r >= 105 || b >= 79) ? " EDGE" : "");
        }
    plat_log("sprite check: %d CUT\n", bad);
}

static void cfg_boot(void) {
    static int done;
    if (done) return;
    done = 1, cfg_load();
    char path[300], ap[300]; /* test switches, read here (never during a race) */
    snprintf(path, sizeof path, "%s/mkds_win_cup", plat_game_dir());
    snprintf(ap, sizeof ap, "%s/mkds_autoplay.txt", plat_game_dir());
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0), fa = sceIoOpen(ap, PSP_O_RDONLY, 0);
    if (fa < 0) { /* any input script: the DS-key one or the audit's pad-driven one */
        snprintf(ap, sizeof ap, "%s/mkds_autoplay_psp.txt", plat_game_dir());
        fa = sceIoOpen(ap, PSP_O_RDONLY, 0);
    }
    { /* mkds_save_poke (test runs only): "off=value,..." bytes into the save's RAM copy in the menus,
       * to show screens that need saved progress (the mission levels, records) */
        char pp[300];
        snprintf(pp, sizeof pp, "%s/mkds_save_poke", plat_game_dir());
        SceUID fp = fa >= 0 ? sceIoOpen(pp, PSP_O_RDONLY, 0) : -1;
        if (fp >= 0) {
            static char txt[2048];
            int n = sceIoRead(fp, txt, sizeof txt - 1);
            sceIoClose(fp);
            for (char *q = txt; n > 0 && *q && n_pokes < 256;) {
                char *e;
                u32 off = (u32)strtoul(q, &e, 0);
                if (*e != '=') break;
                pokes[n_pokes][0] = (u16)off, pokes[n_pokes][1] = (u16)strtoul(e + 1, &e, 0), n_pokes++;
                q = *e == ',' ? e + 1 : e;
            }
        }
    }
    if (fa >= 0) { /* mkds_sprite_check: see sprite_check */
        char sc[300];
        snprintf(sc, sizeof sc, "%s/mkds_sprite_check", plat_game_dir());
        SceUID fs = sceIoOpen(sc, PSP_O_RDONLY, 0);
        if (fs >= 0) sceIoClose(fs), sprite_check();
    }
    sw_win_cup = 0;
    if (fd >= 0 && fa >= 0) { /* the standing to aim for: 1 (no value) gold, 2 silver, 3 bronze */
        char t[4] = {0};
        sceIoRead(fd, t, 3);
        sw_win_cup = t[0] >= '1' && t[0] <= '3' ? t[0] - '0' : 1;
    }
    if (fd >= 0) sceIoClose(fd);
    if (fa >= 0) sceIoClose(fa);
}
static int cfg_map_mode(void) { /* radar_mode: 1 whole track, 0 radar, 2 off */
    if (cfg_ui.hud == HUD_CLEAN) return 2;
    return cfg_ui.map == 0 ? 1 : cfg_ui.map == 1 ? 0 : 2;
}
static int cfg_hud(void) { return cfg_ui.hud; }

static void cfg_map_from_mode(int mode) {
    u8 m = mode == 1 ? 0 : mode == 0 ? 1 : 2;
    if (cfg_ui.hud != HUD_CLEAN && m != cfg_ui.map) cfg_ui.map = m, map_dirty = 1;
}

#ifdef UI_MONKEY
/* A walk of the menus by buttons alone (test builds): 10 s of random presses, then ○ every 0.7 s until the main menu
 * is back. A place that keeps the player longer than 30 s is logged with its scene, screen and a question left up. */
u32 ui_monkey_keys(u32 seed) {
    static u32 rng, phase_at, key, until, next, trip, was_sc = 99, was_scr;
    static int back, worst;
    if (!rng) rng = seed * 2654435761u + 1, phase_at = g_frame;
    int sc = ui_scene(), scr = sc == 1 ? ui_menu_screen() : -1;
    if ((u32)sc != was_sc || (u32)scr != was_scr) was_sc = (u32)sc, was_scr = (u32)scr, plat_log("walk %u: scene %d screen %d\n", trip, sc, scr);
    if (sc == 2) { /* a race: out by its menu: START, up to QUIT, ×, YES, × */
        static const u16 q[8] = {8, 0x40, 1, 0x10, 1, 0, 1, 0};
        u32 t = g_frame % 480;
        phase_at = g_frame, back = 1;
        return t % 60 < 4 ? q[t / 60] : 0;
    }
    if (!back && g_frame - phase_at > (seed >= 100 ? 2700u : 600u)) back = 1, phase_at = g_frame;
    if (back) {
        u32 t = g_frame - phase_at;
        if (sc == 0 && !mp_open && t > 60) {
            if ((int)t > worst) worst = (int)t;
            plat_log("walk %u: back in %u frames (worst %d)\n", trip++, t, worst);
            back = 0, phase_at = g_frame;
            return 0;
        }
        if (t == 1800) {
            plat_log("STUCK: walk %u scene %d screen %d question %d emblem %08X edit %08X options %08X\n", trip, sc, scr, game_question(), rd32(0x021A9BDC), rd32(0x021A9BCC), rd32(0x021A9BB4));
        }
        if (sc == 14) return t % 90 < 4 ? 1 : t % 90 >= 45 && t % 90 < 49 ? 0x10 : 0; /* the name's question */
        if (sc == 3) return t % 80 < 4 ? 8 : t % 80 >= 40 && t % 80 < 44 ? 1 : 0; /* the emblem: START, SAVE & QUIT */
        if (sc == 11 || sc == 9 || t > 1800) return g_frame % 40 < 4 ? (g_frame / 40 & 1 ? 1 : 2) : 0;
        return t % 42 < 4 ? 2 : 0;
    }
    if (g_frame >= next) {
        rng = rng * 1664525u + 1013904223u;
        static const u16 pick[16] = {1, 1, 1, 1, 1, 1, 0x80, 0x80, 0x80, 0x40, 0x10, 0x20, 2, 8, 4, 0x400};
        key = pick[rng >> 28];
        until = g_frame + 3 + (rng >> 20 & 3), next = until + 16 + (rng >> 12 & 63);
    }
    return g_frame < until ? key : 0;
}
#endif
