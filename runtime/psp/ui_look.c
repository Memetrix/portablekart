/* The look layer of the native UI (#included by ui.c, sharing its statics): colours, shapes, the
 * fonts and text, and the template every screen is built from (background, header, buttons, footer,
 * tiles). ui.c keeps the screens' logic: keys, cursors, the game's state. */

/* the palette (ABGR) */
#define RGB(r, g, b) (0xFF000000u | (u32)(b) << 16 | (u32)(g) << 8 | (u32)(r))
/* The colours of the game's own menu art, read from its palettes (the mode bars, the text windows,
 * the return strip): royal blue bars with a light rim and a black outline, the lit bar sky blue,
 * lettering white or yellow in a navy outline, text windows in slate blue with a white rim. */
#define C_DEEP RGB(0x00, 0x00, 0x4A)  /* lettering outline */
#define C_NAVY RGB(0x08, 0x08, 0x6B)  /* the bars' shaded edge */
#define C_TILE0 RGB(0x18, 0x10, 0xDE) /* royal blue bars */
#define C_TILE1 RGB(0x10, 0x08, 0xCE)
#define C_ON0 RGB(0x6B, 0xB5, 0xF7)   /* the lit bar */
#define C_ON1 RGB(0x5A, 0xA5, 0xEF)
#define C_YEL RGB(0xF7, 0xFF, 0x42)   /* lit lettering */
#define C_WHT RGB(0xFF, 0xFF, 0xFF)
#define C_DIM RGB(0xA5, 0xCE, 0xFF)   /* the bars' light rim, secondary lettering */
#define C_RED RGB(0xFF, 0x29, 0x4A)   /* the return arrow */
#define C_ROW RGB(0x10, 0x08, 0xCE)   /* list rows: the bars' body */
#define C_PANEL RGB(0x4A, 0x5A, 0xCE) /* text windows */
#define C_EDGE RGB(0xFF, 0xFF, 0xFF)  /* white rims */
#define C_SKY0 RGB(0xA8, 0xC8, 0xF0)  /* the background when the image's art is missing */
#define C_SKY1 RGB(0x90, 0xB0, 0xE0)
#define C_BTN RGB(0x08, 0x08, 0x6B)
#define C_STRIP RGB(0xC6, 0xC6, 0xCE) /* the return strip */
#define C_GOLD0 RGB(0xFF, 0xE7, 0x8C) /* titles: gold from top to bottom, navy outline, white rim */
#define C_GOLD1 RGB(0xB5, 0x94, 0x08)
#define C_TNAVY RGB(0x18, 0x29, 0x52)
#define C_TLINE RGB(0x29, 0x5A, 0xCE) /* the line under a title */
#define C_LETTER RGB(0x52, 0xA5, 0xFF) /* the bars' lettering when not lit */

static void blend_on(void) {
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
}

static void colored(int prim, CV *v, int n) {
    sceGuDisable(GU_TEXTURE_2D);
    sceGuShadeModel(GU_SMOOTH); /* (the main menu's frame came in flat: the card's gradients drew per triangle) */
    int bl = 0;
    for (int i = 0; i < n; i++) bl |= (v[i].c >> 24) != 0xFF;
    if (bl) blend_on();
    sceGuDrawArray(prim, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, n, 0, v);
    if (bl) sceGuDisable(GU_BLEND);
}

/* a five-pointed star (the game's rank stars) */
static void star5(float cx, float cy, float r, u32 c) {
    CV *v = sceGuGetMemory(12 * sizeof(CV));
    v[0] = (CV){c, cx, cy, 0};
    for (int i = 0; i <= 10; i++) {
        float a = -1.5707963f + i * 0.6283185f, rr = (i & 1) ? r * 0.45f : r;
        v[i + 1] = (CV){c, cx + rr * cosf(a), cy + rr * sinf(a), 0};
    }
    colored(GU_TRIANGLE_FAN, v, 12);
}

static void rect(float x, float y, float w, float h, u32 c) {
    CV *v = sceGuGetMemory(2 * sizeof(CV));
    v[0] = (CV){c, x, y, 0};
    v[1] = (CV){c, x + w, y + h, 0};
    colored(GU_SPRITES, v, 2);
}

/* vertical gradient, top colour to bottom colour */
static void vgrad(float x, float y, float w, float h, u32 top, u32 bot) {
    CV *v = sceGuGetMemory(4 * sizeof(CV));
    v[0] = (CV){top, x, y, 0};
    v[1] = (CV){top, x + w, y, 0};
    v[2] = (CV){bot, x, y + h, 0};
    v[3] = (CV){bot, x + w, y + h, 0};
    colored(GU_TRIANGLE_STRIP, v, 4);
}

/* a rectangle with its corners cut by r (reads as rounded at this size) */
static void box_add(float x, float y, float w, float h);
static void boxes_reset(void);
static void rrect(float x, float y, float w, float h, float r, u32 top, u32 bot) {
    lay_box(x, y, w, h);
    if (w >= 24 && h >= 12) box_add(x, y, w, h);
    vgrad(x + r, y, w - 2 * r, h, top, bot);
    vgrad(x, y + r, r, h - 2 * r, top, bot);
    vgrad(x + w - r, y + r, r, h - 2 * r, top, bot);
}

static void frame_rect(float x, float y, float w, float h, float t, u32 c) {
    rect(x, y, w, t, c);
    rect(x, y + h - t, w, t, c);
    rect(x, y + t, t, h - 2 * t, c);
    rect(x + w - t, y + t, t, h - 2 * t, c);
}

enum { DISC_N = 24 };
static float disc_cs[DISC_N + 1][2];

static void disc(float cx, float cy, float r, u32 c) {
    CV *v = sceGuGetMemory((DISC_N + 2) * sizeof(CV));
    v[0] = (CV){c, cx, cy, 0};
    for (int i = 0; i <= DISC_N; i++) v[i + 1] = (CV){c, cx + r * disc_cs[i][0], cy + r * disc_cs[i][1], 0};
    colored(GU_TRIANGLE_FAN, v, DISC_N + 2);
}

/* --- text: our 5x7 font as a T8 texture, one glyph per 8 px cell, tinted by the vertex colour --- */

static u8 __attribute__((aligned(16))) font_tex[64 * 8 * 8]; /* 64 glyphs in a 512x8 strip */
static u32 __attribute__((aligned(16))) font_clut[16];

static void ui_init(void) {
    static int done;
    if (done) return;
    done = 1;
    for (int g = 0; g < 64; g++)
        for (int y = 0; y < 7; y++)
            for (int x = 0; x < 5; x++)
                if (ui_font5x7[g][y] & (0x10 >> x)) font_tex[y * 512 + g * 8 + x] = 1;
    font_clut[1] = 0xFFFFFFFF;
    sceKernelDcacheWritebackRange(font_tex, sizeof font_tex);
    sceKernelDcacheWritebackRange(font_clut, sizeof font_clut);
    for (int i = 0; i <= DISC_N; i++) {
        float a = i * 6.2831853f / DISC_N;
        disc_cs[i][0] = cosf(a), disc_cs[i][1] = sinf(a);
    }
}

static int glyph_of(int ch) {
    if (ch >= 'a' && ch <= 'z') ch -= 32;
    if (ch < 32 || ch >= 96) ch = '?';
    return ch - 32;
}

/* The game's own fonts (data/Main2D.carc: marioFont 12x13 at 2 bpp with its outline for titles,
 * LC_Font_m 11x15 and LC_Font_s 9x11 at 1 bpp for the rest), ASCII 32..126 laid out in a T8 atlas
 * of 16 cells per row; the 5x7 font stays as the fallback. */
typedef struct {
    u8 *tex;
    int tw, th, cw, ch, bpp, cap_top, base, ok; /* cap_top, base: the top and bottom rows of 'A' */
    int pw, ph; /* the atlas pitch: each glyph's cell with a clear texel all round (no neighbour bleeds in) */
    u8 left[97], width[97], adv[97]; /* ASCII 32..126, then 127 the fonts' star (U+2605: ranks), 128 the copyright sign */
} NFont;
static NFont nf_title, nf_mid, nf_small;

static void nfont_load(NFont *f, const Narc *a, const char *name) {
    u32 n;
    const u8 *d = narc_file(a, name, &n);
    if (!d || memcmp(d, "RTFN", 4)) return;
    const u8 *cglp = nitro_sect(d, n, "PLGC"), *cwdh = nitro_sect(d, n, "HDWC");
    if (!cglp || !cwdh) return;
    f->cw = cglp[8], f->ch = cglp[9];
    u32 cb = le16(cglp + 10);
    f->bpp = cglp[14];
    const u8 *gl = cglp + 16;
    u32 nglyph = (le32(cglp + 4) - 16) / cb;
    u16 gmap[97];
    for (int i = 0; i < 97; i++) gmap[i] = 0xFFFF;
    for (u32 o = le16(d + 12); o + 8 <= n;) { /* every CMAP section */
        if (!memcmp(d + o, "PAMC", 4)) {
            u32 fc = le16(d + o + 8), lc = le16(d + o + 10), type = le16(d + o + 12);
            const u8 *p = d + o + 20;
            for (u32 s = 0; s < 97; s++) {
                u32 c = s < 95 ? 32 + s : s == 95 ? 0x2605 : 0xA9; /* slot 95 (char 127): the star; 96 (char 128): the copyright sign */
                if (type == 0 && c >= fc && c <= lc) gmap[s] = (u16)(le16(p) + c - fc);
                else if (type == 1 && c >= fc && c <= lc && le16(p + (c - fc) * 2) != 0xFFFF) gmap[s] = (u16)le16(p + (c - fc) * 2);
                else if (type == 2)
                    for (u32 k = 0, cnt = le16(p); k < cnt; k++)
                        if (le16(p + 2 + k * 4) == c) gmap[s] = (u16)le16(p + 4 + k * 4);
            }
        }
        u32 sz = le32(d + o + 4);
        if (!sz) break;
        o += sz;
    }
    u32 wfirst = le16(cwdh + 8), wlast = le16(cwdh + 10);
    f->pw = f->cw + 2, f->ph = f->ch + 2;
    f->tw = 1, f->th = 1;
    while (f->tw < 16 * f->pw) f->tw <<= 1;
    while (f->th < 7 * f->ph) f->th <<= 1; /* seven rows of 16: ASCII, then the star and the copyright sign */
    f->tex = memalign(16, (u32)(f->tw * f->th));
    if (!f->tex) return;
    memset(f->tex, 0, (u32)(f->tw * f->th));
    f->cap_top = 0;
    for (int i = 0; i < 97; i++) {
        u32 g = gmap[i];
        if (g >= nglyph) {
            f->adv[i] = (u8)(f->cw / 2);
            continue;
        }
        if (g >= wfirst && g <= wlast) {
            const u8 *w = cwdh + 16 + (g - wfirst) * 3;
            f->left[i] = w[0], f->width[i] = w[1], f->adv[i] = w[2];
        } else {
            f->width[i] = f->adv[i] = (u8)f->cw;
        }
        const u8 *gb = gl + g * cb;
        int ox = (i % 16) * f->pw + 1, oy = (i / 16) * f->ph + 1;
        for (int y = 0; y < f->ch; y++)
            for (int x = 0; x < f->cw; x++) {
                u32 bit = (u32)(y * f->cw + x) * (u32)f->bpp;
                u32 v = (gb[bit / 8] >> (8 - f->bpp - bit % 8)) & ((1u << f->bpp) - 1);
                f->tex[(oy + y) * f->tw + ox + x] = (u8)v;
            }
    }
    /* the top row of 'A' */
    for (int y = 0, i = 'A' - 32; y < f->ch && !f->cap_top; y++)
        for (int x = 0; x < f->cw; x++)
            if (f->tex[((i / 16) * f->ph + 1 + y) * f->tw + (i % 16) * f->pw + 1 + x]) {
                f->cap_top = y ? y : -1;
                break;
            }
    if (f->cap_top < 0) f->cap_top = 0;
    /* the gap between letters: the game's text canvas puts one pixel between the window fonts'
     * glyphs (their advance is often just the glyph's width: drawn back to back they ran together) */
    if (f->bpp == 1)
        for (int i = 0; i < 97; i++) f->adv[i]++;
    f->base = f->cap_top;
    for (int y = f->ch - 1, i = 'A' - 32; y > f->cap_top && f->base == f->cap_top; y--)
        for (int x = 0; x < f->cw; x++)
            if (f->tex[((i / 16) * f->ph + 1 + y) * f->tw + (i % 16) * f->pw + 1 + x]) {
                f->base = y;
                break;
            }
    sceKernelDcacheWritebackRange(f->tex, (u32)(f->tw * f->th));
    f->ok = 1;
}

static void fonts_load(void) {
    static int done;
    if (done) return;
    done = 1;
    Narc a;
    if (!narc_open(&a, "data/Main2D.carc")) return;
    nfont_load(&nf_title, &a, "marioFont.NFTR");
    nfont_load(&nf_mid, &a, "LC_Font_m.NFTR");
    nfont_load(&nf_small, &a, "LC_Font_s.NFTR");
    free(a.data);
}

/* which of the game's fonts, at what scale, for text at scale sc: marioFont (its lettering, with its
 * own outline) for titles and large labels, LC_Font_m and LC_Font_s (its windows' text) for the rest,
 * at their own pixel size; Nunito only when the image's fonts are missing */
static int brand_text;
static u32 text_outline; /* marioFont's outline colour for the next text (0: the lettering's navy) */
static float fit_k = 1; /* the current squeeze of text (the text guard, text_fit) */
static int small_fit; /* a line too long for LC_Font_m tried in LC_Font_s before it is squeezed */
static const NFont *nfont_for(float sc, float *k) {
    fonts_load();
    /* LC_Font_s reads thin at the PSP's density: only for a line LC_Font_m would have to squeeze */
    const NFont *f = brand_text || sc >= 2 ? &nf_title : small_fit && nf_small.ok ? &nf_small : &nf_mid;
    *k = (sc >= 3 ? 2 : 1) * fit_k;
    return f->ok ? f : 0;
}

static float nfont_w(const NFont *f, const char *s, float k) {
    float w = 0;
    for (; *s; s++) {
        int c = (unsigned char)*s;
        w += (c >= 32 && c <= 128 ? f->adv[c - 32] : f->cw / 2) * k;
    }
    return w;
}

/* Nunito (tools/ui/soft_font.py, SIL OFL): 4-bit alpha atlases tinted by the vertex colour */
static const SoftFont *soft_for(float sc, float *k) {
    *k = (sc >= 3 ? 1.5f : 1) * fit_k;
    return sc >= 2 ? &soft_big : sc > 1.2f ? &soft_mid : &soft_small;
}

static float soft_w(const SoftFont *f, const char *s, float k) {
    float w = 0;
    for (; *s; s++) {
        int c = (unsigned char)*s;
        w += (c >= 32 && c < 127 ? f->adv[c - 32] : f->adv['?' - 32]) * k;
    }
    return w;
}

static u32 __attribute__((aligned(16))) soft_clut[16];

static void soft_draw(const SoftFont *f, float x, float y, float k, const char *s, u32 c) {
    int n = (int)strlen(s);
    if (!n) return;
    if (!soft_clut[15]) {
        for (int i = 0; i < 16; i++) soft_clut[i] = (u32)(i * 17) << 24 | 0xFFFFFF;
        sceKernelDcacheWritebackRange(soft_clut, sizeof soft_clut);
    }
    sceGuEnable(GU_TEXTURE_2D);
    sceGuClutMode(GU_PSM_8888, 0, 0x0F, 0);
    sceGuClutLoad(2, soft_clut);
    sceGuTexMode(GU_PSM_T4, 0, 0, 0);
    ge_tex(f->px, f->w, f->h, f->w);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexFilter(k == 1 ? GU_NEAREST : GU_LINEAR, k == 1 ? GU_NEAREST : GU_LINEAR);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    blend_on();
    TCV *v = sceGuGetMemory(2 * n * sizeof(TCV));
    y -= f->cap_top * k;
    for (int i = 0; i < n; i++) {
        int ch = (unsigned char)s[i];
        int g = ch >= 32 && ch < 127 ? ch - 32 : '?' - 32;
        float u0 = (float)((g % 16) * f->cw), v0 = (float)((g / 16) * f->ch);
        v[2 * i] = (TCV){u0, v0, c, x - k, y - k, 0};
        v[2 * i + 1] = (TCV){u0 + f->cw, v0 + f->ch, c, x - k + f->cw * k, y - k + f->ch * k, 0};
        x += f->adv[g] * k;
    }
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2 * n, 0, v);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_TEXTURE_2D);
}

/* the height of the capitals of text at scale sc (what a line is centred by) */
static float text_cap_h(float sc) {
    float k;
    const NFont *f = nfont_for(sc, &k);
    if (f) return (f->base - f->cap_top + 1) * (f->bpp == 1 ? (k >= 1.5f ? 2 : 1) : k);
    const SoftFont *sf = soft_for(sc, &k);
    return (sf->ascent - sf->cap_top) * k;
}

/* text width in pixels at scale s */
static float text_w(const char *s, float sc) {
    float k;
    const NFont *f = nfont_for(sc, &k);
    if (f) return nfont_w(f, s, k);
    const SoftFont *sf = soft_for(sc, &k);
    return soft_w(sf, s, k);
}

static void nfont_draw(const NFont *f, float x, float y, float k, const char *s, u32 c, u32 outline) {
    int n = (int)strlen(s);
    if (!n) return;
    /* 1: the colour; 2 (marioFont): its outline (3 is unused). The CLUT goes in the display list:
     * the GE reads it when the list runs, after later text has changed any shared copy */
    u32 *cl = (u32 *)(((uintptr_t)sceGuGetMemory(16 * 4 + 16) + 15) & ~(uintptr_t)15);
    memset(cl, 0, 16 * 4);
    cl[1] = c;
    cl[2] = cl[3] = outline ? outline : text_outline ? text_outline : C_DEEP;
    /* The window fonts (1 bpp) are drawn at their own pixels (1x, or 2x for big text) whatever the
     * squeeze: a squeezed line only steps its letters closer. Filtered, their one-pixel strokes broke
     * up into dark smudges (seen on the light-blue bars). marioFont squeezed is filtered and blended,
     * its clear texels taking the outline's colour so the edges do not darken. */
    int crisp = f->bpp == 1 || k == 1 || k == 2;
    float kg = f->bpp == 1 ? (k >= 1.5f ? 2 : 1) : k;
    if (!crisp) cl[0] = cl[2] & 0xFFFFFF;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
    sceGuClutLoad(2, cl);
    sceGuTexMode(GU_PSM_T8, 0, 0, 0);
    ge_tex(f->tex, f->tw, f->th, f->tw);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(crisp ? GU_NEAREST : GU_LINEAR, crisp ? GU_NEAREST : GU_LINEAR);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    if (crisp) {
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    } else {
        blend_on();
    }
    typedef struct {
        float u, v, x, y, z;
    } TV5;
    TV5 *v = sceGuGetMemory(2 * n * sizeof(TV5));
    y -= f->cap_top * kg;
    if (crisp) y = floorf(y + 0.5f);
    int m = 0;
    for (int i = 0; i < n; i++) {
        int ch = (unsigned char)s[i];
        int g = ch >= 32 && ch <= 128 ? ch - 32 : '?' - 32;
        float gx = x + f->left[g] * k; /* the glyph's own left bearing */
        x += f->adv[g] * k;
        if (ch == ' ') continue; /* (the window fonts' space cell is not empty) */
        if (crisp) gx = floorf(gx + 0.5f);
        float u0 = (float)((g % 16) * f->pw + 1), v0 = (float)((g / 16) * f->ph + 1);
        v[m++] = (TV5){u0, v0, gx, y, 0};
        v[m++] = (TV5){u0 + f->cw, v0 + f->ch, gx + f->cw * kg, y + f->ch * kg, 0};
    }
    if (m) sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, m, 0, v);
    if (crisp) sceGuDisable(GU_ALPHA_TEST);
    else sceGuDisable(GU_BLEND);
    sceGuDisable(GU_TEXTURE_2D);
}

static void text5x7(float x, float y, float sc, const char *s, u32 c) {
    int n = (int)strlen(s);
    if (!n) return;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
    sceGuClutLoad(2, font_clut);
    sceGuTexMode(GU_PSM_T8, 0, 0, 0);
    sceGuTexImage(0, 512, 8, 512, font_tex);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    TCV *v = sceGuGetMemory(2 * n * sizeof(TCV));
    for (int i = 0; i < n; i++) {
        int g = glyph_of((unsigned char)s[i]);
        float gx = x + i * 6 * sc;
        v[2 * i] = (TCV){g * 8.0f, 0, c, gx, y, 0};
        v[2 * i + 1] = (TCV){g * 8.0f + 5, 7, c, gx + 5 * sc, y + 7 * sc, 0};
    }
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2 * n, 0, v);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_TEXTURE_2D);
}

/* Layout log for test runs (tools/audit/layout_check.py, tools/ui/text_guard_runs.sh): switch mkds_layout_log: every 10th frame, every text line and panel
 * drawn the frame before goes to the log ("LAY" lines) for tools/audit/layout_check.py */
static int lay_on = -1;
static int lay_nt, lay_nb;
static struct { float x, y, w, h; char s[40]; } lay_t[160];
static struct { float x, y, w, h; } lay_b[160];
static int lay_enabled(void) {
    if (lay_on < 0) {
        char path[300];
        snprintf(path, sizeof path, "%s/mkds_layout_log", plat_game_dir());
        SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        lay_on = fd >= 0;
        if (fd >= 0) sceIoClose(fd);
    }
    return lay_on;
}
static void lay_text(float x, float y, float w, float h, const char *s) {
    if (lay_on != 1 || lay_nt >= 160) return;
    lay_t[lay_nt].x = x, lay_t[lay_nt].y = y, lay_t[lay_nt].w = w, lay_t[lay_nt].h = h;
    snprintf(lay_t[lay_nt++].s, 40, "%s", s);
}
static void lay_box(float x, float y, float w, float h) {
    if (lay_on != 1 || lay_nb >= 160) return;
    lay_b[lay_nb].x = x, lay_b[lay_nb].y = y, lay_b[lay_nb].w = w, lay_b[lay_nb++].h = h;
}
/* the visible part of a piece of the game's art as drawn (tools/ui/align_check.py: text centred in it) */
static int lay_shadow; /* a shadow piece is being drawn: not a box text sits in */
static struct { float x, y, w, h; } lay_c[96];
static int lay_nc;
static void lay_cell(float x, float y, float w, float h) {
    if (lay_on != 1 || lay_nc >= 96) return;
    lay_c[lay_nc].x = x, lay_c[lay_nc].y = y, lay_c[lay_nc].w = w, lay_c[lay_nc++].h = h;
}
static void lay_flush(void) {
    if (lay_enabled() != 1) return;
    u32 h = 2166136261u; /* only layouts that differ from the last one logged */
    for (int i = 0; i < lay_nb; i++) h = (h ^ (u32)(lay_b[i].x * 7 + lay_b[i].y * 131 + lay_b[i].w * 17 + lay_b[i].h)) * 16777619u;
    for (int i = 0; i < lay_nc; i++) h = (h ^ (u32)(lay_c[i].x * 7 + lay_c[i].y * 131 + lay_c[i].w * 17 + lay_c[i].h)) * 16777619u;
    for (int i = 0; i < lay_nt; i++) {
        h = (h ^ (u32)(lay_t[i].x * 7 + lay_t[i].y * 131 + lay_t[i].w)) * 16777619u;
        for (const char *q = lay_t[i].s; *q; q++) h = (h ^ (u8)*q) * 16777619u;
    }
    static u32 last_h;
    if (g_frame % 5 == 0 && h != last_h) {
        last_h = h;
        for (int i = 0; i < lay_nb; i++)
            plat_log("LAY %u B %.1f %.1f %.1f %.1f\n", g_frame, lay_b[i].x, lay_b[i].y, lay_b[i].w, lay_b[i].h);
        for (int i = 0; i < lay_nc; i++)
            plat_log("LAY %u C %.1f %.1f %.1f %.1f\n", g_frame, lay_c[i].x, lay_c[i].y, lay_c[i].w, lay_c[i].h);
        for (int i = 0; i < lay_nt; i++)
            plat_log("LAY %u T %.1f %.1f %.1f %.1f %s\n", g_frame, lay_t[i].x, lay_t[i].y, lay_t[i].w, lay_t[i].h, lay_t[i].s);
        plat_log("LAY %u S %d %d\n", g_frame, ui_scene(), ui_menu_screen());
    }
    lay_nt = lay_nb = lay_nc = 0;
}

static void text_raw(float x, float y, float sc, const char *s, u32 c) {
    float k;
    const NFont *f = nfont_for(sc, &k);
    if (f) {
        if (c != C_DEEP) lay_text(x, y, nfont_w(f, s, k), (f->base - f->cap_top + 1) * k, s);
        nfont_draw(f, x, y, k, s, c, 0);
        return;
    }
    const SoftFont *sf = soft_for(sc, &k);
    if (c != C_DEEP) lay_text(x, y, soft_w(sf, s, k), (sf->ascent - sf->cap_top) * k, s);
    soft_draw(sf, x, y, k, s, c);
}

enum { AL_LEFT, AL_CENTER, AL_RIGHT };

/* text, optionally with the game's dark outline; y is the top of the capitals */
/* Text guard: every panel, tile and row drawn this frame is registered as a box; a line of text is
 * squeezed to fit the smallest box holding its anchor (4 px padding), so no label runs out of its
 * plate whatever the string. Each squeeze is logged once ("text fit"), so a run lists them. */
typedef struct {
    float x, y, w, h;
} Box;
static Box boxes[96];
static int nboxes;
static Box texts[128];
static const char *text_str[128];
static int ntexts;
/* the game's bars drawn this frame (tile): window-font text on one gets the game lettering's navy
 * outline, as its own lettering on bars has (thin text alone did not read on the blue: seen on the Go) */
static Box bars[48];
static u8 bar_lit[48];
static int nbars;
static void boxes_reset(void) { nboxes = 0, ntexts = 0, nbars = 0; }
static int on_bar(float x, float y) {
    for (int i = 0; i < nbars; i++)
        if (x >= bars[i].x && x <= bars[i].x + bars[i].w && y >= bars[i].y && y <= bars[i].y + bars[i].h) return 1 + bar_lit[i];
    return 0;
}
static void box_add(float x, float y, float w, float h) {
    if (nboxes < (int)(sizeof boxes / sizeof boxes[0])) boxes[nboxes++] = (Box){x, y, w, h};
}

static float fit_room(float x, float y, int align) {
    const Box *b = 0;
    Box screen = {0, 0, 480, 272};
    for (int i = 0; i < nboxes; i++) {
        const Box *t = &boxes[i];
        if (x < t->x || x > t->x + t->w || y < t->y || y > t->y + t->h) continue;
        if (!b || t->w * t->h < b->w * b->h) b = t;
    }
    if (!b) b = &screen;
    const float pad = b == &screen ? 8 : 10; /* the same inner margin as text starts with on the left */
    float l = x - b->x - pad, r = b->x + b->w - pad - x;
    return align == AL_LEFT ? r : align == AL_RIGHT ? l : 2 * (l < r ? l : r);
}

static void log_fit(const char *s, float k) {
    static u32 seen[64];
    static int n;
    u32 h = 2166136261u;
    for (const char *p = s; *p; p++) h = (h ^ (u8)*p) * 16777619u;
    for (int i = 0; i < n; i++)
        if (seen[i] == h) return;
    if (n < 64) seen[n++] = h;
    plat_log("text fit: \"%s\" squeezed to %.0f%% (scene %d screen %d)\n", s, k * 100, ui_scene(), ui_menu_screen());
}

/* Line guard: every line of text drawn this frame keeps its rectangle (cap height plus a little);
 * one that crosses an earlier line is logged once ("text overlap"), so a run lists every screen
 * where lines run into each other. */
static void text_rect_check(float x, float y, float w, float h, const char *s) {
    for (int i = 0; i < ntexts; i++) {
        const Box *t = &texts[i];
        if (x < t->x + t->w && t->x < x + w && y < t->y + t->h && t->y < y + h && strcmp(s, text_str[i])) {
            static u32 seen[64];
            static int n;
            u32 hsh = 2166136261u;
            for (const char *p = s; *p; p++) hsh = (hsh ^ (u8)*p) * 16777619u;
            for (const char *p = text_str[i]; *p; p++) hsh = (hsh ^ (u8)*p) * 16777619u;
            int k = 0;
            while (k < n && seen[k] != hsh) k++;
            if (k == n && n < 64) {
                seen[n++] = hsh;
                plat_log("text overlap: \"%s\" and \"%s\" (scene %d screen %d)\n", s, text_str[i], ui_scene(), ui_menu_screen());
            }
        }
    }
    if (ntexts < 128) texts[ntexts] = (Box){x, y, w, h}, text_str[ntexts++] = s;
}

static void text(float x, float y, float sc, const char *s, u32 c, int align, int outline) {
    float room = fit_room(x, y + 3, align);
    float w0 = text_w(s, sc);
    float saved_k = fit_k;
    int saved_small = small_fit;
    float k0;
    const NFont *f0 = nfont_for(sc, &k0);
    if (w0 > room && room > 4 && f0 == &nf_mid && nf_small.ok) { /* the smaller window font, at its own pixels */
        float h0 = text_cap_h(sc);
        small_fit = 1;
        w0 = text_w(s, sc);
        y += (int)(h0 - text_cap_h(sc) + 1) / 2; /* the same centre line */
    }
    if (w0 > room && room > 4) {
        fit_k *= room / w0;
        log_fit(s, room / w0);
        y += (1 - room / w0) * 3;
    }
    float w = text_w(s, sc);
    if (align == AL_CENTER) x -= w / 2;
    else if (align == AL_RIGHT) x -= w;
    x = (float)(int)x, y = (float)(int)y;
    if (s[0] && strcmp(s, " ")) text_rect_check(x, y, w, (sc >= 2 ? 12 : sc > 1.2f ? 11 : 9) * (sc >= 3 ? 1.5f : 1) * fit_k + 1, s);
    float k;
    const NFont *f = nfont_for(sc, &k);
    if (f && f->bpp == 2) { /* marioFont carries its own outline */
        lay_text(x, y, nfont_w(f, s, k), (f->base - f->cap_top + 1) * k, s);
        nfont_draw(f, x, y, k, s, c, 0);
        fit_k = saved_k, small_fit = saved_small;
        return;
    }
    int bar = c != C_DEEP ? on_bar(x + 2, y + 4) : 0;
    if (!outline && bar) outline = 1;
    if (bar == 2 && c == C_DIM) c = C_WHT; /* the light rim's blue on the lit (light-blue) bar was all outline */
    if (outline) {
        float o = sc >= 2 ? 2 : 1;
        static const signed char d[8][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
        for (int kk = 0; kk < 8; kk++) text_raw(x + d[kk][0] * o, y + d[kk][1] * o, sc, s, C_DEEP);
    }
    text_raw(x, y, sc, s, c);
    fit_k = saved_k, small_fit = saved_small;
}

/* A running clock, right-aligned at xr: every digit in a cell of the widest digit's width (each centred
 * in it), the other characters at their own. The title font's digits differ in width (its 1 is narrow),
 * so a clock drawn as one line of text shifted left and right as its digits changed (the player's
 * report of 25.11). Only the title font (it carries its own outline); other fonts as text() draws them. */
static void text_clock(float xr, float y, float sc, const char *s, u32 c) {
    float k;
    const NFont *f = nfont_for(sc, &k);
    if (!f || f->bpp != 2) {
        text(xr, y, sc, s, c, AL_RIGHT, 1);
        return;
    }
    char one[2] = {0, 0};
    float dw = 0, total = 0;
    for (one[0] = '0'; one[0] <= '9'; one[0]++) {
        float w = nfont_w(f, one, k);
        if (w > dw) dw = w;
    }
    for (const char *q = s; *q; q++) one[0] = *q, total += *q >= '0' && *q <= '9' ? dw : nfont_w(f, one, k);
    float x = (float)(int)(xr - total);
    y = (float)(int)y;
    lay_text(x, y, total, (f->base - f->cap_top + 1) * k, s);
    for (const char *q = s; *q; q++) {
        one[0] = *q;
        float w = nfont_w(f, one, k), cell = *q >= '0' && *q <= '9' ? dw : w;
        nfont_draw(f, (float)(int)(x + (cell - w) / 2), y, k, one, c, 0);
        x += cell;
    }
}

/* a paragraph: n lines at y, pitch apart, all in one window font: the smaller one for every line when
 * any is wider than room (line by line, the long ones came out smaller than their neighbours) */
static void text_lines_al(float x, float y, float pitch, const char *const *ln, int n, float room, u32 c, int align) {
    float wmax = 0;
    for (int i = 0; i < n; i++) {
        float w = text_w(ln[i], 1);
        if (w > wmax) wmax = w;
    }
    int saved = small_fit;
    if (wmax > room && nf_small.ok) small_fit = 1;
    for (int i = 0; i < n; i++)
        if (ln[i][0]) text(x, y + i * pitch, 1, ln[i], c, align, 0);
    small_fit = saved;
}
static void text_lines(float x, float y, float pitch, const char *const *ln, int n, float room, u32 c) {
    text_lines_al(x, y, pitch, ln, n, room, c, AL_LEFT);
}

/* text squeezed to fit maxw when it would be wider */
static void text_fit(float x, float y, float sc, const char *s, u32 c, int align, int outline, float maxw) {
    float w = text_w(s, sc), k0;
    if (w > maxw && nfont_for(sc, &k0) == &nf_mid && nf_small.ok) { /* the smaller window font first */
        float h0 = text_cap_h(sc);
        small_fit = 1;
        w = text_w(s, sc);
        y += (int)(h0 - text_cap_h(sc) + 1) / 2;
    }
    if (w > maxw && w > 0) fit_k = maxw / w;
    text(x, y + (1 - fit_k) * 3, sc, s, c, align, outline);
    fit_k = 1, small_fit = 0;
}

/* --- template: the game's own menu art (ui_skin.c) where it has the piece ----------------------- */

#include "ui_skin.c"

/* Every piece of the game's art the look layer draws, by name. They are read while the game shows
 * its boot logos (its own load), one piece a frame (skin_preload_step); a piece a screen needs before
 * that is read on the spot. */
typedef struct {
    const char *arc, *stem, *pal; /* archive; cell bank stem or NSCR; palette */
    int cell;                     /* the cell; -1: a BG screen */
    int up;                       /* drawn larger than 1x: keep a 2x copy */
    const char *ncgr;             /* BG screens: their characters, and the part of the screen taken */
    short sx, sy, w, h;
    short pal_add;                /* BG screens: drawn with the palette this many rows on (another state) */
} SkinPiece;
enum {
    P_BG, P_ARROW, P_BAR0, P_BAR1, P_BAR2,
    P_T_CHAR, P_T_KART, P_T_MODE, P_T_CLASS, P_T_CUP, P_T_STAGE,
    P_MODE0,               /* the mode bars: 0 Grand Prix off, 1 lit, ... 9 Missions lit */
    P_CC0 = P_MODE0 + 10,  /* the class's big label: 50cc, 100cc, 150cc, 150cc mirror */
    P_WREATH = P_CC0 + 4,  /* the laurel around it, in three rows */
    P_CLASS4 = P_WREATH + 3, /* the class bars two by two (Mirror open): per class off, lit */
    P_CLASS3 = P_CLASS4 + 8, /* the class bars in a column: per class off, lit */
    P_FACE0 = P_CLASS3 + 6,  /* the characters' faces by character id (Main2D's: the select screen's own carry a
                              * badge in their corner tile, which the game paints over) */
    P_FRAME = P_FACE0 + 12,  /* their frame: off, lit, lit with the cursor's corners */
    P_NAME0 = P_FRAME + 3,   /* the characters' names in gold, menu order */
    P_KPANEL = P_NAME0 + 12, /* the kart select's panel: name field and six stat slots */
    P_KARROW,                /* its arrows: left, right */
    P_CUPPANEL = P_KARROW + 2, /* the cup screen's course panel (four slots and the picture's frame) */
    P_CUPNAME,               /* the cups' names in green, Mushroom .. Lightning */
    P_CUPICON = P_CUPNAME + 8, /* the cups' icons, then "?" */
    P_CUPBTN = P_CUPICON + 9,  /* the round button: locked, open, lit, its shadow */
    P_CUPROW = P_CUPBTN + 4,   /* the row panels: Nitro's (cut at the left), Retro's (cut at the right); their labels */
    P_LVBOX = P_CUPROW + 4,    /* mission levels' boxes: open, lit, locked */
    P_LVNAME = P_LVBOX + 3,    /* "LEVEL 1".."LEVEL 7"; then the locked "LEVEL 2".."LEVEL 6" */
    P_LVRANK = P_LVNAME + 12,  /* "RANK:", "RANK *", "RANK **", "RANK ***" */
    P_MSBOX = P_LVRANK + 4,    /* the mission grid's boxes: open, lit, locked (the boss before it opens) */
    P_T_RULES = P_MSBOX + 3,   /* "GAME SETTINGS" */
    P_RARROW,                  /* the rules' arrows: blue left, right; lit (yellow) left, right */
    P_OKBTN = P_RARROW + 4,    /* the rules' small button: off, lit */
    P_BATTLE = P_OKBTN + 2,    /* the battle bars: balloon off, lit; shine off, lit */
    P_ARENA = P_BATTLE + 4,    /* the arena bars, per arena off, lit (Nintendo DS .. Pipe Plaza) */
    P_MAIN = P_ARENA + 12,     /* the main menu: SINGLE PLAYER off, lit; RECORDS off, lit; OPTIONS off, lit;
                                * MULTIPLAYER off, lit (P_MAIN + 6, 7) */
    P_RECLAB = P_MAIN + 8,     /* the records menu's lettering: GRAND PRIX, TIME TRIALS */
    P_PAUSE = P_RECLAB + 2,    /* the race's "PAUSE" */
    P_PILL,                    /* the race's choice pill (blue) */
    P_PILL_LIT,                /* the same pill light (a dialog's lit answer) */
    P_TTBAR,                   /* the time trials menu's bar: off, lit; its TIME TRIALS lettering */
    P_RECARR = P_TTBAR + 3,    /* the records tables: page arrows left, right */
    P_RECPL = P_RECARR + 2,    /* places: 1st (the big one), 2nd .. 5th (was P_RECARR + 1: the right arrow drew as "1st") */
    P_RECBL = P_RECPL + 5,     /* BEST LAP */
    P_RECCLS,                  /* the classes: 50cc, 100cc, 150cc, 150cc mirror */
    P_HUDFRAME = P_RECCLS + 4, /* the race's item frame (its top screen's white square) */
    P_SGFACE,                  /* Shy Guy (the menus have no model of him): his face as the select screen's (40 px) */
    P_SGHEAD,                  /* his head as the race map's (32 px) */
    P_SGKART,                  /* his kart: the records' standard kart icon in his colours (Kart_icon_o_C's row 12) */
    P_KART0,                   /* the Records' kart icons by kart id (character id * 3 + 0..2), 1x only */
    P_N = P_KART0 + 36
};
#define MENU_ARC "data/Scene/Menu"
#define CELL(arc, stem, pal, cell, up) {arc, stem, pal, cell, up}
#define MENU_CELL(stem, cell, up) {MENU_ARC, stem, stem "_o.NCLR", cell, up}
static const SkinPiece pieces[P_N] = {
    [P_BG] = {"data/GeneralMenu", "back_screen_s_bg_00.NSCR", "back_screen_s_b_00.NCLR", -1, 0, "back_screen_s_b_00.NCGR", 0, 0, 256, 192},
    [P_ARROW] = {"data/GeneralMenu", "select_return_s_bg_00.NSCR", "select_return_s_b_00.NCLR", -1, 0, "select_return_s_b_00.NCGR", 2, 165, 34, 21},
    [P_BAR0] = CELL("data/Scene/Option", "Option_top_menu_s", "Option_top_menu_s_o.NCLR", 0, 1),
    [P_BAR1] = CELL("data/Scene/Option", "Option_top_menu_s", "Option_top_menu_s_o.NCLR", 1, 1),
    [P_BAR2] = CELL("data/Scene/Option", "Option_top_menu_s", "Option_top_menu_s_o.NCLR", 2, 1),
    [P_T_CHAR] = CELL("data/CharacterKartSelect", "select_character_gp_title_m", "select_character_gp_m_o.NCLR", 0, 1),
    [P_T_KART] = CELL("data/CharacterKartSelect", "select_character_gp_title_m", "select_character_gp_m_o.NCLR", 1, 1),
    [P_T_MODE] = MENU_CELL("common/single_play_select_mode_m", 0, 1),
    [P_T_CLASS] = MENU_CELL("gp/select_engine_m", 0, 1),
    [P_T_CUP] = MENU_CELL("common/select_cup_m", 0, 1),
    [P_T_STAGE] = MENU_CELL("mg/select_battle_stage_m", 0, 1),
#define MODE_BAR(i) [P_MODE0 + (i)] = MENU_CELL("common/single_play_select_mode_s", (i), 1)
    MODE_BAR(0), MODE_BAR(1), MODE_BAR(2), MODE_BAR(3), MODE_BAR(4), MODE_BAR(5), MODE_BAR(6), MODE_BAR(7), MODE_BAR(8), MODE_BAR(9),
    [P_CC0] = MENU_CELL("gp/select_engine_m", 1, 1), [P_CC0 + 1] = MENU_CELL("gp/select_engine_m", 2, 1),
    [P_CC0 + 2] = MENU_CELL("gp/select_engine_m", 3, 1), [P_CC0 + 3] = MENU_CELL("gp/select_engine_m", 4, 1),
    [P_WREATH] = MENU_CELL("gp/select_engine_m", 5, 1), [P_WREATH + 1] = MENU_CELL("gp/select_engine_m", 6, 1),
    [P_WREATH + 2] = MENU_CELL("gp/select_engine_m", 7, 1),
    /* select_engine_s: per class off, lit, shadow; 0-11 the 136-wide two by two, 12-20 the 200-wide column */
#define CLASS4(i) [P_CLASS4 + 2 * (i)] = MENU_CELL("gp/select_engine_s", 3 * (i), 0), [P_CLASS4 + 2 * (i) + 1] = MENU_CELL("gp/select_engine_s", 3 * (i) + 1, 0)
#define CLASS3(i) [P_CLASS3 + 2 * (i)] = MENU_CELL("gp/select_engine_s", 12 + 3 * (i), 0), [P_CLASS3 + 2 * (i) + 1] = MENU_CELL("gp/select_engine_s", 13 + 3 * (i), 0)
    CLASS4(0), CLASS4(1), CLASS4(2), CLASS4(3), CLASS3(0), CLASS3(1), CLASS3(2),
#define CKS "data/CharacterKartSelect"
#define FACE(i) [P_FACE0 + (i)] = CELL("data/Main2D", "player_character_L", "player_character_L_o.NCLR", (i), 1), \
                [P_NAME0 + (i)] = CELL(CKS, "select_character_gp_name_m", "select_character_gp_m_o.NCLR", (i), 1)
    FACE(0), FACE(1), FACE(2), FACE(3), FACE(4), FACE(5), FACE(6), FACE(7), FACE(8), FACE(9), FACE(10), FACE(11),
    [P_FRAME] = CELL(CKS, "select_character_s", "select_character_s_o.NCLR", 12, 1),
    [P_FRAME + 1] = CELL(CKS, "select_character_s", "select_character_s_o.NCLR", 13, 1),
    [P_FRAME + 2] = CELL(CKS, "select_character_s", "select_character_s_o.NCLR", 14, 1),
    [P_KPANEL] = {CKS, "select_kart_s.NSCR", "select_kart_s_b.NCLR", -1, 0, "select_kart_s_b.NCGR", 0, 3, 256, 162},
    [P_KARROW] = CELL(CKS, "select_kart_s", "select_kart_s_o.NCLR", 0, 0),
    [P_KARROW + 1] = CELL(CKS, "select_kart_s", "select_kart_s_o.NCLR", 1, 0),
    [P_CUPPANEL] = {MENU_ARC, "common/select_cup_m.NSCR", "common/select_cup_m_b.NCLR", -1, 0, "common/select_cup_m_b.NCGR", 0, 42, 256, 140},
#define CUPN(i) [P_CUPNAME + (i)] = {MENU_ARC, "common/select_cup_name_m", "common/select_cup_m_o.NCLR", (i), 0}
    CUPN(0), CUPN(1), CUPN(2), CUPN(3), CUPN(4), CUPN(5), CUPN(6), CUPN(7),
#define CUPS(p, i) [p] = MENU_CELL("common/select_cup_s", (i), 0)
    CUPS(P_CUPICON, 0), CUPS(P_CUPICON + 1, 1), CUPS(P_CUPICON + 2, 2), CUPS(P_CUPICON + 3, 3), CUPS(P_CUPICON + 4, 4),
    CUPS(P_CUPICON + 5, 5), CUPS(P_CUPICON + 6, 6), CUPS(P_CUPICON + 7, 7), CUPS(P_CUPICON + 8, 8),
    CUPS(P_CUPBTN, 9), CUPS(P_CUPBTN + 1, 10), CUPS(P_CUPBTN + 2, 11), CUPS(P_CUPBTN + 3, 12),
    CUPS(P_CUPROW, 15), CUPS(P_CUPROW + 1, 16), CUPS(P_CUPROW + 2, 13), CUPS(P_CUPROW + 3, 14),
#define LV(p, i) [p] = {MENU_ARC, "mr/Mission_run_LVsel_s", "mr/Mission_run_LVsel_s_o.NCLR", (i), 1}
    LV(P_LVBOX, 19), LV(P_LVBOX + 1, 1), LV(P_LVBOX + 2, 20),
    LV(P_LVNAME, 2), LV(P_LVNAME + 1, 3), LV(P_LVNAME + 2, 4), LV(P_LVNAME + 3, 5), LV(P_LVNAME + 4, 6), LV(P_LVNAME + 5, 7),
    LV(P_LVNAME + 6, 8), LV(P_LVNAME + 7, 9), LV(P_LVNAME + 8, 10), LV(P_LVNAME + 9, 11), LV(P_LVNAME + 10, 12), LV(P_LVNAME + 11, 13),
    LV(P_LVRANK, 14), LV(P_LVRANK + 1, 15), LV(P_LVRANK + 2, 16), LV(P_LVRANK + 3, 17),
#define MS(p, i) [p] = {MENU_ARC, "mr/Mission_run_MSsel_s", "mr/Mission_run_MSsel_s_o.NCLR", (i), 1}
    MS(P_MSBOX, 10), MS(P_MSBOX + 1, 1), MS(P_MSBOX + 2, 12),
    [P_T_RULES] = CELL(CKS, "select_menu_etc_title_m", "select_character_gp_m_o.NCLR", 2, 1),
#define RR(p, i) [p] = MENU_CELL("common/select_race_rule_s", (i), 0)
    RR(P_RARROW, 14), RR(P_RARROW + 1, 15), RR(P_RARROW + 2, 0), RR(P_RARROW + 3, 1), RR(P_OKBTN, 11), RR(P_OKBTN + 1, 12),
#define GAME(p, i) [p] = MENU_CELL("common/select_game_s", (i), 1)
    GAME(P_BATTLE, 2), GAME(P_BATTLE + 1, 3), GAME(P_BATTLE + 2, 4), GAME(P_BATTLE + 3, 5),
#define ARENA(i) [P_ARENA + (i)] = MENU_CELL("mg/select_battle_stage_s", (i), 1)
    ARENA(0), ARENA(1), ARENA(2), ARENA(3), ARENA(4), ARENA(5), ARENA(6), ARENA(7), ARENA(8), ARENA(9), ARENA(10), ARENA(11),
#define TITLE_S(p, i) [p] = CELL("data/Scene/Title", "title_s", "title_s_o.NCLR", (i), 0)
    TITLE_S(P_MAIN, 3), TITLE_S(P_MAIN + 1, 4), TITLE_S(P_MAIN + 2, 10), TITLE_S(P_MAIN + 3, 11), TITLE_S(P_MAIN + 4, 12), TITLE_S(P_MAIN + 5, 13),
    TITLE_S(P_MAIN + 6, 5), TITLE_S(P_MAIN + 7, 6),
    [P_RECLAB] = CELL("data/Scene/Record", "Record_top_menu_s", "Record_top_menu_s_o.NCLR", 3, 1),
    [P_RECLAB + 1] = CELL("data/Scene/Record", "Record_top_menu_s", "Record_top_menu_s_o.NCLR", 4, 1),
    [P_PAUSE] = {"data/Scene/Race", "race_m_pause.NSCR", "race_m_b.NCLR", -1, 1, "race_m_b.NCGR", 90, 86, 75, 22},
    [P_PILL] = {"data/Scene/Race", "choises_s_1.NSCR", "choises_s_b.NCLR", -1, 1, "choises_s_b.NCGR", 8, 85, 240, 22, 1},
    [P_PILL_LIT] = {"data/Scene/Race", "choises_s_1.NSCR", "choises_s_b.NCLR", -1, 1, "choises_s_b.NCGR", 8, 85, 240, 22, 0},
    [P_TTBAR] = MENU_CELL("ta/TimeAttack_top_menu_s", 0, 1), [P_TTBAR + 1] = MENU_CELL("ta/TimeAttack_top_menu_s", 1, 1),
    [P_TTBAR + 2] = MENU_CELL("ta/TimeAttack_top_menu_s", 3, 1),
#define REC(p, stem, i, up) [p] = {"data/Scene/Record", stem, stem "_o.NCLR", (i), up}
    REC(P_RECARR, "Record_T_att_s", 0, 0), REC(P_RECARR + 1, "Record_T_att_s", 1, 0),
    REC(P_RECPL, "Record_T_att_m", 0, 0), REC(P_RECPL + 1, "Record_T_att_s", 2, 1), REC(P_RECPL + 2, "Record_T_att_s", 3, 1),
    REC(P_RECPL + 3, "Record_T_att_s", 4, 1), REC(P_RECPL + 4, "Record_T_att_s", 5, 1), REC(P_RECBL, "Record_T_att_m", 2, 1),
    REC(P_RECCLS, "Record_Gpx_s", 7, 1), REC(P_RECCLS + 1, "Record_Gpx_s", 8, 1), REC(P_RECCLS + 2, "Record_Gpx_s", 9, 1),
    REC(P_RECCLS + 3, "Record_Gpx_s", 10, 1),
    [P_HUDFRAME] = CELL("data/Scene/Race", "race_m", "race_m_o.NCLR", 8, 1),
    [P_SGFACE] = CELL("data/Main2D", "player_character_L", "player_character_L_o.NCLR", 12, 1),
    [P_SGHEAD] = CELL("data/Main2D", "player_character_M", "player_character_M_o.NCLR", 12, 1),
    [P_SGKART] = {"data/Scene/Record", "Kart_icon_o_all", "Kart_icon_o_C.NCLR", 0, 1, 0, 0, 0, 0, 0, 12},
#define KI(i) [P_KART0 + (i)] = CELL("data/Scene/Record", "Kart_icon_o_all", "Kart_icon_o_A.NCLR", (i), 0)
    KI(0), KI(1), KI(2), KI(3), KI(4), KI(5), KI(6), KI(7), KI(8), KI(9), KI(10), KI(11),
    KI(12), KI(13), KI(14), KI(15), KI(16), KI(17), KI(18), KI(19), KI(20), KI(21), KI(22), KI(23),
    KI(24), KI(25), KI(26), KI(27), KI(28), KI(29), KI(30), KI(31), KI(32), KI(33), KI(34), KI(35),
};
/* a character id (the game's: 0 Mario, 1 Donkey Kong, ...) to its place in the menus' art */
static const signed char char_menu[13] = {0, 5, 4, 7, 2, 6, 3, 1, 9, 8, 10, 11, -1};
static SkinCell piece_cell[P_N];
static u8 piece_read[P_N];
static SkinArc piece_arc;
static const char *piece_arc_name;
static u32 skin_us; /* time spent reading and composing */

static void piece_load(int i) {
    const SkinPiece *p = &pieces[i];
    piece_read[i] = 1;
    if (!p->arc) return;
    u32 t0 = sceKernelGetSystemTimeLow();
    if (piece_arc_name != p->arc) {
        if (piece_arc_name) skin_close(&piece_arc);
        piece_arc_name = skin_open(&piece_arc, p->arc) ? p->arc : 0;
        plat_log("skin: %s opened in %u us\n", p->arc, (unsigned)(sceKernelGetSystemTimeLow() - t0));
    }
    if (piece_arc_name) {
        SkinCell *c = &piece_cell[i];
        if (p->cell >= 0) skin_cell(c, &piece_arc, p->stem, p->pal, p->cell, p->pal_add, p->up); /* (pal_add: Shy Guy's kart colours) */
        else skin_screen(c, &piece_arc, p->stem, p->ncgr, p->pal, p->sx, p->sy, p->w, p->h, p->up, p->pal_add);
    }
    skin_us += sceKernelGetSystemTimeLow() - t0;
}

static int skin_preloaded; /* every piece read (skin_preload_step) */
static const SkinCell *piece(int i) {
    if (!piece_read[i]) {
        if (ui_scene() == 2) { /* never a file read in a race: the screen draws its own fallback */
            static u8 said[P_N];
            if (!said[i]) said[i] = 1, plat_log("skin: piece %d not kept for the race, drawn without it (frame %u)\n", i, (unsigned)g_frame);
            return 0;
        }
        plat_log("skin: piece %d read late, at its first use (scene %d, frame %u)\n", i, ui_scene(), (unsigned)g_frame);
        piece_load(i);
    }
    return piece_cell[i].px ? &piece_cell[i] : 0;
}

/* While the game loads behind its boot logos (and on, through the title and the first-run card, if
 * the logos end first): pieces grouped by archive, so each archive is opened once, for up to 25 ms a
 * frame on the logos (a still picture: ~70 frames on the Go for all of it) and 6 ms after, at least
 * one; the archive is let go at the end. Every piece is read before any screen that draws it, so no
 * archive is opened at a scene's start or on a first visit. */
static void spark_load(void);
static int preload_next, preload_order[P_N], preload_ordered;
static void skin_preload_step(void) {
    int *order = preload_order;
    if (skin_preloaded) return;
    if (!preload_ordered) { /* the pieces of the first archive named, then the next archive's, ... */
        preload_ordered = 1;
        int n = 0;
        for (int i = 0; i < P_N; i++) {
            if (!pieces[i].arc) continue;
            int seen = 0;
            for (int j = 0; j < i && !seen; j++) seen = pieces[j].arc == pieces[i].arc;
            if (seen) continue;
            for (int j = i; j < P_N; j++)
                if (pieces[j].arc == pieces[i].arc) order[n++] = j;
        }
        for (int i = 0; i < P_N; i++)
            if (!pieces[i].arc) order[n++] = i;
    }
    int sc = ui_scene();
    /* 25 ms a frame while nothing moves (the logos; a screen faded out while the game loads), 2 ms on
     * a live screen (the title, the first-run card, a menu): a frame on the Go must not drop for it */
    u16 m0 = IO16(0x6C), m1 = IO16(0x106C);
    int faded = ((m0 >> 14 == 1 || m0 >> 14 == 2) && (m0 & 31) >= 16) || ((m1 >> 14 == 1 || m1 >> 14 == 2) && (m1 & 31) >= 16);
    u32 t0 = sceKernelGetSystemTimeLow(), budget = sc == 9 || faded ? 25000 : 2000;
    int next = preload_next;
    do {
        while (next < P_N && piece_read[order[next]] && (!pieces[order[next]].up || piece_cell[order[next]].px2 || !piece_cell[order[next]].px)) next++;
        if (next < P_N) {
            int i = order[next];
            /* opening an archive is one read the budget cannot split (CharacterKartSelect: 25 ms on the
             * Go): on a live screen only pieces of the archive already open; the next fade opens the next */
            if (budget < 25000 && !piece_read[i] && pieces[i].arc && pieces[i].arc != piece_arc_name) break;
            next++;
            if (!piece_read[i]) piece_load(i);
            else skin_make_up(&piece_cell[i]); /* kept 1x through a race: its 2x copy again, from memory */
        }
    } while (next < P_N && sceKernelGetSystemTimeLow() - t0 < budget);
    preload_next = next;
    if (next < P_N) return;
    skin_preloaded = 1;
    if (piece_arc_name) skin_close(&piece_arc), piece_arc_name = 0;
    if (sc != 2) spark_load(); /* the boost meter's sparks, kept from here on */
    plat_log("skin: all %d pieces in after %u us (2x copies %u us), %u KB held (scene %d, frame %u)\n", P_N, (unsigned)skin_us, (unsigned)skin_up_us,
             (unsigned)(skin_held >> 10), sc, (unsigned)g_frame);
}

/* A race needs the heap (the race's own textures and lists peak there): on race entry only what the
 * race's screens draw stays, 1x where they draw it at 1x (the pause's PAUSE and pills, and the cup
 * result's RANK stars right after the race, keep their 2x copies; bars, the title line, the backdrop and the main menu entries of the quit cover stay 1x);
 * the rest is given back (~2.5 MB) and read again behind the loads after the race. */
static void skin_race_trim(void) {
    static const short keep2x[] = {P_HUDFRAME, P_PAUSE, P_PILL, P_PILL_LIT, P_LVRANK, P_LVRANK + 1, P_LVRANK + 2, P_LVRANK + 3}; /* rank: the cup result right after */
    /* the main menu's eight entries all stay (~20 KB): they are the only pieces of Scene/Title, whose
     * archive read after a race cost 0.4 s on the Go's flash (rc9: pieces 143, 150 read late) */
    static const short keep1x[] = {P_BG, P_ARROW, P_BAR0, P_BAR1, P_BAR2, P_T_MODE, P_MAIN, P_MAIN + 1, P_MAIN + 2, P_MAIN + 3,
                                   P_MAIN + 4, P_MAIN + 5, P_MAIN + 6, P_MAIN + 7};
    for (int i = 0; i < P_N; i++) {
        int k2 = 0, k1 = 0;
        for (int j = 0; j < (int)(sizeof keep2x / sizeof keep2x[0]); j++) k2 |= keep2x[j] == i;
        for (int j = 0; j < (int)(sizeof keep1x / sizeof keep1x[0]); j++) k1 |= keep1x[j] == i;
        if (k2) continue;
        skin_drop(&piece_cell[i], !k1);
        if (!k1) piece_read[i] = 0;
    }
    if (piece_arc_name) skin_close(&piece_arc), piece_arc_name = 0;
    /* back after the race in the order the menus want it: the 2x copies of what was kept (from memory),
     * then the menus' archive (the mode, class, cup and course screens a race returns to), then the rest
     * by archive; the screen fades while the game loads its menus, when the big budget runs */
    int n = 0;
    u8 placed[P_N];
    memset(placed, 0, sizeof placed);
    for (int i = 0; i < P_N; i++)
        if (piece_read[i] && pieces[i].up && !piece_cell[i].px2) preload_order[n++] = i, placed[i] = 1;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < P_N; i++) {
            if (placed[i] || piece_read[i] || !pieces[i].arc || (pieces[i].arc == MENU_ARC) != !pass) continue;
            for (int j = i; j < P_N; j++) /* this archive's pieces together */
                if (!placed[j] && !piece_read[j] && pieces[j].arc == pieces[i].arc) preload_order[n++] = j, placed[j] = 1;
        }
    for (int i = 0; i < P_N; i++) /* whatever is left (read, nothing to redo) */
        if (!placed[i]) preload_order[n++] = i;
    preload_ordered = 1, skin_preloaded = 0, preload_next = 0;
    plat_log("skin: race entry, %u KB held (frame %u)\n", (unsigned)(skin_held >> 10), (unsigned)g_frame);
}

/* a cell stretched to w x h by nine slices: its l, t, r, b texel borders kept at scale k, the rest
 * stretched (the bars' chamfered corners stay the game's shape at any size) */
static void skin_nine(const SkinCell *c, float x, float y, float w, float h, int l, int t, int r, int b, float k, int crop_t, int crop_b) {
    if (!c || !c->px) return;
    float m = skin_bind(c, k), cw = (float)c->cw, ch = (float)(c->h - crop_b);
    float us[4] = {0, (float)l, cw - r, cw}, vs[4] = {(float)crop_t, (float)(crop_t + t), ch - b, ch};
    float xs[4] = {x, x + l * k, x + w - r * k, x + w}, ys[4] = {y, y + t * k, y + h - b * k, y + h};
    SkinV *v = sceGuGetMemory(18 * sizeof(SkinV));
    int n = 0;
    for (int j = 0; j < 3; j++)
        for (int i = 0; i < 3; i++) {
            if (xs[i + 1] <= xs[i] || ys[j + 1] <= ys[j]) continue;
            /* (the outer texels half a texel in, as skin_quad: filtered, the GE reads past the picture's edge) */
            v[n++] = (SkinV){us[i] * m + (i == 0 ? 0.5f : 0), vs[j] * m + (j == 0 ? 0.5f : 0), xs[i], ys[j], 0};
            v[n++] = (SkinV){us[i + 1] * m - (i == 2 ? 0.5f : 0), vs[j + 1] * m - (j == 2 ? 0.5f : 0), xs[i + 1], ys[j + 1], 0};
        }
    sceGuTexFilter(GU_LINEAR, GU_LINEAR); /* the stretched middle */
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, n, 0, v);
    skin_unbind();
    if (!lay_shadow) lay_cell(x, y, w, h);
}

/* the menu bar's art: rows 2..29 drawn (28 rows), its chamfers 11 rows at the top left and 10 at
 * the bottom right, 12 columns either side */
static void skin_nine_rows(const SkinCell *c, float x, float y, float w, float h, float k) { skin_nine(c, x, y, w, h, 12, 11, 12, 10, k, 2, 2); }

/* the game's menu bar at any size: its black outline sits on the box, its chamfers keep their shape;
 * the art's own 2 px margin above and below is cut off */
static int skin_bar(float x, float y, float w, float h, int on, int shadow) {
    const SkinCell *c = piece(on ? P_BAR1 : P_BAR0), *sh = shadow ? piece(P_BAR2) : 0;
    if (!c) return 0;
    float k = h < 30 ? 1 : 1.5f;
    if (sh) lay_shadow = 1, skin_nine_rows(sh, x + 3, y + 3, w, h, k), lay_shadow = 0;
    skin_nine_rows(c, x, y, w, h, k);
    return 1;
}

static void background(void) {
    const SkinCell *bg = piece(P_BG);
    if (bg) {
        /* the DS backdrop at 480 wide (1.875x, the 2D art's soft gradient takes the stretch), its top 272 rows */
        skin_draw(bg, 0, 0, 480, 360);
        return;
    }
    rect(0, 0, 480, 272, C_SKY0);
    for (int y = 0; y < 272; y += 16) /* the menus' soft checker */
        for (int x = (y / 16) & 1 ? 16 : 0; x < 480; x += 32) rect((float)x, (float)y, 16, 16, C_SKY1);
}

/* a title as the game letters its own: gold from top to bottom, a navy outline and a white rim
 * (marioFont at 2x: rim, outline and gold fill drawn in three passes) */
static void title_text(float x, float y, const char *s) {
    float k = 2;
    fonts_load();
    const NFont *f = &nf_title;
    if (!f->ok) {
        text(x, y, 3, s, C_WHT, AL_LEFT, 1);
        return;
    }
    lay_text(x, y, nfont_w(f, s, k), (f->base - f->cap_top + 1) * k, s);
    static const signed char d[8][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    for (int i = 0; i < 8; i++) nfont_draw(f, x + d[i][0] * 2, y + d[i][1] * 2, k, s, C_WHT, C_WHT); /* rim */
    nfont_draw(f, x, y, k, s, C_TNAVY, C_TNAVY);                                                     /* outline */
    /* the fill: glyph value 1 only, white, tinted by a vertical gold gradient */
    int n = (int)strlen(s);
    u32 *cl = (u32 *)(((uintptr_t)sceGuGetMemory(16 * 4 + 16) + 15) & ~(uintptr_t)15);
    memset(cl, 0, 16 * 4);
    cl[1] = C_WHT;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
    sceGuClutLoad(2, cl);
    sceGuTexMode(GU_PSM_T8, 0, 0, 0);
    ge_tex(f->tex, f->tw, f->th, f->tw);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    TCV *v = sceGuGetMemory((u32)(6 * n) * sizeof(TCV));
    float yy = y - f->cap_top * k, gx = x;
    int m = 0;
    for (int i = 0; i < n; i++) {
        int ch = (unsigned char)s[i];
        int g = ch >= 32 && ch <= 128 ? ch - 32 : '?' - 32;
        float u0 = (float)((g % 16) * f->pw + 1), v0 = (float)((g / 16) * f->ph + 1), u1 = u0 + f->cw, v1 = v0 + f->ch;
        float lx = gx + f->left[g] * k, x1 = lx + f->cw * k, y1 = yy + f->ch * k;
        TCV a = {u0, v0, C_GOLD0, lx, yy, 0}, b = {u1, v0, C_GOLD0, x1, yy, 0}, c = {u0, v1, C_GOLD1, lx, y1, 0}, e = {u1, v1, C_GOLD1, x1, y1, 0};
        v[m++] = a, v[m++] = b, v[m++] = c, v[m++] = b, v[m++] = e, v[m++] = c;
        gx += f->adv[g] * k;
    }
    sceGuDrawArray(GU_TRIANGLES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, m, 0, v);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuDisable(GU_TEXTURE_2D);
}

/* the game's own title for a screen, when it has one: our title and subtitle to its cell ("SELECT
 * MODE" for the single player modes, ...); the subtitle it stands for is not drawn again */
typedef struct {
    const char *title, *right; /* 0: any */
    int piece, eats_right;
    short lx, ly, lh; /* the lettering in the cell: its first column, first row and rows (white rim included) */
} TitleArt;
static const TitleArt title_art[] = {
    {"SINGLE PLAYER", 0, P_T_MODE, 0, 11, 6, 25}, {0, "ENGINE CLASS", P_T_CLASS, 1, 4, 6, 25}, {0, "SELECT CUP", P_T_CUP, 1, 24, 6, 25},
    {0, "SELECT ARENA", P_T_STAGE, 1, 5, 6, 25}, {"SELECT DRIVER", 0, P_T_CHAR, 0, 10, 6, 26}, {"SELECT KART", 0, P_T_KART, 0, 13, 6, 25},
    {0, "RULES", P_T_RULES, 1, 4, 0, 16},
};
/* Every screen's title in one place: the lettering's left edge at TITLE_X, its top at TITLE_Y, 25 px
 * high (the game's title cells at 1x; the game centres them on its 256 px screen, each at its own
 * left edge, so they are placed by their lettering, not by the cell), and the game's line under it
 * across the screen at TITLE_LINE_Y whatever the title */
#define TITLE_X 12
#define TITLE_Y 6
#define TITLE_LINE_Y 33

static const TitleArt *title_find(const char *title, const char *right) {
    for (int i = 0; i < (int)(sizeof title_art / sizeof title_art[0]); i++) {
        const TitleArt *t = &title_art[i];
        if (t->title && strcmp(t->title, title)) continue;
        if (t->right && (!right || strcmp(t->right, right))) continue;
        return piece(t->piece) ? t : 0;
    }
    return 0;
}

static char last_title[48], last_right[32]; /* the header passing screens keep */
static void header(const char *title, const char *right) {
    if (title != last_title) snprintf(last_title, sizeof last_title, "%s", title);
    if (right != last_right) snprintf(last_right, sizeof last_right, "%s", right ? right : "");
    const TitleArt *t = title_find(title, right);
    const SkinCell *line = piece(P_T_MODE);
    if (line) { /* the line: the title cell's rows 33..37 across the screen */
        skin_bind(line, 1);
        skin_quad(1, 0, 33, 256, 38, 0, TITLE_LINE_Y, 480, 5);
        skin_unbind();
    } else {
        rect(0, TITLE_LINE_Y, 480, 2, C_TLINE);
    }
    if (t) { /* the game's title cell, its lettering only (rows above the line) */
        const SkinCell *c = piece(t->piece);
        float k = 25.0f / t->lh, rows = t->ly + t->lh;
        float x = TITLE_X - t->lx * k, y = TITLE_Y - t->ly * k;
        float m = skin_bind(c, k);
        skin_quad(m, 0, 0, (float)c->cw, rows, x, y, c->cw * k, rows * k);
        skin_unbind();
        lay_text(TITLE_X, TITLE_Y, 0, 25, title);
        if (t->eats_right) right = 0;
    } else {
        title_text(TITLE_X + 2, TITLE_Y + 2, title); /* its white rim reaches 2 px out */
    }
    if (right) text(468, 12, 1, right, C_WHT, AL_RIGHT, 1);
}

/* button glyphs: the PSP face buttons drawn as their symbols, shoulders and START as pills */
enum { B_CROSS, B_CIRCLE, B_TRIANGLE, B_SQUARE, B_L, B_R, B_LR, B_START, B_SELECT };
static const char *const pill_label[] = {0, 0, 0, 0, "L", "R", "L/R", "START", "SELECT"};

/* the shoulder/START/SELECT pills: their word in the small window font, 6 px either side, 2 px clear above
 * and below its capitals (the 11 px font in a 13 px pill left it no room: seen by the user) */
static float pill_text_w(const char *s) {
    fonts_load();
    return nf_small.ok ? nfont_w(&nf_small, s, 1) : text_w(s, 1);
}
static float button_w(int b) { return b <= B_SQUARE ? 14 : 12 + pill_text_w(pill_label[b]); }

static void button(float x, float cy, int b) {
    if (b > B_SQUARE) {
        float w = button_w(b);
        const NFont *f = &nf_small;
        float ch = f->ok ? (float)(f->base - f->cap_top + 1) : text_cap_h(1), h = ch + 6; /* rim 1 + 2 + caps + 2 + rim 1 */
        float top = (float)(int)(cy - h / 2 + 0.5f);
        rrect(x, top, w, h, 3, RGB(0x7F, 0x8F, 0xCF), RGB(0x7F, 0x8F, 0xCF));
        rrect(x + 1, top + 1, w - 2, h - 2, 3, C_BTN, C_BTN);
        lay_cell(x, top, w, h);
        float ty = top + 3;
        if (f->ok) {
            nfont_draw(f, x + 6, ty, 1, pill_label[b], RGB(0xDF, 0xE6, 0xFF), 0);
            lay_text(x + 6, ty, pill_text_w(pill_label[b]), ch, pill_label[b]);
        } else {
            text_raw(x + 6, ty, 1, pill_label[b], RGB(0xDF, 0xE6, 0xFF));
        }
        return;
    }
    lay_cell(x, cy - 7, 14, 14); /* (align_check: the label beside it centred on it) */
    static const u32 col[4] = {RGB(0x6F, 0xA5, 0xFF), RGB(0xFF, 0x6B, 0x6B), RGB(0x54, 0xE0, 0xA6), RGB(0xFF, 0x8A, 0xD8)};
    float cx = x + 7;
    u32 c = col[b];
    disc(cx, cy, 7, c);
    disc(cx, cy, 5.8f, C_BTN);
    switch (b) {
    case B_CROSS:
        for (int i = -3; i <= 3; i++) {
            rect(cx + i - 0.5f, cy + i - 0.5f, 1.4f, 1.4f, c);
            rect(cx + i - 0.5f, cy - i - 0.5f, 1.4f, 1.4f, c);
        }
        break;
    case B_CIRCLE:
        disc(cx, cy, 3.4f, c);
        disc(cx, cy, 2.1f, C_BTN);
        break;
    case B_TRIANGLE: {
        CV *v = sceGuGetMemory(4 * sizeof(CV));
        v[0] = (CV){c, cx, cy - 3.5f, 0};
        v[1] = (CV){c, cx + 3.5f, cy + 2.5f, 0};
        v[2] = (CV){c, cx - 3.5f, cy + 2.5f, 0};
        v[3] = v[0];
        colored(GU_LINE_STRIP, v, 4);
        break;
    }
    case B_SQUARE: frame_rect(cx - 3, cy - 3, 6.5f, 6.5f, 1.2f, c); break;
    }
}

typedef struct {
    int b;
    const char *label;
} Prompt;

/* footer: prompts right to left from x 470 */
static int ui_swap; /* the player chose ○ to confirm: the prompts swap their glyphs */
static int footer_card; /* 1: a confirm card is up this frame, its footer is the only one (L10) */
static int footer_leave; /* the menus of a group: START leaves it (ui.c leave_keys), said at the strip's left */
static void footer(const Prompt *p, int n) {
    if (footer_card == 1) return; /* the screen's own footer under the card's */
    /* the game's return strip: light grey under a black and a white line, its red return arrow at the left */
    const SkinCell *arrow = piece(P_ARROW);
    rect(0, 252, 480, 2, RGB(0, 0, 0));
    rect(0, 254, 480, 2, C_WHT);
    rect(0, 256, 480, 16, C_STRIP);
    skin_draw(arrow, 6, 255, 25.5f, 15.75f);
    if (footer_leave) { /* (arrows_hint's words start at 40: this goes after them) */
        const float lx = 124;
        button(lx, 264, B_START);
        text_raw(lx + 4 + button_w(B_START), (float)(int)(264 - text_cap_h(1) / 2 + 0.5f), 1, "LEAVE", C_DEEP);
    }
    float x = 470;
    for (int i = n - 1; i >= 0; i--) {
        x -= text_w(p[i].label, 1);
        text_raw(x, (float)(int)(264 - text_cap_h(1) / 2 + 0.5f), 1, p[i].label, C_DEEP); /* its capitals centred on the glyphs' 264 */
        lay_text(x, (float)(int)(264 - text_cap_h(1) / 2 + 0.5f), text_w(p[i].label, 1), text_cap_h(1), p[i].label); /* (navy text is not logged by text_raw) */
        int b = p[i].b;
        if (ui_swap && (b == B_CROSS || b == B_CIRCLE)) b = b == B_CROSS ? B_CIRCLE : B_CROSS;
        x -= 4 + button_w(b);
        button(x, 264, b);
        x -= 12;
    }
}

/* A selectable tile: the game's menu bar stretched to the box (lit: the sky blue bar, which the
 * game's own lit bars are, plus its shadow); the lit one pops toward the viewer with a short ease-out
 * when the selection moves to it. Without the image's art, our drawn tile. */
static void tile(float x, float y, float w, float h, int on) {
    if (on) {
        static float lx, ly;
        static u32 since;
        if (x != lx || y != ly) lx = x, ly = y, since = g_frame;
        u32 t = g_frame - since;
        float g = t < 4 ? 2.4f * t / 4 : t < 7 ? 2.4f - 0.13f * (t - 4) : 2; /* pop: slight overshoot, settle */
        x -= g, y -= g, w += 2 * g, h += 2 * g;
    }
    lay_box(x, y, w, h);
    if (w >= 24 && h >= 12) box_add(x, y, w, h);
    if (nbars < 48) bar_lit[nbars] = (u8)!!on, bars[nbars++] = (Box){x, y, w, h};
    if (skin_bar(x, y, w, h, on, on)) return;
    if (on) {
        rrect(x, y, w, h, 4, C_ON0, C_ON1);
        frame_rect(x, y, w, h, 2, C_YEL);
    } else {
        rrect(x, y, w, h, 4, C_TILE0, C_TILE1);
        frame_rect(x, y, w, h, 1, C_DIM);
    }
}

/* the game's text window: slate blue with a white rim, its corners cut by a pixel */
static void info_box(float x, float y, float w, float h) {
    lay_box(x, y, w, h);
    if (w >= 24 && h >= 12) box_add(x, y, w, h);
    rect(x + 1, y, w - 2, 1, C_EDGE);
    rect(x + 1, y + h - 1, w - 2, 1, C_EDGE);
    rect(x, y + 1, 1, h - 2, C_EDGE);
    rect(x + w - 1, y + 1, 1, h - 2, C_EDGE);
    rect(x + 1, y + 1, w - 2, h - 2, C_PANEL);
}

/* one of the game's mode bars (0 Grand Prix .. 4 Missions) at 1.2x, right-aligned at y (the lit one
 * stays in line, as the game's). 0 without the image's art */
static int mode_bar(int i, int on, float y) {
    const SkinCell *c = piece(P_MODE0 + 2 * i + (on ? 1 : 0));
    if (!c) return 0;
    float k = 1.2f, w = c->cw * k, h = c->h * k, x = 480 - w + 6;
    skin_draw(c, x, y - 2 * k, w, h);
    lay_box(x, y, w, 28 * k);
    return 1;
}

/* the class screen in the game's art: the hovered class's big label in its laurel at the left (the
 * game's top screen), the class bars with their mushrooms at the right (a column of three; two by two
 * with Mirror open). 0 without the image's art */
static int class_art(int n, int cur) {
    if (!piece(P_CLASS3) || !piece(P_WREATH)) return 0;
    float k = 1.25f, cx = n == 4 ? 104 : 132, y = 62;
    for (int r = 0; r < 3; r++) skin_draw(piece(P_WREATH + r), cx - 64 * k, y + r * 32 * k, 128 * k, (r == 2 ? 40 : 32) * k);
    if (cur >= 0 && cur < 4) skin_cell_draw(piece(P_CC0 + cur), cx, y + 54 * k, k);
    for (int i = 0; i < n; i++) {
        const SkinCell *c = piece(n == 4 ? P_CLASS4 + 2 * i + (i == cur) : P_CLASS3 + 2 * i + (i == cur));
        if (!c) continue;
        float x = n == 4 ? 206 + (i & 1) * 138 : 480 - c->cw + 6, yy = n == 4 ? 64 + (i >> 1) * 84 : 36 + i * 70;
        skin_draw(c, x, yy, (float)c->cw, (float)c->h);
        lay_box(x, yy + 16, (float)c->cw, 56);
    }
    return 1;
}

/* a character's face in the game's frame, centred at (cx, cy) at 1.5x (lit: the orange frame with
 * the cursor's corners). 0 without the image's art */
static int driver_tile(float cx, float cy, int id, int on) {
    int m = id == 12 ? 12 : id >= 0 && id < 13 ? char_menu[id] : -1; /* Shy Guy: his own face piece */
    const SkinCell *f = piece(P_FRAME + (on ? 2 : 0)), *c = m < 0 ? 0 : id == 12 ? piece(P_SGFACE) : piece(P_FACE0 + id); /* (P_FACE0 + 12 is the frame) */
    if (!f || !c) return 0;
    float k = 1.5f;
    skin_cell_draw(f, cx, cy, k);
    float fk = k * 32 / 40; /* Main2D's 40 px face in the frame's 32 px window */
    skin_draw(c, cx - c->cw * fk / 2, cy - c->h * fk / 2, c->cw * fk, c->h * fk);
    lay_box(cx - 30, cy - 30, 60, 60);
    return 1;
}

/* a character's name as the game letters it (gold), its left edge at x, centred on y; 0 if none */
static int driver_name(float x, float y, int id) {
    int m = id >= 0 && id < 13 ? char_menu[id] : -1;
    const SkinCell *c = m >= 0 ? piece(P_NAME0 + m) : 0;
    if (!c) return 0;
    float k = 1.25f;
    skin_draw(c, x, y - c->h * k / 2, c->cw * k, c->h * k);
    return 1;
}

/* The kart select's panel as the game's, its top left at (x, y) at 1x: the kart's name in the field
 * between the arrows, six stats as the game's slanted slots (yellow-green the value, light blue the
 * rest; against the character's standard kart, green what this one adds, slate what it lacks), our
 * labels in the white column. v and ref 0..100. 0 without the image's art */
static int kart_panel(float x, float y, const char *name, const char *const label[6], const int v[6], const int ref[6]) {
    const SkinCell *p = piece(P_KPANEL);
    if (!p) return 0;
    for (int i = 0; i < 6; i++) { /* the slots (texels 116..240, 6 rows from 41 + 16 i), under the panel */
        float sy = y + 40 + 16 * i, x0 = x + 116, len = 124;
        int lo = v[i] < ref[i] ? v[i] : ref[i];
        rect(x0, sy, len, 7, RGB(0xA5, 0xBD, 0xDE));
        rect(x0, sy, len * lo / 100, 7, RGB(0xDE, 0xFF, 0x00));
        if (v[i] > ref[i]) rect(x0 + len * ref[i] / 100, sy, len * (v[i] - ref[i]) / 100, 7, RGB(0x5E, 0xE0, 0x7A));
        if (v[i] < ref[i]) rect(x0 + len * v[i] / 100, sy, len * (ref[i] - v[i]) / 100, 7, RGB(0x55, 0x62, 0x8F));
        rect(x0 + len * v[i] / 100 - 1, sy, 2, 7, RGB(0x8C, 0x9C, 0x00)); /* the value's end mark */
    }
    skin_draw(p, x, y, (float)p->cw, (float)p->h);
    lay_box(x, y, (float)p->cw, (float)p->h);
    for (int i = 0; i < 6; i++) text(x + 8, y + 38 + 16 * i, 1, label[i], C_DEEP, AL_LEFT, 0);
    /* the name field: texels 36..212, rows 9..28; the arrows either side */
    if (name) text_fit(x + 124, y + 13, 1.5f, name, RGB(0x00, 0x94, 0xFF), AL_CENTER, 0, 160);
    skin_cell_draw(piece(P_KARROW), x + 24, y + 19, 1);
    skin_cell_draw(piece(P_KARROW + 1), x + 224, y + 19, 1);
    return 1;
}

/* one of the kart panel's slanted stat slots as a bar of its own (the driver screen's WEIGHT): the
 * panel's texels 112..246 x 36..52 at 1x with its top left at (x, y), the value (0..100) in the
 * game's yellow-green under its slot window; 0 without the art */
static int weight_slot(float x, float y, int v) {
    const SkinCell *p = piece(P_KPANEL);
    if (!p) return 0;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    float x0 = x + 4, len = 124; /* the slot: texels 116..240, rows 41..48 of the panel */
    rect(x0, y + 5, len, 7, RGB(0xA5, 0xBD, 0xDE));
    rect(x0, y + 5, len * v / 100, 7, RGB(0xDE, 0xFF, 0x00));
    rect(x0 + len * v / 100 - 1, y + 5, 2, 7, RGB(0x8C, 0x9C, 0x00));
    float m = skin_bind(p, 1);
    skin_quad(m, 112, 36, 246, 52, x, y, 134, 16);
    skin_unbind();
    lay_cell(x, y, 134, 16);
    return 1;
}

/* the course picture's frame as the cup screen's (its panel's recessed window: dark rim, black line,
 * the chamfered lower left corner, the light edge right and below; panel texels 177..253 x 20..131),
 * nine-sliced around a picture at (x, y, w, h): corners at 1x, the window stretched under the
 * picture. 0 without the art */
static int pic_frame(float x, float y, float w, float h) {
    const SkinCell *c = piece(P_CUPPANEL);
    if (!c) return 0;
    const float u0 = 177, v0 = 20, u1 = 254, v1 = 132, l = 9, t = 4, r = 4, b = 7; /* texels */
    float X = x - 4, Y = y - 4, W = w + 8, H = h + 7; /* the window 4 px round the picture (3 below, then the light edge) */
    float us[4] = {u0, u0 + l, u1 - r, u1}, vs[4] = {v0, v0 + t, v1 - b, v1};
    float xs[4] = {X, X + l, X + W - r, X + W}, ys[4] = {Y, Y + t, Y + H - b, Y + H};
    float m = skin_bind(c, 1);
    for (int j = 0; j < 3; j++)
        for (int i = 0; i < 3; i++)
            if (xs[i + 1] > xs[i] && ys[j + 1] > ys[j]) skin_quad(m, us[i], vs[j], us[i + 1], vs[j + 1], xs[i], ys[j], xs[i + 1] - xs[i], ys[j + 1] - ys[j]);
    skin_unbind();
    lay_cell(X, Y, W, H);
    return 1;
}

/* The cup screen in the game's art. Left: its course panel at (0, 40), the hovered cup's name in
 * green on top, the four courses in the cyan slots (blue lettering in a white outline, as the game's),
 * the picture's frame at the right (cup_pic_frame gives it). Right: the Nitro and Retro rows as its
 * panels with round buttons (the hovered one's gold ring), a cup's icon or "?" while it is locked.
 * 0 without the image's art */
static const float cup_pic_frame[4] = {180, 62, 70, 90}; /* x, y, w, h on screen */
static int cup_art(int cur, const int open[8], const char *const course[4]) {
    const SkinCell *panel = piece(P_CUPPANEL);
    if (!panel || !piece(P_CUPROW) || !piece(P_CUPBTN)) return 0;
    skin_draw(panel, 0, 40, (float)panel->cw, (float)panel->h);
    lay_box(0, 40, (float)panel->cw, (float)panel->h);
    if (cur >= 0 && cur < 8) {
        if (open[cur]) skin_cell_draw(piece(P_CUPNAME + cur), 92, 56, 1);
        else text(16, 50, 2, "?????", C_YEL, AL_LEFT, 1);
        for (int i = 0; i < 4; i++) { /* the slots: texels 0..172 wide, rows 74 + 20 i, 18 high */
            float y = 40 - 42 + 74 + 20 * i;
            box_add(0, y, 174, 18);
            text_outline = C_WHT; /* the game's: blue in a white outline */
            if (course[i]) text_fit(8, y + 4, 2, course[i], RGB(0x00, 0x00, 0xFF), AL_LEFT, 0, 160);
            text_outline = 0;
        }
    }
    for (int row = 0; row < 2; row++) {
        const SkinCell *rp = piece(P_CUPROW + row);
        /* Nitro's body spans texels 0..213, Retro's 8..219 (its tab 18..154): placed so both bodies
         * share one centre (x 362.5) and the four buttons stand in the same columns in both rows */
        float px = row ? 249 : 256, py = row ? 146 : 52, body_cx = 362.5f;
        skin_draw(rp, px, py, (float)rp->cw, (float)rp->h);
        const SkinCell *lab = piece(P_CUPROW + 2 + row);
        if (lab) skin_draw(lab, px + (row ? 18 : 0) + 8 - lab->vx0, py + 10 - (lab->vy0 + lab->vy1) / 2.0f, (float)lab->cw, (float)lab->h);
        for (int i = 0; i < 4; i++) {
            int cup = row * 4 + i;
            float cx = body_cx + (i - 1.5f) * 50, cy = py + 48; /* the body's rows 19..76 */
            skin_center_draw(piece(P_CUPBTN + (cup == cur ? 2 : open[cup] ? 1 : 0)), cx, cy, 1);
            skin_center_draw(piece(P_CUPICON + (open[cup] ? cup : 8)), cx, cy, 1);
        }
        lay_box(px, py, (float)rp->cw, (float)rp->h);
    }
    return 1;
}

/* a mission level's box as the game's, its 78 x 56 slot at (x, y): blue when open, yellow when lit,
 * grey with grey lettering while locked; the rank once all done (rank 0..4 E..A as "RANK:" and the
 * letter, 5..7 the stars). 0 without the image's art */
static int mission_level_box(float x, float y, int lv, int st, int on, int rank) {
    const SkinCell *b = piece(P_LVBOX + (!st ? 2 : on ? 1 : 0));
    if (!b) return 0;
    float k = 1.08f, cx = x + 39, cy = y + 28;
    skin_cell_draw(b, cx, cy, k);
    lay_box(x, y, 78, 56);
    int name = !st && lv >= 1 && lv <= 5 ? P_LVNAME + 6 + lv : P_LVNAME + lv;
    skin_cell_draw(piece(name), cx, cy - (st == 2 ? 9 : 0), k);
    if (st == 2) {
        if (rank >= 5) skin_cell_draw(piece(P_LVRANK + rank - 4), cx, cy + 11, k);
        else {
            static const char *const rk[5] = {"E", "D", "C", "B", "A"};
            skin_cell_draw(piece(P_LVRANK), cx - 8, cy + 11, k);
            text(cx + 14, cy + 6, 2, rk[rank], C_YEL, AL_LEFT, 0);
        }
    }
    return 1;
}

/* a mission's box in the grid, its 78 x 60 slot at (x, y): blue, yellow when lit, grey for the
 * boss's (its silhouette or face is drawn over it); the label "level-mission" in white lettering */
static int mission_box(float x, float y, int on, int boss, const char *label) {
    const SkinCell *b = piece(P_MSBOX + (boss ? 2 : on ? 1 : 0));
    if (!b) return 0;
    skin_cell_draw(b, x + 39, y + 30, 1.08f);
    lay_box(x, y, 78, 60);
    if (label) text(x + 39, y + 24, 2, label, on ? C_YEL : C_WHT, AL_CENTER, 0);
    return 1;
}

/* the game's value arrows either side of a setting, centred on cy (lit: yellow, else blue); 0
 * without the image's art */
static int rule_arrows(float xl, float xr, float cy, int on) {
    const SkinCell *l = piece(P_RARROW + (on ? 2 : 0)), *r = piece(P_RARROW + (on ? 3 : 1));
    if (!l || !r) return 0;
    skin_center_draw(l, xl, cy, 1);
    skin_center_draw(r, xr, cy, 1);
    return 1;
}

/* A ◀ value ▶ picker on one of the game's bars: the left arrow centred at lx, the right one kept
 * inside the bar ending at plate_r (its visible right edge 10 px in: the bar's shaded rim and
 * chamfer, then 2 px clear); returns the centre between the two arrows, where the value goes. The
 * plain triangles of the fallback the same way. */
static float picker_arrows(float lx, float plate_r, float cy, int on) {
    const SkinCell *r = piece(P_RARROW + (on ? 3 : 1));
    float hw = r ? (r->vx1 - r->vx0) / 2.0f : 5, rx = plate_r - 10 - hw;
    if (!rule_arrows(lx, rx, cy, on))
        for (int t = 0; t < 5; t++) {
            rect(lx - 4 + t, cy - 1 - t * 0.8f, 1, t * 1.6f + 1, on ? C_YEL : C_DIM);
            rect(rx + 4 - t, cy - 1 - t * 0.8f, 1, t * 1.6f + 1, on ? C_YEL : C_DIM);
        }
    return (lx + rx) / 2;
}

/* the game's small button (the rules' OK) to w x h at (x, y): its visible rows (5..27) and 8 px ends
 * kept at 1x height scale h / 23, only the plain middle stretched (it was stretched whole, 1.5x by
 * 1.1x); 0 without the art */
static int small_button(float x, float y, float w, float h, int on) {
    const SkinCell *c = piece(P_OKBTN + (on ? 1 : 0));
    if (!c) return 0;
    float k = h / 23;
    skin_nine(c, x, y, w, h, 8, 0, 8, 0, k, 5, 4);
    lay_box(x, y, w, h);
    if (w >= 24 && h >= 12) box_add(x, y, w, h);
    return 1;
}

/* a battle game's bar (0 balloons, 1 shines) as the game's, right-aligned at y at 1x; 0 without the art */
static int battle_bar(int i, int on, float y) {
    const SkinCell *c = piece(P_BATTLE + 2 * i + (on ? 1 : 0));
    if (!c) return 0;
    float x = 480 - 256 + 6; /* the bars' own 256 columns (the cell is wider by its icon's overhang at the left) */
    skin_draw(c, x - (c->cw - 256), y - 6, (float)c->cw, (float)c->h);
    lay_box(x, y, 256, 38);
    return 1;
}

/* an arena's bar (0 Nintendo DS .. 5 Pipe Plaza) as the game's at 1.2x, right-aligned at y */
static int arena_bar(int i, int on, float y) {
    const SkinCell *c = piece(P_ARENA + 2 * i + (on ? 1 : 0));
    if (!c) return 0;
    float k = 1.2f, w = c->cw * k, x = 480 - w + 6;
    skin_draw(c, x, y - 3 * k, w, c->h * k);
    lay_box(x, y, w, 26 * k);
    return 1;
}

/* --- the boost meter's sparks: the game's own drift sparks (data/MainEffect.carc, RaceEffect.spa: the
 * particle textures, the blue burst and the orange one), read in the menus and kept (12 KB), never in a
 * race; white is the blue burst's shape in white. ---------------------------------------------------- */
static u32 __attribute__((aligned(16))) spark_tex[3][32 * 32]; /* white, blue, orange (ABGR) */
static int spark_state; /* 0 not tried, 1 in, -1 not in the image */
static void spark_load(void) {
    if (spark_state) return;
    spark_state = -1;
    Narc a;
    if (!narc_open(&a, "data/MainEffect.carc")) return;
    u32 n;
    const u8 *f = narc_file(&a, "RaceEffect.spa", &n);
    if (f && n > 32 && !memcmp(f, " APS", 4)) {
        u32 ntex = le16(f + 10), o = le32(f + 24); /* the textures' block (the header's last word) */
        static const u8 want[2] = {41, 44}; /* the blue drift spark, the orange (red) one */
        int got = 0;
        for (u32 k = 0; k < ntex && o + 32 <= n; k++) {
            const u8 *t = f + o;
            if (memcmp(t, " TPS", 4)) break;
            u32 param = le32(t + 4), ts = le32(t + 8), po = le32(t + 12), ps = le32(t + 16), bs = le32(t + 28);
            int w = 8 << ((param >> 4) & 15), h = 8 << ((param >> 8) & 15);
            for (int j = 0; j < 2; j++) {
                if (k != want[j] || (param & 15) != 1 || w != 32 || h != 32 || ts < 1024 || o + po + ps > n) continue;
                for (int i = 0; i < 1024; i++) { /* A3I5: 5 bits of palette, 3 of alpha */
                    u32 v = t[32 + i], c = v & 31, al = (v >> 5) * 255 / 7;
                    u32 col = c * 2 + 2 <= ps ? bgr555(le16(t + po + c * 2)) & 0xFFFFFF : 0;
                    spark_tex[j + 1][i] = al ? al << 24 | col : 0;
                    if (j == 0) { /* white: the burst's brightest channel as grey */
                        u32 r = col & 255, g = (col >> 8) & 255, b = (col >> 16) & 255, m = r > g ? r : g;
                        m = m > b ? m : b;
                        m = 96 + m * 159 / 255;
                        spark_tex[0][i] = al ? al << 24 | m << 16 | m << 8 | m : 0;
                    }
                }
                got |= 1 << j;
            }
            if (!bs) break;
            o += bs;
        }
        if (got == 3) {
            sceKernelDcacheWritebackRange(spark_tex, sizeof spark_tex);
            spark_state = 1;
        }
    }
    free(a.data);
    plat_log("skin: drift sparks %s\n", spark_state > 0 ? "in" : "not found");
}

/* the meter: three of the game's sparks, white (drifting), blue, orange (the boost ready), lit up to
 * stage; the ones not reached as dim silhouettes. Bottom at y, 24 px tall. 0 without the sparks */
static int spark_meter(float x, float y, int stage) {
    if (spark_state <= 0) return 0;
    const float sz = 24, gap = 6;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(GU_PSM_8888, 0, 0, 0);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    blend_on();
    for (int i = 0; i < 3; i++) {
        int on = stage > i;
        ge_tex(spark_tex[on ? i : 0], 32, 32, 32);
        u32 c = on ? 0xFFFFFFFF : 0x90603020; /* not reached: the white burst darkened, half seen */
        TCV *v = sceGuGetMemory(2 * sizeof(TCV));
        float px = x + i * (sz + gap);
        v[0] = (TCV){0.5f, 0.5f, c, px, y - sz, 0};
        v[1] = (TCV){31.5f, 31.5f, c, px + sz, y, 0};
        sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
    }
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_TEXTURE_2D);
    lay_cell(x, y - sz, 3 * sz + 2 * gap, sz);
    return 1;
}

/* --- the main menu's cartridge: a game card drawn here (no maker's marks or wording), the game's
 * own top screen as its label. Vector shapes with a soft edge, so they stay clean at any render
 * size (PPSSPP at 2x..4x as on the Go). ----------------------------------------------------------- */

static u32 mix_c(u32 a, u32 b, float t) {
    u32 o = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        float x = (float)(a >> sh & 255) * (1 - t) + (float)(b >> sh & 255) * t;
        o |= (u32)(x + 0.5f) << sh;
    }
    return o;
}

/* a convex outline (points clockwise on the screen) filled with a vertical gradient, top colour at
 * y0, bottom at y1, with a 0.8 px fade outside its edge (the PSP draws no antialiasing) */
static void poly_soft(const float (*p)[2], int n, float y0, float y1, u32 top, u32 bot) {
    float cx = 0, cy = 0;
    for (int i = 0; i < n; i++) cx += p[i][0], cy += p[i][1];
    cx /= n, cy /= n;
#define COL_AT(y) mix_c(top, bot, y1 > y0 ? fminf(fmaxf(((y) - y0) / (y1 - y0), 0), 1) : 0)
    CV *v = sceGuGetMemory((u32)(n + 2) * sizeof(CV));
    v[0] = (CV){COL_AT(cy), cx, cy, 0};
    for (int i = 0; i <= n; i++) v[i + 1] = (CV){COL_AT(p[i % n][1]), p[i % n][0], p[i % n][1], 0};
    colored(GU_TRIANGLE_FAN, v, n + 2);
    CV *f = sceGuGetMemory((u32)(2 * n + 2) * sizeof(CV));
    for (int i = 0; i <= n; i++) {
        int k = i % n, a = (k + n - 1) % n, b = (k + 1) % n;
        float e0x = p[k][0] - p[a][0], e0y = p[k][1] - p[a][1], e1x = p[b][0] - p[k][0], e1y = p[b][1] - p[k][1];
        float l0 = sqrtf(e0x * e0x + e0y * e0y), l1 = sqrtf(e1x * e1x + e1y * e1y);
        float nx = (l0 > 0 ? e0y / l0 : 0) + (l1 > 0 ? e1y / l1 : 0), ny = (l0 > 0 ? -e0x / l0 : 0) + (l1 > 0 ? -e1x / l1 : 0);
        float ln = sqrtf(nx * nx + ny * ny);
        if (ln > 0) nx = nx / ln * 0.8f, ny = ny / ln * 0.8f;
        u32 c = COL_AT(p[k][1]);
        f[2 * i] = (CV){c, p[k][0], p[k][1], 0};
        f[2 * i + 1] = (CV){c & 0x00FFFFFF, p[k][0] + nx, p[k][1] + ny, 0};
    }
    colored(GU_TRIANGLE_STRIP, f, 2 * n + 2);
#undef COL_AT
}

/* a thing struck out: a red bar from lower left to upper right through (cx, cy), r from the centre
 * to each end, in the lettering's navy outline */
static void strike(float cx, float cy, float r) {
    float dx = 0.7071f * r, dy = 0.7071f * r;
    for (int pass = 0; pass < 2; pass++) {
        float hw = pass ? 2.8f : 4.5f, nx = 0.7071f * hw, ny = 0.7071f * hw; /* across the bar */
        float q[4][2] = {{cx - dx - nx, cy + dy - ny}, {cx + dx - nx, cy - dy - ny}, {cx + dx + nx, cy - dy + ny}, {cx - dx + nx, cy + dy + ny}};
        u32 c = pass ? C_RED : C_DEEP;
        poly_soft((const float (*)[2])q, 4, 0, 0, c, c);
    }
}

/* a rectangle with its own radius at each corner (top left, top right, bottom right, bottom left) */
static void rround(float x, float y, float w, float h, float rtl, float rtr, float rbr, float rbl, u32 top, u32 bot) {
    static float pt[72][2];
    const float r[4] = {rtl, rtr, rbr, rbl};
    const float c[4][2] = {{x + rtl, y + rtl}, {x + w - rtr, y + rtr}, {x + w - rbr, y + h - rbr}, {x + rbl, y + h - rbl}};
    int n = 0;
    for (int k = 0; k < 4; k++) {
        int seg = r[k] < 1 ? 0 : (int)fminf(fmaxf(r[k] / 1.5f, 2), 16);
        for (int i = 0; i <= seg; i++) {
            float a = 3.1415927f * (1 + k * 0.5f + (seg ? 0.5f * i / seg : 0));
            pt[n][0] = c[k][0] + r[k] * cosf(a), pt[n][1] = c[k][1] + r[k] * sinf(a), n++;
        }
    }
    poly_soft((const float (*)[2])pt, n, y, y + h, top, bot);
}

static void fit_screen(int sub, float x, float y, float w, float h, void (*draw3d)(const Place *));

/* the card's proportions: a game card's (about 0.95:1), its label's picture 4:3 */
static void cartridge(int sub, void (*draw3d)(const Place *), int art) {
    const float X = 8, Y = 43, W = 190, H = 200, fx = W / 380, fy = H / 400; /* centred between the title line and the footer */
    const float rc = 10, rb = 30; /* the corners; the bottom left one is the card's bevel */
    rround(X + 2, Y + 3, W, H, rc, rc, rc, rb, 0x50000000, 0x70000000);                      /* shadow */
    rround(X, Y, W, H, rc, rc, rc, rb, RGB(0x1E, 0x20, 0x26), RGB(0x16, 0x17, 0x1C));          /* outline */
    rround(X + 1.2f, Y + 1.2f, W - 2.4f, H - 2.4f, rc - 1, rc - 1, rc - 1, rb - 1,             /* rim */
           RGB(0xA8, 0xAE, 0xB8), RGB(0x58, 0x5C, 0x64));
    rround(X + 2.6f, Y + 2.6f, W - 5.2f, H - 5.2f, rc - 2, rc - 2, rc - 2, rb - 2,             /* face */
           RGB(0x80, 0x86, 0x90), RGB(0x4C, 0x50, 0x58));
    rround(X + 3.5f, Y + 3.5f, W - 7, H * 0.46f, rc - 3, rc - 3, 0, 0, 0x40FFFFFF, 0x00FFFFFF); /* gloss */
    /* the label's recess: a light lip under it, the groove, the paper */
    float lx = X + 42 * fx, ly = Y + 30 * fy, lw = 296 * fx, lh = 315 * fy;
    rround(lx - 0.5f, ly + 0.5f, lw + 1, lh + 1.2f, 6.5f, 6.5f, 6.5f, 6.5f, RGB(0x9A, 0xA0, 0xAA), RGB(0x9A, 0xA0, 0xAA));
    rround(lx, ly, lw, lh, 6, 6, 6, 6, RGB(0x26, 0x28, 0x2E), RGB(0x2E, 0x31, 0x37));
    float px = lx + 1.2f, py = ly + 1.2f, pw = lw - 2.4f, ph = lh - 2.4f;
    rround(px, py, pw, ph, 5, 5, 5, 5, RGB(0xFF, 0xFF, 0xFF), RGB(0xE6, 0xE8, 0xEC));
    /* the picture across the label, 4:3, where a game card has its artwork */
    float ay = Y + 80 * fy, ah = pw * 0.75f;
    if (art) fit_screen(sub, px, ay, pw, ah, draw3d);
    else rect(px, ay, pw, ah, RGB(0xC8, 0xCC, 0xD4));
    /* the top strip's tab into the picture, and the thin lines that part the strips from it */
    float tx0 = X + 145 * fx, tx1 = X + 235 * fx, td = 12 * fy, ts = 10 * fx;
    float tab[4][2] = {{tx0, ay - 0.5f}, {tx1, ay - 0.5f}, {tx1 - ts, ay + td}, {tx0 + ts, ay + td}};
    poly_soft((const float (*)[2])tab, 4, ay, ay + td, RGB(0xF6, 0xF7, 0xF9), RGB(0xF2, 0xF3, 0xF6));
    const u32 cl = RGB(0xA0, 0xA4, 0xAC);
    rect(px, ay - 1, tx0 - px, 1, cl), rect(tx1, ay - 1, px + pw - tx1, 1, cl);
    float sl[4][2] = {{tx0 - 0.6f, ay - 1}, {tx0 + 0.6f, ay - 1}, {tx0 + ts + 0.6f, ay + td + 1}, {tx0 + ts - 0.6f, ay + td + 1}};
    poly_soft((const float (*)[2])sl, 4, 0, 0, cl, cl); /* the tab's slanted sides and its bottom */
    float sr[4][2] = {{tx1 - 0.6f, ay - 1}, {tx1 + 0.6f, ay - 1}, {tx1 - ts + 0.6f, ay + td + 1}, {tx1 - ts - 0.6f, ay + td + 1}};
    poly_soft((const float (*)[2])sr, 4, 0, 0, cl, cl);
    rect(tx0 + ts, ay + td, tx1 - tx0 - 2 * ts, 1, cl);
    rect(px, ay + ah, pw, 1, cl);
    /* the arrow under the label: which way the card goes in */
    float ax = X + 190 * fx, at = Y + 355 * fy, aw = 36 * fx, ad = 23 * fy;
    float arw[3][2] = {{ax - aw, at}, {ax + aw, at}, {ax, at + ad}};
    poly_soft((const float (*)[2])arw, 3, at, at + ad, RGB(0x2A, 0x2C, 0x32), RGB(0x34, 0x37, 0x3E));
    lay_cell(X, Y, W, H);
}

/* the main menu's entries as the game's (0 single player, 1 records, 2 options) at 1x: the long bar
 * at the right, the two small ones under it (records left, options right, as on the DS) */
/* The main menu in the game's art, in the game's order: SINGLE PLAYER, then MULTIPLAYER when the port
 * has it (net.prx: nearby play and our online lobby, which the game's MULTIPLAYER entry stands for; its
 * NINTENDO WFC entry has no counterpart), then RECORDS and OPTIONS side by side. cur: the menu's
 * cursor id (0 single player, 1 multiplayer, 4 records, 3 options). One left edge (240); the long
 * bars 4 px apart (their art: rows 0..31), the small row 8 px under the last (rows 4..28); the small
 * ones' words 13 px after the icon (texels 8..23), as the long bars' own lettering */
static int main_menu_art(int cur, int mp) {
    const SkinCell *sp = piece(P_MAIN + (cur == 0)), *rec = piece(P_MAIN + 2 + (cur == 4)), *opt = piece(P_MAIN + 4 + (cur == 3));
    const SkinCell *mb = mp ? piece(P_MAIN + 6 + (cur == 1)) : 0;
    if (!sp || !rec || !opt || (mp && !mb)) return 0;
    float y = 76;
    skin_draw(sp, 240, y, 248, 32), lay_box(240, y, 240, 32), y += 36;
    if (mp) skin_draw(mb, 240, y, 248, 32), lay_box(240, y, 240, 32), y += 36;
    /* y is now 4 px under the last bar; the small buttons' art starts 4 rows down: visible 8 px under it */
    skin_draw(rec, 240, y, 112, 32);
    skin_draw(opt, 360, y, 112, 32);
    text(240 + 24 + 13, y + 11, 2, "RECORDS", cur == 4 ? C_YEL : C_LETTER, AL_LEFT, 0);
    text(360 + 24 + 13, y + 11, 2, "OPTIONS", cur == 3 ? C_YEL : C_LETTER, AL_LEFT, 0);
    lay_box(240, y + 4, 112, 25), lay_box(360, y + 4, 112, 25);
    return 1;
}

/* the records menu's lettering cell (0 Grand Prix, 1 time trials) at 1.25x, its left at x, centred on y */
static int records_label(int i, float x, float y) {
    const SkinCell *c = piece(P_RECLAB + i);
    if (!c) return 0;
    skin_draw(c, x, y - c->h * 1.25f / 2, c->cw * 1.25f, c->h * 1.25f);
    return 1;
}

/* the race's choice pill stretched to w at (x, y) at 1.2x height (its rounded ends kept), the label
 * centred in the bars' lettering (yellow when lit). 0 without the art */
static int race_pill(float x, float y, float w, const char *label, int on) {
    const SkinCell *c = piece(P_PILL);
    if (!c) return 0;
    float k = 1.2f;
    skin_nine(c, x, y, w, c->h * k, 12, 0, 12, 0, k, 0, 0);
    lay_box(x, y, w, c->h * k);
    box_add(x, y, w, c->h * k);
    text(x + w / 2, y + 8, 2, label, on ? C_YEL : C_LETTER, AL_CENTER, 0);
    return 1;
}

/* a dialog's answer as the game's choice pill stretched to w at (x, y): light with navy lettering
 * when lit, blue with light lettering when not. 0 without the art */
static int dialog_button(float x, float y, float w, const char *label, int on) {
    const SkinCell *c = piece(on ? P_PILL_LIT : P_PILL);
    if (!c) return 0;
    float k = 1.2f;
    skin_nine(c, x, y, w, c->h * k, 12, 0, 12, 0, k, 0, 0);
    lay_box(x, y, w, c->h * k);
    box_add(x, y, w, c->h * k);
    text_outline = on ? C_WHT : 0;
    text(x + w / 2, y + 8, 2, label, on ? C_DEEP : C_LETTER, AL_CENTER, 0);
    text_outline = 0;
    return 1;
}

/* the race's "PAUSE" lettering at 2x, centred on x, its top at y. 0 without the art */
static int pause_title(float x, float y) {
    const SkinCell *c = piece(P_PAUSE);
    if (!c) return 0;
    skin_draw(c, x - c->cw * 0.8f, y, c->cw * 1.6f, c->h * 1.6f);
    return 1;
}

/* n of the game font's stars (marioFont's U+2605, in its own outline) in yellow, the first one's
 * centre at (x0, cy), centres step apart; 0 when the font has no star */
static int font_stars(float x0, float cy, int n, float step) {
    fonts_load();
    const NFont *f = &nf_title;
    if (!f->ok || !f->width[95] || n <= 0) return 0;
    float cw = f->adv[95], ch = (float)(f->base - f->cap_top + 1);
    for (int i = 0; i < n; i++)
        nfont_draw(f, (float)(int)(x0 + i * step - cw / 2 + 0.5f), (float)(int)(cy - ch / 2 + 0.5f), 1, "\x7f", C_YEL, 0);
    return 1;
}

/* the pause's track map window: the race's item frame (its white rounded square) nine-sliced to the
 * box, its 10 px corners at 1x, over the dark backing; 1 fill + 9 frame quads in 2 draws (the plain
 * plate and rim were 7 quads in 7 draws). 0 without the art */
static int map_frame(float x, float y, float w, float h) {
    const SkinCell *c = piece(P_HUDFRAME);
    if (!c) return 0;
    rect(x + 3, y + 3, w - 6, h - 6, 0xB0301008);
    skin_nine(c, x, y, w, h, 10, 10, 10, 10, 1, 0, 0);
    return 1;
}

/* Shy Guy's preview in the scene box (8, 42, 188 x 206) for the driver and kart screens, which have
 * no model of him: his face at 2x on the stage's backdrop, SHY GUY in the gold title lettering under
 * it; on the kart screen his kart icon at 2.5x below. 0 without the art (the caller keeps the 3D) */
static void title_text(float x, float y, const char *s);
static int shyguy_preview(int kart_screen) {
    const SkinCell *f = piece(P_SGFACE), *k = kart_screen ? piece(P_SGKART) : 0;
    if (!f || (kart_screen && !k)) return 0;
    const float cx = 102;
    if (!kart_screen) { /* the driver screen: his name and weight are at the top already; the face 2x
                         * (80 px) in the stage's lower part, 120..200 */
        skin_draw(f, cx - f->cw, 120, f->cw * 2.0f, f->h * 2.0f);
        return 1;
    }
    /* (a kart screen, if one is ever wanted: face 60 px at 52..112, name 120..142, kart 80 px at 150..230) */
    float fy = 52, fk = 1.5f;
    skin_draw(f, cx - f->cw * fk / 2, fy, f->cw * fk, f->h * fk);
    fonts_load();
    float w = nf_title.ok ? nfont_w(&nf_title, "SHY GUY", 2) : 0;
    title_text(cx - w / 2, fy + f->h * fk + 10, "SHY GUY");
    skin_draw(k, cx - k->cw * 2.5f / 2, fy + f->h * fk + 38, k->cw * 2.5f, k->h * 2.5f);
    return 1;
}

/* a kart's icon as the Records screen draws it (kart id 0..35; 36 Shy Guy's), centred at (cx, cy) at
 * scale k; 0 without the art */
static int kart_icon(float cx, float cy, int kart, float k) {
    const SkinCell *c = kart >= 0 && kart < 36 ? piece(P_KART0 + kart) : kart == 36 ? piece(P_SGKART) : 0;
    if (!c) return 0;
    skin_draw(c, cx - c->cw * k / 2, cy - c->h * k / 2, c->cw * k, c->h * k);
    return 1;
}

/* --- "who hit whom" (PLAYER_NEEDS: a short line, face, item, face): the last two hits as small
 * chips in the race's item frame between the place number and the bottom centre, each up for 3 s.
 * The race code pushes the events (hit_feed_push: the hooks are the integrator's); drawing only
 * here. Per chip: the frame's 9 quads + a fill, two heads, one item icon. -------------------------- */
typedef struct {
    s8 a, item, v; /* attacker's character id, the item's icon (item_icons), victim's character id */
    u32 at;        /* g_frame it happened */
} HitEv;
static HitEv hit_ev[2];
static int hit_n;
/* plates stack upward from the bottom edge only while they stay below the kart (y 216 on): one
 * fits, so a new hit takes the place of the last one (a second plate, at y 213, reached the kart's
 * wheels in the central strip) */
#define HIT_ROWS 1
static void hit_feed_push(int attacker, int item_icon, int victim) {
    if (hit_n == HIT_ROWS) {
        for (int i = 1; i < hit_n; i++) hit_ev[i - 1] = hit_ev[i];
        hit_n--;
    }
    hit_ev[hit_n++] = (HitEv){(s8)attacker, (s8)item_icon, (s8)victim, g_frame};
}
static int draw_shrunk(const u32 *src, int sw, int sh, int sbw, float cx, float cy, int px);
static void hit_head(int ch, float cx, float cy) { /* the race map's head of a character, 20 px */
    if (ch < 0 || ch > 12 || !(*face_of(ch)).tex) return;
    if (!draw_shrunk((*face_of(ch)).tex, (*face_of(ch)).cw ? (*face_of(ch)).cw : (*face_of(ch)).w, (*face_of(ch)).h, (*face_of(ch)).w, cx, cy, 20))
        sprite_draw(&(*face_of(ch)), cx - 10, cy - 10, 20, 20);
}
static void hit_feed_draw(void) {
    while (hit_n && g_frame - hit_ev[0].at > 180) hit_ev[0] = hit_ev[1], hit_n--; /* each 3 s */
    const SkinCell *fr = piece(P_HUDFRAME);
    for (int i = 0; i < hit_n; i++) {
        const HitEv *e = &hit_ev[i];
        float x = 118, y = 240 - (hit_n - 1 - i) * 27, w = 86, h = 24; /* the newest at the bottom, 4 px over the screen's edge */
        if (fr) {
            rect(x + 2, y + 2, w - 4, h - 4, 0xB0301008);
            skin_nine(fr, x, y, w, h, 8, 8, 8, 8, 0.75f, 0, 0);
        } else
            rrect(x, y, w, h, 5, 0xB0301008, 0xB0301008);
        hit_head(e->a, x + 14, y + 12);
        if (e->item >= 0 && e->item < 18 && item_icons[e->item].tex) sprite_draw(&item_icons[e->item], x + 33, y + 2, 20, 20);
        float tri[3][2] = {{x + 56, y + 7}, {x + 62, y + 12}, {x + 56, y + 17}}; /* the arrow: who it hit */
        poly_soft((const float (*)[2])tri, 3, 0, 0, C_WHT, C_WHT);
        hit_head(e->v, x + 72, y + 12);
    }
}

/* the race's item frame around (x, y, w, h): 0 without the art */
static int hud_frame(float x, float y, float w, float h) {
    const SkinCell *c = piece(P_HUDFRAME);
    if (!c) return 0;
    skin_draw(c, x, y, w, h);
    return 1;
}

/* the game's "RANK" with one to three stars, centred at (cx, cy) at scale k; 0 without the art */
static int rank_stars(float cx, float cy, int stars, float k) {
    const SkinCell *c = stars >= 1 && stars <= 3 ? piece(P_LVRANK + stars) : 0;
    if (!c) return 0;
    skin_cell_draw(c, cx, cy, k);
    return 1;
}

/* the cup screen's course panel at (0, 40) for one cup (its green name on top, the four courses in
 * the cyan slots), the hovered course's slot white, as the game's course choice; sel -1 none. 0
 * without the image's art */
static int course_panel(int cup, int open, const char *const course[4], int sel) {
    const SkinCell *panel = piece(P_CUPPANEL);
    if (!panel) return 0;
    skin_draw(panel, 0, 40, (float)panel->cw, (float)panel->h);
    lay_box(0, 40, (float)panel->cw, (float)panel->h);
    if (open && cup >= 0 && cup < 8) skin_cell_draw(piece(P_CUPNAME + cup), 92, 56, 1);
    for (int i = 0; i < 4; i++) {
        float y = 40 - 42 + 74 + 20 * i;
        if (i == sel) rect(0, y, 172, 18, C_WHT); /* the slot lit white */
        box_add(0, y, 174, 18);
        text_outline = C_WHT;
        if (course[i]) text_fit(8, y + 4, 2, course[i], RGB(0x00, 0x00, 0xFF), AL_LEFT, 0, 160);
        text_outline = 0;
    }
    return 1;
}

/* the time trials menu's bar with its lettering at 1.25x, its visible top left at (x, y); 0 without the art */
static int tt_menu_bar(float x, float y, int on) {
    const SkinCell *b = piece(P_TTBAR + (on ? 1 : 0)), *l = piece(P_TTBAR + 2);
    if (!b || !l) return 0;
    float k = 1.25f;
    skin_draw(b, x, y - 2 * k, b->cw * k, b->h * k); /* its art: rows 2..29 */
    skin_draw(l, x + 16, y + 14 * k - (l->vy0 + l->vy1) * k / 2, l->cw * k, l->h * k); /* the lettering on the bar's middle */
    lay_box(x, y, b->cw * k, 28 * k);
    return 1;
}

/* a records-table lettering piece (a place, BEST LAP, a class) with its visible left edge at x and
 * its visible middle on cy, at scale k; 0 without the art */
static int rec_label(int p, float x, float cy, float k) {
    const SkinCell *c = piece(p);
    if (!c) return 0;
    skin_draw(c, x - c->vx0 * k, cy - (c->vy0 + c->vy1) * k / 2, c->cw * k, c->h * k);
    return 1;
}

/* the records table's page arrows (the game's) centred on (xl, cy) and (xr, cy); 0 without the art */
static int rec_arrows(float xl, float xr, float cy) {
    const SkinCell *l = piece(P_RECARR), *r = piece(P_RECARR + 1);
    if (!l || !r) return 0;
    skin_center_draw(l, xl, cy, 1);
    skin_center_draw(r, xr, cy, 1);
    return 1;
}

/* a level 0..10 as the game's stat bars draw one (the kart panel's): a navy-rimmed slot in light blue,
 * filled yellow-green up to the level, a notch between steps; lit: a white rim */
static void level_bar(float x, float y, float w, float h, int level, int on) {
    rect(x - 2, y - 2, w + 4, h + 4, on ? C_WHT : RGB(0x00, 0x08, 0x6B));
    rect(x, y, w, h, RGB(0xA5, 0xBD, 0xDE));
    if (level > 0) rect(x, y, w * level / 10, h, RGB(0xDE, 0xFF, 0x00));
    for (int i = 1; i < 10; i++) rect(x + w * i / 10, y, 1, h, RGB(0x00, 0x08, 0x6B));
    lay_box(x - 2, y - 2, w + 4, h + 4);
}

/* --- The track map as a picture: the CPU route (the course data's points, their segments as the
 * caller found them) smoothed (centripetal Catmull-Rom through the game's points), each stretch of
 * road a dark casing under a light line (all casings first, so joined roads run as one), a stretch that
 * crosses another well above it drawn after (a bridge), rendered once per course and box in
 * software with exact edge coverage into a 4444 texture of the box's own size, drawn 1:1 on the pixel
 * grid. The race's map is held for the race, the pause's freed when the pause closes. -------------- */
typedef struct {
    u16 *px;
    u32 key;
    int w, h, tw;
    u32 used;
} MapTex;
static MapTex map_tex[2];
static u32 map_held;

static void map_tex_free(MapTex *m) {
    if (m->px) free(m->px), map_held -= (u32)m->tw * m->h * 2;
    memset(m, 0, sizeof *m);
}

static void map_trim(void) { /* the race's map for the race (the pause hides it a while), the pause's when it closes */
    if (map_tex[0].px && ui_scene() != 2) map_tex_free(&map_tex[0]);
    if (map_tex[1].px && g_frame - map_tex[1].used > 2) map_tex_free(&map_tex[1]);
}

/* coverage of a round-capped stroke of radius r along a..b into cov (max), w x h */
static void map_stroke(u8 *cov, int w, int h, float ax, float ay, float bx, float by, float r) {
    float x0 = (ax < bx ? ax : bx) - r - 1, x1 = (ax > bx ? ax : bx) + r + 1;
    float y0 = (ay < by ? ay : by) - r - 1, y1 = (ay > by ? ay : by) + r + 1;
    int ix0 = x0 < 0 ? 0 : (int)x0, ix1 = x1 >= w ? w - 1 : (int)x1, iy0 = y0 < 0 ? 0 : (int)y0, iy1 = y1 >= h ? h - 1 : (int)y1;
    float dx = bx - ax, dy = by - ay, ll = dx * dx + dy * dy;
    for (int y = iy0; y <= iy1; y++)
        for (int x = ix0; x <= ix1; x++) {
            float px = x + 0.5f - ax, py = y + 0.5f - ay;
            float t = ll > 0 ? (px * dx + py * dy) / ll : 0;
            if (t < 0) t = 0;
            if (t > 1) t = 1;
            float ex = px - t * dx, ey = py - t * dy, d = sqrtf(ex * ex + ey * ey);
            float c = r + 0.5f - d; /* the pixel's covered share across the edge */
            if (c <= 0) continue;
            u8 v = c >= 1 ? 255 : (u8)(c * 255);
            if (v > cov[y * w + x]) cov[y * w + x] = v;
        }
}

/* cov (0..255) of colour rgb (8-bit each) over the picture (8888 working copy) */
static void map_over(u32 *pic, const u8 *cov, int n, u32 rgb) {
    u32 r = rgb & 0xFF, g = (rgb >> 8) & 0xFF, b = (rgb >> 16) & 0xFF;
    for (int i = 0; i < n; i++) {
        u32 a = cov[i];
        if (!a) continue;
        u32 d = pic[i], da = d >> 24, ia = 255 - a;
        u32 oa = a + da * ia / 255;
        u32 orr = (r * a + (d & 0xFF) * da * ia / 255) / oa, og = (g * a + ((d >> 8) & 0xFF) * da * ia / 255) / oa,
            ob = (b * a + ((d >> 16) & 0xFF) * da * ia / 255) / oa;
        pic[i] = oa << 24 | ob << 16 | og << 8 | orr;
    }
}

/* Draws the map of the route points at pts (np of 24 bytes: x, y, z in 20.12) with the segments
 * sa[i]-sb[i], placed by ox, oz, k, rot as the caller's MAP_X/MAP_Z, into the box (bx, by, bw, bh).
 * 0 when it cannot (no memory): the caller draws its own. slot: 0 the race HUD's map, 1 the pause's */
static int map_art(int slot, u32 pts, u32 np, const u16 *sa, const u16 *sb, int ns, float ox, float oz, float k, int rot,
                   float bx, float by, float bw, float bh) {
    int w = (int)bw, h = (int)bh, tw = (w + 7) & ~7;
    MapTex *m = &map_tex[slot & 1];
    u32 key = (pts * 2654435761u) ^ np * 40503u ^ (u32)ns << 20 ^ (u32)w << 8 ^ (u32)h ^ (u32)rot << 31 ^ (u32)(k * 4096) ^ (map_mx < 0 ? 0x5A5A5A5Au : 0);
    if (!m->px || m->key != key) {
        map_tex_free(m);
        u32 t0 = sceKernelGetSystemTimeLow();
        u32 *pic = malloc((size_t)w * h * 4);
        u8 *cov = malloc((size_t)w * h);
        float *X = malloc(np * sizeof(float) * 3);
        short *prv = malloc(np * sizeof(short) * 2);
        if (!pic || !cov || !X || !prv) {
            free(pic), free(cov), free(X), free(prv);
            return 0;
        }
        float *Y = X + np, *H = Y + np;
        short *nxt = prv + np;
        for (u32 i = 0; i < np; i++) {
            float px = map_mx * (float)(s32)rd32(pts + i * 24) / 4096, py = (float)(s32)rd32(pts + i * 24 + 4) / 4096, pz = (float)(s32)rd32(pts + i * 24 + 8) / 4096;
            X[i] = ox + (rot ? pz : px) * k - bx, Y[i] = oz + (rot ? -px : pz) * k - by, H[i] = py;
            prv[i] = nxt[i] = -1;
        }
        for (int si = 0; si < ns; si++) {
            if (sa[si] >= np || sb[si] >= np) continue;
            if (nxt[sa[si]] < 0) nxt[sa[si]] = (short)sb[si];
            if (prv[sb[si]] < 0) prv[sb[si]] = (short)sa[si];
        }
        /* bridges: a segment crossing another (not a neighbour) well above it is drawn after the rest,
         * its casing cutting the road below; its neighbours' lines are drawn again over its ends so the
         * road it belongs to stays whole */
        static u8 upper[640], relined[640];
        int nseg = ns < 640 ? ns : 640;
        memset(upper, 0, sizeof upper), memset(relined, 0, sizeof relined);
        for (int i = 0; i < nseg; i++)
            for (int j = 0; j < nseg; j++) {
                int a = sa[i], b = sb[i], c = sa[j], d = sb[j];
                if (i == j || a >= (int)np || b >= (int)np || c >= (int)np || d >= (int)np) continue;
                if (a == c || a == d || b == c || b == d) continue;
                float d1 = (X[b] - X[a]) * (Y[c] - Y[a]) - (Y[b] - Y[a]) * (X[c] - X[a]);
                float d2 = (X[b] - X[a]) * (Y[d] - Y[a]) - (Y[b] - Y[a]) * (X[d] - X[a]);
                float d3 = (X[d] - X[c]) * (Y[a] - Y[c]) - (Y[d] - Y[c]) * (X[a] - X[c]);
                float d4 = (X[d] - X[c]) * (Y[b] - Y[c]) - (Y[d] - Y[c]) * (X[b] - X[c]);
                if ((d1 > 0) == (d2 > 0) || (d3 > 0) == (d4 > 0)) continue; /* no crossing */
                if ((H[a] + H[b]) - (H[c] + H[d]) > 8) upper[i] = 1; /* i passes over j */
            }
        for (int i = 0; i < nseg; i++)
            for (int j = 0; upper[i] && j < nseg; j++)
                if (sa[j] == sa[i] || sa[j] == sb[i] || sb[j] == sa[i] || sb[j] == sb[i]) relined[j] = 1;
        memset(pic, 0, (size_t)w * h * 4);
        const float rc = 2.5f, rl = 1.0f; /* the casing 5 px across, the line 2 px: whole pixels */
        for (int level = 0; level < 2; level++)
            for (int pass = 0; pass < 2; pass++) { /* the casings, then the lines */
                memset(cov, 0, (size_t)w * h);
                for (int q = 0; q < nseg; q++) {
                    if (sa[q] >= np || sb[q] >= np) continue;
                    int draw = level == 0 ? !upper[q] : (pass == 0 ? upper[q] : upper[q] || relined[q]);
                    if (!draw) continue;
                    int a = sa[q], b = sb[q], a0 = prv[a] >= 0 ? prv[a] : a, b1 = nxt[b] >= 0 ? nxt[b] : b;
                    float sl = sqrtf((X[b] - X[a]) * (X[b] - X[a]) + (Y[b] - Y[a]) * (Y[b] - Y[a]));
                    int steps = sl < 2 ? 1 : sl > 64 ? 32 : (int)(sl / 2);
                    float lx = X[a], ly = Y[a];
                    for (int st = 1; st <= steps; st++) { /* Catmull-Rom (tension 0.5) through a0, a, b, b1 */
                        float t = (float)st / steps, t2 = t * t, t3 = t2 * t;
                        float c0 = -0.5f * t3 + t2 - 0.5f * t, c1 = 1.5f * t3 - 2.5f * t2 + 1, c2 = -1.5f * t3 + 2 * t2 + 0.5f * t, c3 = 0.5f * t3 - 0.5f * t2;
                        float x = c0 * X[a0] + c1 * X[a] + c2 * X[b] + c3 * X[b1], y = c0 * Y[a0] + c1 * Y[a] + c2 * Y[b] + c3 * Y[b1];
                        map_stroke(cov, w, h, lx, ly, x, y, pass ? rl : rc);
                        lx = x, ly = y;
                    }
                }
                map_over(pic, cov, w * h, pass ? 0xFFF8F4 : 0x200A04); /* (0xBBGGRR) the light line, the dark casing */
            }
        m->px = memalign(16, (size_t)tw * h * 2);
        if (m->px) {
            memset(m->px, 0, (size_t)tw * h * 2);
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    u32 c = pic[y * w + x];
                    m->px[y * tw + x] = (u16)(((c >> 28) & 15) << 12 | ((c >> 20) & 15) << 8 | ((c >> 12) & 15) << 4 | ((c >> 4) & 15));
                }
            sceKernelDcacheWritebackRange(m->px, (u32)tw * h * 2);
            m->key = key, m->w = w, m->h = h, m->tw = tw;
            map_held += (u32)tw * h * 2;
        }
        free(pic), free(cov), free(X), free(prv);
        if (!m->px) return 0;
        plat_log("map: %dx%d built in %u us, %u KB held by the maps\n", w, h, (unsigned)(sceKernelGetSystemTimeLow() - t0), (unsigned)(map_held >> 10));
    }
    m->used = g_frame;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(GU_PSM_4444, 0, 0, 0);
    ge_tex(m->px, m->tw, m->h, m->tw);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    blend_on();
    SkinV *v = sceGuGetMemory(2 * sizeof(SkinV));
    float x = (float)(int)bx, y = (float)(int)by; /* on the pixel grid: 1:1 */
    v[0] = (SkinV){0, 0, x, y, 0};
    v[1] = (SkinV){(float)m->w, (float)m->h, x + m->w, y + m->h, 0};
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_TEXTURE_2D);
    return 1;
}

/* A sprite drawn much smaller than its art (the map's heads: 32 px cells at 11-13 px) shimmered as it
 * moved: sampled anew at each sub-pixel spot. It is shrunk once to the size it is drawn at, by area
 * (each screen pixel the alpha-weighted average of the art it covers), and drawn 1:1 on whole pixels. */
typedef struct {
    const u32 *src; /* the art it was made from */
    int px;         /* its size on screen */
    u32 *tex;
    int tw;
} Shrunk;
static Shrunk shrunk[48]; /* (a race: 8 racers at 2-3 sizes, ~2 KB each) */

static const Shrunk *shrink(const u32 *src, int sw, int sh, int sbw, int px) {
    Shrunk *f = 0;
    for (int i = 0; i < 48; i++) {
        if (shrunk[i].src == src && shrunk[i].px == px) return &shrunk[i];
        if (!f && !shrunk[i].src) f = &shrunk[i];
    }
    if (!f || px < 1 || px > 64) return 0;
    int tw = px < 4 ? 4 : (px + 3) & ~3;
    u32 *t = memalign(16, (size_t)tw * px * 4);
    if (!t) return 0;
    memset(t, 0, (size_t)tw * px * 4);
    float kx = (float)sw / px, ky = (float)sh / px;
    for (int y = 0; y < px; y++)
        for (int x = 0; x < px; x++) {
            float fx0 = x * kx, fx1 = fx0 + kx, fy0 = y * ky, fy1 = fy0 + ky, a = 0, r = 0, g = 0, b = 0, area = 0;
            for (int sy = (int)fy0; sy < fy1 && sy < sh; sy++)
                for (int sx = (int)fx0; sx < fx1 && sx < sw; sx++) {
                    float wx = (sx + 1 < fx1 ? sx + 1 : fx1) - (sx > fx0 ? sx : fx0);
                    float wy = (sy + 1 < fy1 ? sy + 1 : fy1) - (sy > fy0 ? sy : fy0);
                    float wgt = wx * wy, ca = (float)(src[sy * sbw + sx] >> 24) * wgt;
                    u32 c = src[sy * sbw + sx];
                    a += ca, r += (c & 0xFF) * ca, g += ((c >> 8) & 0xFF) * ca, b += ((c >> 16) & 0xFF) * ca, area += wgt;
                }
            if (a <= 0) continue;
            u32 al = (u32)(a / area + 0.5f);
            t[y * tw + x] = al << 24 | (u32)(b / a) << 16 | (u32)(g / a) << 8 | (u32)(r / a);
        }
    sceKernelDcacheWritebackRange(t, (u32)tw * px * 4);
    f->src = src, f->px = px, f->tex = t, f->tw = tw;
    return f;
}

/* src (an RGBA sprite: sw x sh of rows sbw apart) shrunk to px and drawn centred on (cx, cy), 1:1 */
static int draw_shrunk(const u32 *src, int sw, int sh, int sbw, float cx, float cy, int px) {
    const Shrunk *s = src ? shrink(src, sw, sh, sbw, px) : 0;
    if (!s) return 0;
    float x = (float)(int)(cx - px / 2.0f + 0.5f), y = (float)(int)(cy - px / 2.0f + 0.5f);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(GU_PSM_8888, 0, 0, 0);
    ge_tex(s->tex, s->tw, px, s->tw);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    blend_on();
    SkinV *v = sceGuGetMemory(2 * sizeof(SkinV));
    v[0] = (SkinV){0, 0, x, y, 0};
    v[1] = (SkinV){(float)px, (float)px, x + px, y + px, 0};
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_TEXTURE_2D);
    return 1;
}

/* Places as big bold numbers: the title font's digits (marioFont: fill and its own outline) in an
 * EPX 2x copy of their glyphs, drawn at any height between 1x and 2x with the linear filter after
 * the CLUT (the window font's thin digits did not read in the race's place chips). */
static u8 *digits2;    /* 10 glyphs side by side, 2x: (cw * 2) x (ch * 2) each, the font's values */
static int digits_tw, digits_th;
static int digits_load(void) {
    if (digits2) return 1;
    fonts_load();
    const NFont *f = &nf_title;
    if (!f->ok) return 0;
    int cw = f->cw, ch = f->ch, w = cw * 10, h = ch;
    u8 *src = malloc((size_t)w * h);
    if (!src) return 0;
    for (int d = 0; d < 10; d++) {
        int g = '0' + d - 32;
        for (int y = 0; y < ch; y++)
            for (int x = 0; x < cw; x++) src[y * w + d * cw + x] = f->tex[((g / 16) * f->ph + 1 + y) * f->tw + (g % 16) * f->pw + 1 + x];
    }
    digits_tw = 1, digits_th = 1;
    while (digits_tw < w * 2) digits_tw <<= 1;
    while (digits_th < h * 2) digits_th <<= 1;
    digits2 = memalign(16, (size_t)digits_tw * digits_th);
    if (!digits2) return free(src), 0;
    memset(digits2, 0, (size_t)digits_tw * digits_th);
    static u8 tmp[2 * 12 * 10 * 2 * 16];
    u8 *o = (size_t)w * h * 4 <= sizeof tmp ? tmp : malloc((size_t)w * h * 4);
    if (!o) return free(src), 0;
    skin_epx(src, w, h, o);
    for (int y = 0; y < h * 2; y++) memcpy(digits2 + y * digits_tw, o + y * w * 2, (size_t)w * 2);
    if (o != tmp) free(o);
    free(src);
    sceKernelDcacheWritebackRange(digits2, (u32)digits_tw * digits_th);
    return 1;
}

/* a number (digits only) whose capitals are hpx high, its left at x and capitals' top at y (AL_CENTER:
 * x its middle); fill and outline colours */
static int big_number(float x, float y, float hpx, const char *s, u32 fill, u32 outline, int align) {
    if (!digits_load()) return 0;
    const NFont *f = &nf_title;
    float cap = (float)(f->base - f->cap_top + 1), k = hpx / cap; /* screen pixels per font texel */
    int n = (int)strlen(s);
    float w = 0;
    for (int i = 0; i < n; i++) w += f->adv[s[i] - 32] * k;
    if (align == AL_CENTER) x -= w / 2;
    else if (align == AL_RIGHT) x -= w;
    u32 *cl = (u32 *)(((uintptr_t)sceGuGetMemory(16 * 4 + 16) + 15) & ~(uintptr_t)15);
    memset(cl, 0, 16 * 4);
    cl[1] = fill, cl[2] = cl[3] = outline;
    sceGuEnable(GU_TEXTURE_2D);
    sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
    sceGuClutLoad(2, cl);
    sceGuTexMode(GU_PSM_T8, 0, 0, 0);
    sceGuTexImage(0, digits_tw, digits_th, digits_tw, digits2);
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    blend_on();
    SkinV *v = sceGuGetMemory((u32)(2 * n) * sizeof(SkinV));
    float gy = y - f->cap_top * k;
    for (int i = 0; i < n; i++) {
        int d = s[i] - '0';
        if (d < 0 || d > 9) d = 0;
        float u0 = (float)(d * f->cw * 2);
        float gx = x + f->left[s[i] - 32] * k;
        v[2 * i] = (SkinV){u0, 0, gx, gy, 0};
        v[2 * i + 1] = (SkinV){u0 + f->cw * 2, (float)(f->ch * 2), gx + f->cw * k, gy + f->ch * k, 0};
        x += f->adv[s[i] - 32] * k;
    }
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2 * n, 0, v);
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_TEXTURE_2D);
    lay_text(x - w, y, w, hpx, s);
    return 1;
}

/* text broken into lines of at most w pixels at word breaks, lh apart */
static void text_wrap(float x, float y, float w, float sc, const char *s, u32 c, float lh) {
    char line[96];
    while (*s) {
        while (*s == ' ') s++;
        if (!*s) break;
        int cut = 0, e = 0;
        for (;;) {
            while (s[e] && s[e] != ' ') e++; /* the end of the next word */
            if (e >= (int)sizeof line) break;
            memcpy(line, s, (size_t)e), line[e] = 0;
            if (cut && text_w(line, sc) > w) break; /* it does not fit: the line ends before it */
            cut = e;
            if (!s[e]) break;
            e++;
        }
        if (!cut) cut = e < (int)sizeof line ? e : (int)sizeof line - 1;
        memcpy(line, s, (size_t)cut), line[cut] = 0;
        text(x, y, sc, line, c, AL_LEFT, 0);
        s += cut, y += lh;
    }
}

/* the scene's stage behind the 3D preview: a darker pane of the backdrop, as the game's own model
 * stages sit on the dimmed top screen */
static void stage(void) {
    rrect(8, 42, 188, 206, 5, 0x60401808, 0x90401808); /* from 4 px under the title's line (33..37) */
    lay_box(208, 30, 264, 218); /* the panel the right side's groups centre in (drawn as nothing; the audit's margin check) */
}

/* the DS top screen's 3D in the scene box, whole and as large as the box allows: the DS frame's
 * empty top band is cropped (the name sits there), its sides are kept so the model and the
 * turntable are never cut */
static void scene_box(void (*draw3d)(const Place *)) {
    const float s = 0.86f;
    Place p = {102 - 128 * s, 248 - 192 * s, s, s};
    sceGuScissor(8, 42, 188, 206);
    draw3d(&p);
    sceGuScissor(0, 0, 480, 272);
}

/* the D-pad's left/right as a footer hint at the left: two arrows and a word */
static void arrows_hint(const char *what) {
    float x = 40, cy = 264; /* right of the return strip's arrow, in its lettering's navy */
    for (int t = 0; t < 6; t++) {
        rect(x + t, cy - t * 0.9f, 1, t * 1.8f + 1, C_DEEP);
        rect(x + 22 - t, cy - t * 0.9f, 1, t * 1.8f + 1, C_DEEP);
    }
    text_raw(x + 30, (float)(int)(cy - text_cap_h(1) / 2 + 0.5f), 1, what, C_DEEP);
}
