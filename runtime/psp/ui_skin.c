/* The game's own menu art for the look layer (#included by ui_look.c): cells (NCER over NCGR and
 * NCLR) and BG screens (NSCR) read from the player's image at run time. A piece stays in the game's
 * own form, 8-bit palette indices with its palette as the CLUT, plus an EPX 2x copy of the indices
 * for drawing it larger (the GE filters after the CLUT lookup, so in-between sizes stay smooth).
 * Nothing of the game is in our files: names only. */

/* a scene's archives: the language one ("Menu_us.carc", the menus' lettering) over the base one */
typedef struct {
    Narc base, lang;
    int has_base, has_lang;
} SkinArc;

static int skin_open(SkinArc *s, const char *stem) { /* "data/Scene/Menu" */
    static const char *const langs[] = {"_us", "_ge", "_fr", "_es", "_it"};
    char p[64];
    memset(s, 0, sizeof *s);
    snprintf(p, sizeof p, "%s.carc", stem);
    s->has_base = narc_open(&s->base, p);
    for (int i = 0; i < 5 && !s->has_lang; i++) {
        snprintf(p, sizeof p, "%s%s.carc", stem, langs[i]);
        s->has_lang = narc_open(&s->lang, p);
        if (!s->has_lang && s->lang.data) free(s->lang.data), s->lang.data = 0;
    }
    return s->has_base || s->has_lang;
}

static void skin_close(SkinArc *s) {
    if (s->base.data) free(s->base.data);
    if (s->lang.data) free(s->lang.data);
    memset(s, 0, sizeof *s);
}

static const u8 *skin_file(const SkinArc *s, const char *name, u32 *n) {
    const u8 *f = s->has_lang ? narc_file(&s->lang, name, n) : 0;
    return f ? f : s->has_base ? narc_file(&s->base, name, n) : 0;
}

static u32 bgr555(u32 c) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return 0xFF000000u | (b << 3 | b >> 2) << 16 | (g << 3 | g >> 2) << 8 | (r << 3 | r >> 2);
}

/* one texel of a character (tile) block, 4 or 8 bpp */
static u32 chr_px(const u8 *chr, u32 chr_n, int bpp8, u32 tile, int x, int y) {
    if (bpp8) {
        u32 at = tile * 64 + (u32)y * 8 + (u32)x;
        return at < chr_n ? chr[at] : 0;
    }
    u32 at = tile * 32 + (u32)y * 4 + (u32)x / 2;
    if (at >= chr_n) return 0;
    return x & 1 ? chr[at] >> 4 : chr[at] & 15;
}

/* a piece of the game's art: w x h indices (w padded to 16, the GE's minimum row), cw the picture's
 * own width; px2 the 2x copy (2w x 2h); clut 256 colours, 0 transparent; ox, oy where a cell's origin
 * falls in the picture */
typedef struct {
    u8 *px, *px2;
    u32 *clut;
    int w, h, cw, ox, oy;
    short vx0, vy0, vx1, vy1; /* the visible part (opaque texels), x1/y1 exclusive */
} SkinCell;

static u32 skin_up_us, skin_held; /* the 2x copies' share of the composing time; bytes the pieces hold */

/* EPX on the indices (diagonal edges kept smooth, not doubled into steps) */
static void skin_epx(const u8 *src, int w, int h, u8 *dst) {
    int dw = w * 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            u8 p = src[y * w + x];
            u8 a = y ? src[(y - 1) * w + x] : p, d = y + 1 < h ? src[(y + 1) * w + x] : p;
            u8 c = x ? src[y * w + x - 1] : p, b = x + 1 < w ? src[y * w + x + 1] : p;
            u8 e0 = p, e1 = p, e2 = p, e3 = p;
            if (c == a && c != d && a != b) e0 = a;
            if (a == b && a != c && b != d) e1 = b;
            if (d == c && d != b && c != a) e2 = c;
            if (b == d && b != a && d != c) e3 = d;
            u8 *o = dst + (y * 2) * dw + x * 2;
            o[0] = e0, o[1] = e1, o[dw] = e2, o[dw + 1] = e3;
        }
}

/* the 2x copy of a piece already read (made at load, freed for a race, made again from memory after it) */
static void skin_make_up(SkinCell *c) {
    if (!c->px || c->px2 || c->w * 2 > 512 || c->h * 2 > 512 || !(c->px2 = memalign(16, (u32)c->w * c->h * 4))) return;
    u32 t0 = sceKernelGetSystemTimeLow();
    skin_epx(c->px, c->w, c->h, c->px2);
    sceKernelDcacheWritebackRange(c->px2, (u32)c->w * c->h * 4);
    skin_held += (u32)c->w * c->h * 4;
    skin_up_us += sceKernelGetSystemTimeLow() - t0;
}

/* give back a piece's 2x copy, or all of it */
static void skin_drop(SkinCell *c, int all) {
    if (c->px2) free(c->px2), c->px2 = 0, skin_held -= (u32)c->w * c->h * 4;
    if (all && c->px) {
        free(c->px), free(c->clut);
        skin_held -= (u32)c->w * c->h + 256 * 4;
        memset(c, 0, sizeof *c);
    }
}

static int skin_finish(SkinCell *c, int up) {
    c->vx0 = (short)c->cw, c->vy0 = (short)c->h, c->vx1 = c->vy1 = 0;
    for (int y = 0; y < c->h; y++)
        for (int x = 0; x < c->cw; x++)
            if (c->px[y * c->w + x]) {
                if (x < c->vx0) c->vx0 = (short)x;
                if (x >= c->vx1) c->vx1 = (short)(x + 1);
                if (y < c->vy0) c->vy0 = (short)y;
                if (y >= c->vy1) c->vy1 = (short)(y + 1);
            }
    sceKernelDcacheWritebackRange(c->px, (u32)c->w * c->h);
    sceKernelDcacheWritebackRange(c->clut, 256 * 4);
    skin_held += (u32)c->w * c->h + 256 * 4;
    if (up) skin_make_up(c);
    return 1;
}

static int skin_alloc(SkinCell *c, int w, int h, const u8 *pal, u32 pal_n) {
    c->w = w < 16 ? 16 : (w + 15) & ~15, c->h = h, c->cw = w;
    c->px = memalign(16, (u32)c->w * h);
    c->clut = memalign(16, 256 * 4);
    if (!c->px || !c->clut) {
        free(c->px), free(c->clut);
        memset(c, 0, sizeof *c);
        return 0;
    }
    memset(c->px, 0, (u32)c->w * h);
    for (u32 i = 0; i < 256; i++) c->clut[i] = i && i < pal_n ? bgr555(le16(pal + i * 2)) : 0;
    return 1;
}

/* a cell of a cell bank, every OBJ composed (the first on top, as the DS draws them), flips and
 * 8 bpp OBJs included. pal_add moves every OBJ's palette (a cell's other states, which the game
 * makes by palette). up: make the 2x copy (pieces drawn larger than 1x) */
static int skin_cell(SkinCell *out, const SkinArc *s, const char *stem, const char *pal_name, int cell, int pal_add, int up) {
    static const u8 ow[3][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}};
    static const u8 oh[3][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}};
    char n[80];
    u32 ncer_n, ncgr_n, nclr_n;
    snprintf(n, sizeof n, "%s.nce.ncer", stem);
    const u8 *ncer = skin_file(s, n, &ncer_n);
    snprintf(n, sizeof n, "%s.nce.ncgr", stem);
    const u8 *ncgr = skin_file(s, n, &ncgr_n);
    if (!ncer) { /* the race's banks are named race_m.NCER over race_m_o.NCGR */
        snprintf(n, sizeof n, "%s.NCER", stem);
        ncer = skin_file(s, n, &ncer_n);
        snprintf(n, sizeof n, "%s_o.NCGR", stem);
        ncgr = skin_file(s, n, &ncgr_n);
    }
    const u8 *nclr = skin_file(s, pal_name, &nclr_n);
    memset(out, 0, sizeof *out);
    if (!ncer || !ncgr || !nclr) return 0;
    const u8 *kbec = nitro_sect(ncer, ncer_n, "KBEC"), *rahc = nitro_sect(ncgr, ncgr_n, "RAHC"),
             *ttlp = nitro_sect(nclr, nclr_n, "TTLP");
    if (!kbec || !rahc || !ttlp) return 0;
    u32 ncells = le16(kbec + 8), esz = le16(kbec + 10) == 1 ? 16 : 8, mapping = le32(kbec + 16);
    if ((u32)cell >= ncells) return 0;
    const u8 *cells = kbec + 8 + le32(kbec + 12);
    const u8 *ce = cells + (u32)cell * esz, *oam = cells + ncells * esz + le32(ce + 4);
    int nobj = le16(ce), x0 = 9999, y0 = 9999, x1 = -9999, y1 = -9999;
    for (int j = 0; j < nobj; j++) {
        u32 a0 = le16(oam + j * 6), a1 = le16(oam + j * 6 + 2);
        int shape = a0 >> 14, size = a1 >> 14, y = a0 & 0xFF, x = a1 & 0x1FF;
        if (shape > 2) continue;
        if (y >= 128) y -= 256;
        if (x >= 256) x -= 512;
        if (x < x0) x0 = x;
        if (y < y0) y0 = y;
        if (x + ow[shape][size] > x1) x1 = x + ow[shape][size];
        if (y + oh[shape][size] > y1) y1 = y + oh[shape][size];
    }
    if (x1 <= x0) return 0;
    const u8 *chr = rahc + 8 + le32(rahc + 28), *pal = ttlp + 8 + le32(ttlp + 20);
    u32 chr_n = le32(rahc + 24), pal_n = le32(ttlp + 16) / 2;
    int chr_bpp8 = le32(rahc + 12) == 4;
    u32 shift = mapping == 4 ? 0 : mapping >> 20; /* 1D: a tile number counts 32 << shift bytes */
    if (!skin_alloc(out, x1 - x0, y1 - y0, pal, pal_n)) return 0;
    for (int j = nobj - 1; j >= 0; j--) {
        u32 a0 = le16(oam + j * 6), a1 = le16(oam + j * 6 + 2), a2 = le16(oam + j * 6 + 4);
        int shape = a0 >> 14, size = a1 >> 14, x = a1 & 0x1FF, y = a0 & 0xFF;
        if (shape > 2) continue;
        if (y >= 128) y -= 256;
        if (x >= 256) x -= 512;
        int bw = ow[shape][size], bh = oh[shape][size], b8 = (a0 & 0x2000) != 0 || chr_bpp8;
        int hf = (a1 >> 12) & 1, vf = (a1 >> 13) & 1;
        u32 bytes = 32u << shift, tile0 = (a2 & 0x3FF) * bytes / (b8 ? 64 : 32), palno = (a2 >> 12) + (u32)pal_add;
        for (int yy = 0; yy < bh; yy++)
            for (int xx = 0; xx < bw; xx++) {
                int sx = hf ? bw - 1 - xx : xx, sy = vf ? bh - 1 - yy : yy;
                u32 t = (u32)(sy / 8) * (mapping == 4 ? 32u : (u32)bw / 8) + (u32)sx / 8;
                u32 v = chr_px(chr, chr_n, b8, tile0 + t, sx & 7, sy & 7);
                if (!v) continue;
                u32 idx = b8 ? v : palno * 16 + v;
                if (idx < 256) out->px[(y - y0 + yy) * out->w + (x - x0 + xx)] = (u8)idx;
            }
    }
    out->ox = -x0, out->oy = -y0;
    return skin_finish(out, up);
}

/* a BG screen (NSCR over its NCGR and NCLR) as a picture; screen pixels (sx, sy, w, h) */
static int skin_screen(SkinCell *out, const SkinArc *s, const char *nscr_name, const char *ncgr_name, const char *nclr_name, int sx, int sy, int w, int h, int up, int pal_add) {
    u32 sn, gn, pn;
    const u8 *nscr = skin_file(s, nscr_name, &sn), *ncgr = skin_file(s, ncgr_name, &gn), *nclr = skin_file(s, nclr_name, &pn);
    memset(out, 0, sizeof *out);
    if (!nscr || !ncgr || !nclr) return 0;
    const u8 *nrcs = nitro_sect(nscr, sn, "NRCS"), *rahc = nitro_sect(ncgr, gn, "RAHC"), *ttlp = nitro_sect(nclr, pn, "TTLP");
    if (!nrcs || !rahc || !ttlp) return 0;
    int scw = (int)le16(nrcs + 8), sch = (int)le16(nrcs + 10);
    u32 map_n = le32(nrcs + 16);
    const u8 *map = nrcs + 20;
    const u8 *chr = rahc + 8 + le32(rahc + 28), *pal = ttlp + 8 + le32(ttlp + 20);
    u32 chr_n = le32(rahc + 24), pal_n = le32(ttlp + 16) / 2;
    int b8 = le32(rahc + 12) == 4;
    if (!skin_alloc(out, w, h, pal, pal_n)) return 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int X = sx + x, Y = sy + y;
            if (X >= scw || Y >= sch) continue;
            u32 i = (u32)(Y / 8) * (u32)(scw / 8) + (u32)(X / 8);
            if (i * 2 + 1 >= map_n) continue;
            u32 e = le16(map + i * 2), t = e & 0x3FF;
            int cx = X & 7, cy = Y & 7;
            if (e & 0x400) cx = 7 - cx;
            if (e & 0x800) cy = 7 - cy;
            u32 v = chr_px(chr, chr_n, b8, t, cx, cy);
            if (!v) continue;
            u32 idx = b8 ? v : ((e >> 12) + (u32)pal_add) * 16 + v;
            if (idx < 256) out->px[y * out->w + x] = (u8)idx;
        }
    return skin_finish(out, up);
}

/* the piece's texture bound: its 2x copy when drawn larger than the art (scale > 1.05), else 1x;
 * returns the texel scale (1 or 2) */
static int skin_linear; /* the bound picture is filtered (drawn scaled) */
static float skin_bind(const SkinCell *c, float scale) {
    u32 *cl = (u32 *)(((uintptr_t)sceGuGetMemory(256 * 4 + 16) + 15) & ~(uintptr_t)15);
    memcpy(cl, c->clut, 256 * 4); /* in the display list: read when the list runs */
    sceGuEnable(GU_TEXTURE_2D);
    sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
    sceGuClutLoad(32, cl);
    sceGuTexMode(GU_PSM_T8, 0, 0, 0);
    float m = 1;
    if (c->px2 && scale > 1.05f) {
        ge_tex(c->px2, c->w * 2, c->h * 2, c->w * 2);
        m = 2;
    } else {
        ge_tex(c->px, c->w, c->h, c->w);
    }
    sceGuTexFunc(GU_TFX_REPLACE, GU_TCC_RGBA);
    int exact = scale == 1;
    skin_linear = !exact;
    sceGuTexFilter(exact ? GU_NEAREST : GU_LINEAR, exact ? GU_NEAREST : GU_LINEAR);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    blend_on();
    return m;
}

static void skin_unbind(void) {
    sceGuDisable(GU_BLEND);
    sceGuDisable(GU_TEXTURE_2D);
}

typedef struct {
    float u, v, x, y, z;
} SkinV;

/* the piece's texels (u0, v0)-(u1, v1) at (x, y), w x h on screen, in strips 64 texels wide (the GE
 * samples wide sprites faster in narrow strips) */
static void skin_quad(float m, float u0, float v0, float u1, float v1, float x, float y, float w, float h) {
    int strips = (int)((u1 - u0 + 63) / 64);
    if (strips < 1) return;
    SkinV *v = sceGuGetMemory((u32)(2 * strips) * sizeof(SkinV));
    for (int i = 0; i < strips; i++) {
        float a = u0 + i * 64.0f, b = a + 64 > u1 ? u1 : a + 64;
        /* filtered, a quad's outer texels are sampled half a texel in: at the picture's right edge the
         * GE read on into the next row (the stride is the picture's width), the lettering's left edge
         * showing as a thin line at the end of RECORDS' GRAND PRIX */
        float in = skin_linear ? 0.5f : 0;
        float ta = a * m + (i == 0 ? in : 0), tb = b * m - (i == strips - 1 ? in : 0);
        v[2 * i] = (SkinV){ta, v0 * m + in, x + w * (a - u0) / (u1 - u0), y, 0};
        v[2 * i + 1] = (SkinV){tb, v1 * m - in, x + w * (b - u0) / (u1 - u0), y + h, 0};
    }
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2 * strips, 0, v);
}

/* the whole picture at (x, y), w x h on screen */
static void skin_draw(const SkinCell *c, float x, float y, float w, float h) {
    if (!c || !c->px) return;
    float m = skin_bind(c, w / c->cw > h / c->h ? w / c->cw : h / c->h);
    skin_quad(m, 0, 0, (float)c->cw, (float)c->h, x, y, w, h);
    skin_unbind();
    float kx = w / c->cw, ky = h / c->h;
    if (!lay_shadow) lay_cell(x + c->vx0 * kx, y + c->vy0 * ky, (c->vx1 - c->vx0) * kx, (c->vy1 - c->vy0) * ky);
}

/* a cell at scale k with the centre of its visible part at (cx, cy): pieces whose art is not centred
 * on their origin (the arrows, the cup icons) line up by what is seen */
static void skin_center_draw(const SkinCell *c, float cx, float cy, float k) {
    if (!c || !c->px) return;
    skin_draw(c, cx - (c->vx0 + c->vx1) * k / 2, cy - (c->vy0 + c->vy1) * k / 2, c->cw * k, c->h * k);
}

/* a cell at scale k with its origin at (x, y) */
static void skin_cell_draw(const SkinCell *c, float x, float y, float k) {
    if (!c || !c->px) return;
    skin_draw(c, x - c->ox * k, y - c->oy * k, c->cw * k, c->h * k);
}
