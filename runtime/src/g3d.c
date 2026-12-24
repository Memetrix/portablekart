/* Models the game draws through NNS G3D, walked natively.
 *
 * NNS_G3dDraw interprets a model's structure commands (SBC): node visibility, matrix stack
 * restores, materials, shapes and joint transforms, sending matrices, material state and display
 * lists to the 3D engine. On the DS that walk is cheap; recompiled, it costs the PSP several ms a
 * frame. Here it is C over the same data in guest memory. The render state (the SDK's RS) stays in
 * guest memory where the game keeps it, and everything the game's code writes is written the same
 * way, so the game's own code can still run in the middle of a model: animation decoders,
 * callbacks, and the structure commands not done here (billboards, envelopes, environment and
 * projection maps, any handler the game replaced). Commands go straight to the GX front end
 * instead of through the game's FIFO writes and DMA.
 *
 * The same commands come out in the same order: MKDS_G3D=check (host) draws every model both ways
 * from the same memory and compares the commands and the memory afterwards. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "gx.h"
#include "assets.h"

/* --- the game's G3D in this ROM ----------------------------------------------------------------- */

#define A_SBC_TABLE 0x0216196Cu  /* structure command handlers, by opcode */
#define A_MAT_TABLE 0x0216187Cu  /* material handlers, by item tag */
#define A_SHP_TABLE 0x0216188Cu  /* shape handlers, by item tag */
#define A_TBL_SCALE 0x02161850u  /* joint scale readers, by scaling rule */
#define A_TBL_JNTMTX 0x02161844u /* joint matrix senders, by scaling rule */
#define A_TBL_TEXMTX 0x0216185Cu /* texture matrix senders, by texture matrix mode */
#define A_RS 0x021704E0u         /* NNS_G3dRS: the render state of the model being drawn */
#define A_MATCACHE 0x021704E4u   /* material results kept across models (0x38 each) */
#define A_GLB 0x0217027Cu        /* NNS_G3dGlb: default material colours (+0x94, +0x98), polygon attr (+0x9C) */
#define A_INVSCALE 0x021712F0u   /* per node, 0x18 each: inverse scale (Maya scale compensation) */
#define A_GEBUF 0x021731E4u      /* the G3D command buffer, when one is set */
#define A_DMA_BUSY 0x021731E8u   /* display list DMA running */
#define A_DMA_NO 0x0216F054u     /* the G3D display list DMA channel (-1: none) */
#define A_PIVOT 0x02152C0Cu      /* pivot-compressed rotations: where A, B, +-B, +-A go, 4 per pivot */
#define A_MATMASK 0x02152BECu    /* colour bits a material sets, by three of its flags */

#define H_NOP 0x01FF8CC4u
#define H_RET 0x01FF8C98u
#define H_NODE 0x01FF8B98u
#define H_MTX 0x01FF8B08u
#define H_MAT 0x01FF86B4u
#define H_SHP 0x01FF85D0u
#define H_NODEDESC 0x01FF8220u
#define H_POSSCALE 0x01FF81B4u
#define H_MAT_DEFAULT 0x01FF8738u
#define H_SHP_DEFAULT 0x01FF8648u
#define F_SCALE_BASIC 0x02015EB8u
#define F_SCALE_MAYA 0x01FF9940u
#define F_JNTMTX_BASIC 0x02015EF4u
#define F_JNTMTX_MAYA 0x01FF9A94u
#define F_TEXMTX_MAYA 0x01FF9320u
#define F_DRAW_INTERNAL 0x01FF8E64u

/* NNSG3dRenderObj */
enum { RO_FLAG = 0x00, RO_MDL = 0x04, RO_ANMMAT = 0x08, RO_BLENDMAT = 0x0C, RO_ANMJNT = 0x10, RO_BLENDJNT = 0x14,
       RO_ANMVIS = 0x18, RO_BLENDVIS = 0x1C, RO_CB = 0x20, RO_CBCMD = 0x24, RO_CBTIMING = 0x25, RO_CBINIT = 0x28,
       RO_USERSBC = 0x30, RO_RECJNT = 0x34, RO_RECMAT = 0x38, RO_HINTMAT = 0x3C, RO_HINTJNT = 0x44, RO_HINTVIS = 0x4C };
/* NNSG3dRS (0x188 bytes) */
enum { RS_C = 0x00, RS_RO = 0x04, RS_FLAG = 0x08, RS_CB = 0x0C, RS_CBT = 0x8C, RS_NODE = 0xAC, RS_MAT = 0xAD,
       RS_NODEDESC = 0xAE, RS_MATRES = 0xB0, RS_JNTRES = 0xB4, RS_VISRES = 0xB8, RS_MATCACHED = 0xBC,
       RS_SCALEONE = 0xC4, RS_NODEINFO = 0xD4, RS_MATS = 0xD8, RS_SHPS = 0xDC, RS_POSSCALE = 0xE0,
       RS_INVPOSSCALE = 0xE4, RS_FSCALE = 0xE8, RS_FJNTMTX = 0xEC, RS_FTEXMTX = 0xF0, RS_TMPMAT = 0xF4,
       RS_TMPJNT = 0x12C, RS_TMPVIS = 0x184, RS_SIZE = 0x188 };
/* RS flags */
enum { F_VISIBLE = 1, F_MAT_HIDDEN = 2, F_NODE_SET = 4, F_MAT_SET = 8, F_NODEDESC_SET = 0x10, F_RETURN = 0x20,
       F_CB_SKIP = 0x40, F_RECORD = 0x80, F_NOGECMD = 0x100, F_SKIP_DRAW = 0x200, F_SKIP_MTXCALC = 0x400 };
/* joint result (0x58): flag, scale, scaleEx0, scaleEx1, rot 3x3, trans */
enum { J_FLAG = 0x00, J_SCALE = 0x04, J_SCALEEX0 = 0x10, J_SCALEEX1 = 0x1C, J_ROT = 0x28, J_TRANS = 0x4C };
enum { JF_SCALE_ONE = 1, JF_ROT_ZERO = 2, JF_TRANS_ZERO = 4, JF_SCALEEX0_ONE = 8, JF_SCALEEX1_ONE = 0x10,
       JF_MAYA_SSC = 0x20 };
/* material result (0x38) */
enum { M_FLAG = 0x00, M_COLOR0 = 0x04, M_COLOR1 = 0x08, M_ATTR = 0x0C, M_TEXIMG = 0x10, M_PLTT = 0x14,
       M_SCALES = 0x18, M_SCALET = 0x1C, M_SIN = 0x20, M_COS = 0x22, M_TRANSS = 0x24, M_TRANST = 0x28,
       M_ORIGW = 0x2C, M_ORIGH = 0x2E, M_MAGW = 0x30, M_MAGH = 0x34 };

/* --- guest memory -------------------------------------------------------------------------------- */

/* host pointer for main RAM or DTCM (everything the walk touches lives there; checked at entry) */
static inline u8 *gp(u32 a) {
    return a - 0x027E0000u < 0x4000u ? g_dtcm + (a - 0x027E0000u) : g_main + (a & 0x3FFFFFu);
}
static inline int in_ram(u32 a) { return (a >> 22) == (0x02000000u >> 22) || a - 0x027E0000u < 0x4000u; }

#define G8(a) (*(u8 *)gp(a))
#define G16(a) (*(u16 *)gp(a))
#define GS16(a) (*(s16 *)gp(a))
#define G32(a) (*(u32 *)gp(a))
#define GS32(a) (*(s32 *)gp(a))

/* --- guest calls ---------------------------------------------------------------------------------- */

static Cpu *gc;  /* the CPU context drawing */
static u32 gsp;  /* guest stack pointer for calls: below the frames the game's own walk would have */

static u32 call(u32 fn, u32 ret, u32 a0, u32 a1, u32 a2, u32 a3) {
    Cpu *c = gc;
    c->r[0] = a0, c->r[1] = a1, c->r[2] = a2, c->r[3] = a3;
    c->r[13] = gsp;
    c->r[14] = ret;
    call_guest(c, fn);
    return c->r[0];
}

/* --- command output ------------------------------------------------------------------------------- */

int g_g3d;          /* 0: the game's own walk; 1: native; 2: both, compared (host) */
static int capture; /* commands are recorded, not executed (check mode) */
static u32 *cap;
static u32 cap_n, cap_max;

static void cap_put(u32 w) {
    if (cap_n == cap_max) {
        cap_max = cap_max ? cap_max * 2 : 4096;
        cap = realloc(cap, cap_max * 4);
    }
    cap[cap_n++] = w;
}

/* Commands the game keeps in its command buffer while a display list DMA runs go out before
 * anything else (NNS's flush): here no DMA runs, so nothing is buffered after that. */
static void buf_flush(void) {
    u32 buf = G32(A_GEBUF);
    if (buf && G32(buf)) {
        gx_fifo_block((const u32 *)gp(buf + 4), G32(buf));
        G32(buf) = 0;
    }
}

/* NNS_G3dGeBufferOP_N: packed commands and their parameters */
static void ge_op(u32 cmds, const u32 *p, u32 n) {
    if (capture) {
        cap_put(1), cap_put(cmds), cap_put(n);
        for (u32 i = 0; i < n; i++) cap_put(p[i]);
        return;
    }
    buf_flush();
    gx_packed(cmds, p, n);
}

/* NNS_G3dGeSendDL: small lists through the command path, the rest as the DMA would send them; owner
 * is the model whose shape it is (its list is not re-checked at every draw), or NULL */
static void ge_dl(u32 addr, u32 size, const void *owner) {
    /* (the SDK sends small lists through the command port instead of DMA; a model's shape goes to the
     * list cache either way, so even a small one is drawn by the GE, not vertex by vertex) */
    if ((size < 0x100 || G32(A_DMA_NO) == 0xFFFFFFFFu) && (capture || !owner)) {
        ge_op(G32(addr), (const u32 *)gp(addr + 4), (size >> 2) - 1);
        return;
    }
    if (capture) {
        cap_put(2), cap_put(addr), cap_put(size);
        return;
    }
    buf_flush();
    gx_fifo_dl_owned(addr, (const u32 *)gp(addr), size >> 2, owner);
}

/* the game's own calls into the two (handlers and callbacks that run as game code, and the check's
 * reference walk) */
void HLE_G3dGeOp(Cpu *c) {
    if ((g_g3d == 1 || capture) && in_ram(c->r[1]) && c->r[2] <= 64) {
        u32 n = c->r[2], p[64];
        for (u32 i = 0; i < n; i++) p[i] = G32(c->r[1] + 4 * i);
        ge_op(c->r[0], p, n);
        return;
    }
    F_01FF9048(c);
}

void HLE_G3dGeDl(Cpu *c) {
    if ((g_g3d == 1 || capture) && in_ram(c->r[0])) {
        ge_dl(c->r[0], c->r[1], 0);
        return;
    }
    F_01FF9144(c);
}

/* --- the walk -------------------------------------------------------------------------------------- */

static u8 *rs;   /* host view of the render state */
static u32 rsa;  /* its guest address */
static const NrModel *cur_model; /* the model being walked, by its names (assets.c) */

#define RS8(o) (rs[o])
#define RS32(o) (*(u32 *)(rs + (o)))

/* entry o of an NNS dictionary at d: the data unit (here always an offset from base) */
static inline u32 dict_off(u32 d, u32 i) {
    u32 e = d + G16(d + 6);
    return G32(e + 4 + G16(e) * i);
}

/* a structure-command callback at timing C (the only timing these handlers check) */
static inline void cb_c(int cmd, int timing, u32 ret) {
    if (timing != 3) return;
    RS32(RS_FLAG) &= ~F_CB_SKIP;
    call(RS32(RS_CB + 4 * cmd), ret, rsa, 0, 0, 0);
}

static inline int cb_timing(int cmd) { return RS32(RS_CB + 4 * cmd) ? RS8(RS_CBT + cmd) : 0; }

static void sbc_nop(void) {
    if (RS32(RS_CB + 0)) call(RS32(RS_CB + 0), 0x01FF8CDCu, rsa, 0, 0, 0);
    RS32(RS_C) += 1;
}

static void sbc_ret(void) {
    if (RS32(RS_CB + 4)) call(RS32(RS_CB + 4), 0x01FF8CB0u, rsa, 0, 0, 0);
    RS32(RS_FLAG) |= F_RETURN;
}

static void sbc_node(void) {
    if (!(RS32(RS_FLAG) & F_SKIP_DRAW)) {
        u32 c = RS32(RS_C);
        u32 node = G8(c + 1);
        RS8(RS_NODE) = (u8)node;
        RS32(RS_FLAG) |= F_NODE_SET;
        RS32(RS_VISRES) = rsa + RS_TMPVIS;
        int timing = cb_timing(2);
        u32 ro = RS32(RS_RO);
        int done = 0;
        u32 anm = G32(ro + RO_ANMVIS);
        if (anm && (G32(ro + RO_HINTVIS + 4 * (node >> 5)) & (1u << (node & 31))))
            done = call(G32(ro + RO_BLENDVIS), 0x01FF8C20u, RS32(RS_VISRES), anm, node, 0) != 0;
        if (!done) G32(RS32(RS_VISRES)) = G8(RS32(RS_C) + 2) & 1;
        if (G32(RS32(RS_VISRES))) RS32(RS_FLAG) |= F_VISIBLE;
        else RS32(RS_FLAG) &= ~F_VISIBLE;
        cb_c(2, timing, 0x01FF8C80u);
    }
    RS32(RS_C) += 3;
}

static void sbc_mtx(void) {
    u32 f = RS32(RS_FLAG);
    if (!(f & F_SKIP_DRAW) && (f & F_VISIBLE)) {
        int timing = cb_timing(3);
        u32 idx = G8(RS32(RS_C) + 1);
        if (!(RS32(RS_FLAG) & F_NOGECMD)) ge_op(0x14, &idx, 1);
        cb_c(3, timing, 0x01FF8B80u);
    }
    RS32(RS_C) += 2;
}

static void sbc_posscale(u32 variant) {
    u32 f = RS32(RS_FLAG);
    if (!(f & F_NOGECMD) && !(f & F_SKIP_DRAW)) {
        u32 s = variant ? RS32(RS_INVPOSSCALE) : RS32(RS_POSSCALE);
        u32 p[3] = {s, s, s};
        ge_op(0x1B, p, 3);
    }
    RS32(RS_C) += 1;
}

/* fixed-point divide as FX_DivAsync/FX_GetDivResult leave it: round((num << 32) / den >> 20), and the
 * divider registers as they would be after it */
static s32 fx_div(s32 num, s32 den) {
    u32 r0 = (u32)num, r1 = (u32)den, r2, r3, r12;
    HLEI_FX_DivAsync(&r0, &r1, &r2, &r3, &r12);
    HLEI_FX_GetDivResult(&r0, &r1, &r2, &r3, &r12);
    return (s32)r0;
}

static inline s32 mulfx(s32 a, s32 b) { return (s32)(((s64)a * b) >> 12); }
static inline s32 mul8(s32 a, s32 b) { return (s32)(((s64)a * b) >> 8); }

/* texture matrix (Maya mode) for a material result m: MTX_MODE texture, load or multiply, back to
 * position-and-vector */
static void texmtx_maya(u32 m) {
    s32 t[16] = {0};
    t[15] = 0x1000;
    u32 fl = G32(m + M_FLAG);
    s32 sS = GS32(m + M_SCALES), sT = GS32(m + M_SCALET), tS = GS32(m + M_TRANSS), tT = GS32(m + M_TRANST);
    s32 sn = GS16(m + M_SIN), cs = GS16(m + M_COS);
    s32 w = G16(m + M_ORIGW), h = G16(m + M_ORIGH);
    switch (fl & 7) {
    case 7: /* identity */
        t[0] = 0x1000, t[5] = 0x1000;
        break;
    case 6: /* scale */
        t[0] = sS, t[5] = sT;
        t[13] = (s32)((u32)((0x2000 - 2 * sT) * h) << 3);
        break;
    case 3: /* translation */
        t[0] = t[5] = 0x1000;
        t[12] = (s32)((u32)(-(tS * w)) << 4);
        t[13] = (s32)((u32)(h * tT) << 4);
        break;
    case 2: /* scale, translation */
        t[0] = sS, t[5] = sT;
        t[12] = -mul8(sS, tS) * w;
        t[13] = h * mul8(sT, tT) + (s32)((u32)(h * (0x2000 - 2 * sT)) << 3);
        break;
    case 5: { /* rotation */
        s32 hw = fx_div(h << 12, w << 12);
        t[0] = t[5] = cs;
        t[1] = (-sn * hw) >> 12;
        s32 wh = fx_div(w << 12, h << 12);
        t[12] = (s32)((u32)((0x1000 - (sn + cs)) * w) << 3);
        t[13] = (s32)((u32)((sn - cs + 0x1000) * h) << 3);
        t[4] = (sn * wh) >> 12;
        break;
    }
    case 1: { /* rotation, translation */
        s32 hw = fx_div(h << 12, w << 12);
        t[0] = t[5] = cs;
        t[1] = (-sn * hw) >> 12;
        s32 wh = fx_div(w << 12, h << 12);
        t[12] = (s32)((u32)(w * (0x1000 - (sn + cs))) << 3) - (s32)((u32)(tS * w) << 4);
        t[13] = (s32)((u32)(h * (sn - cs + 0x1000)) << 3) + (s32)((u32)(tT * h) << 4);
        t[4] = (sn * wh) >> 12;
        break;
    }
    case 4: { /* scale, rotation */
        s32 hw = fx_div(h << 12, w << 12);
        s32 sc = mulfx(sS, cs), ss = mulfx(sS, sn), ts = mulfx(sT, sn), tc = mulfx(sT, cs);
        t[0] = sc, t[5] = tc;
        t[1] = (-ts * hw) >> 12;
        s32 wh = fx_div(w << 12, h << 12);
        t[12] = (s32)((u32)((sS - (ss + sc)) * w) << 3);
        t[13] = (s32)((u32)((ts - tc - sT + 0x2000) * h) << 3);
        t[4] = (ss * wh) >> 12;
        break;
    }
    default: { /* scale, rotation, translation */
        s32 hw = fx_div(h << 12, w << 12);
        s32 sc = mulfx(sS, cs), ss = mulfx(sS, sn), ts = mulfx(sT, sn), tc = mulfx(sT, cs);
        t[0] = sc, t[5] = tc;
        t[1] = (-ts * hw) >> 12;
        s32 wh = fx_div(w << 12, h << 12);
        t[12] = (s32)((u32)(w * (sS - (ss + sc))) << 3) - w * mul8(sS, tS);
        t[13] = h * mul8(sT, tT) + (s32)((u32)(h * (ts - tc - sT + 0x2000)) << 3);
        t[4] = (ss * wh) >> 12;
        break;
    }
    }
    s32 mw = GS32(m + M_MAGW), mh = GS32(m + M_MAGH);
    if (mw != 0x1000) t[0] = mulfx(t[0], mw), t[1] = mulfx(t[1], mw), t[12] = mulfx(t[12], mw);
    if (mh != 0x1000) t[4] = mulfx(t[4], mh), t[5] = mulfx(t[5], mh), t[13] = mulfx(t[13], mh);
    u32 p[18];
    p[0] = 3;
    memcpy(&p[1], t, sizeof t);
    p[17] = 2;
    ge_op((fl & 8) ? 0x00101610u : 0x00101810u, p, 18);
}

/* the default material handler: the result (from the record, the cache, or computed from the material
 * and its animation), then DIF_AMB, SPE_EMI, POLYGON_ATTR, TEXIMAGE_PARAM, PLTT_BASE and the texture matrix */
static void mat_default(u32 variant, u32 md, u32 idx) {
    RS8(RS_MAT) = (u8)idx;
    RS32(RS_FLAG) |= F_MAT_SET;
    RS32(RS_MATRES) = rsa + RS_TMPMAT;
    int timing = cb_timing(4);
    u32 ro = RS32(RS_RO);
    u32 rec = G32(ro + RO_RECMAT);
    u32 bit = 1u << (idx & 31), word = RS_MATCACHED + 4 * (idx >> 5);
    u32 r;
    if (rec && !(RS32(RS_FLAG) & F_RECORD)) {
        r = rec + idx * 0x38; /* playback */
        goto send;
    }
    if ((variant == 0x20 || variant == 0x40) && (RS32(word) & bit)) {
        r = (rec ? rec : A_MATCACHE) + idx * 0x38;
        goto send;
    }
    if (rec) {
        RS32(word) |= bit;
        r = rec + idx * 0x38;
    } else if (variant == 0x40) {
        RS32(word) |= bit;
        r = A_MATCACHE + idx * 0x38;
    } else {
        r = rsa + RS_TMPMAT;
    }
    {
        G32(r + M_FLAG) = 0;
        u32 mats = RS32(RS_MATS);
        u32 md2 = mats + dict_off(mats + 4, idx);
        if (G16(md2 + 0x1E) & 0x20) G32(r + M_FLAG) |= 0x20;
        u32 mf = G16(md + 0x1E);
        u32 mask = G32(A_MATMASK + 4 * ((mf >> 6) & 7));
        G32(r + M_COLOR0) = (G32(A_GLB + 0x94) & ~mask) | (G32(md + 4) & mask);
        mask = G32(A_MATMASK + 4 * ((mf >> 9) & 7));
        G32(r + M_COLOR1) = (G32(A_GLB + 0x98) & ~mask) | (G32(md + 8) & mask);
        u32 am = G32(md + 0x10);
        G32(r + M_ATTR) = (G32(A_GLB + 0x9C) & ~am) | (G32(md + 0xC) & am);
        G32(r + M_TEXIMG) = G32(md + 0x14);
        G32(r + M_PLTT) = G16(md + 0x1C);
        mf = G16(md + 0x1E);
        if (mf & 1) { /* texture SRT */
            u32 p = md + 0x2C;
            if (mf & 2) G32(r + M_FLAG) |= 1;
            else G32(r + M_SCALES) = G32(p), G32(r + M_SCALET) = G32(p + 4), p += 8;
            if (G16(md + 0x1E) & 4) G32(r + M_FLAG) |= 2;
            else G16(r + M_SIN) = G16(p), G16(r + M_COS) = G16(p + 2), p += 4;
            if (!(G16(md + 0x1E) & 8)) G32(r + M_TRANSS) = G32(p), G32(r + M_TRANST) = G32(p + 4);
            else G32(r + M_FLAG) |= 4;
            G32(r + M_FLAG) |= 8;
        }
        u32 anm = G32(ro + RO_ANMMAT);
        if (anm && (G32(ro + RO_HINTMAT + 4 * (idx >> 5)) & bit))
            call(G32(ro + RO_BLENDMAT), 0x01FF89ECu, r, anm, idx, 0);
        if (G32(r + M_FLAG) & 0x18) {
            G16(r + M_ORIGW) = G16(md + 0x20);
            G16(r + M_ORIGH) = G16(md + 0x22);
            G32(r + M_MAGW) = G32(md + 0x24);
            G32(r + M_MAGH) = G32(md + 0x28);
        }
    }
send:
    RS32(RS_MATRES) = r;
    {
        u32 attr = G32(r + M_ATTR);
        if (attr & 0x1F0000) {
            if (G32(r + M_FLAG) & 0x20) G32(r + M_ATTR) = attr & ~0x1F0000u; /* wireframe */
            RS32(RS_FLAG) &= ~F_MAT_HIDDEN;
            if (!(RS32(RS_FLAG) & F_NOGECMD)) {
                u32 p[6] = {G32(r + M_COLOR0), G32(r + M_COLOR1), G32(r + M_ATTR), 0x00002B2Au, G32(r + M_TEXIMG),
                            G32(r + M_PLTT)};
                ge_op(0x00293130u, p, 6);
                if (!capture) gx_set_tag(cur_model && idx < (u32)cur_model->nmat ? &cur_model->mats[idx] : 0);
                if (G32(r + M_FLAG) & 0x18) {
                    u32 f = RS32(RS_FTEXMTX);
                    if (f == F_TEXMTX_MAYA) texmtx_maya(r);
                    else call(f, 0x01FF8AB0u, r, 0, 0, 0);
                }
            }
        } else {
            RS32(RS_FLAG) |= F_MAT_HIDDEN;
        }
    }
    cb_c(4, timing, 0x01FF8AE8u);
}

static void sbc_mat(u32 variant) {
    u32 f = RS32(RS_FLAG);
    if (!(f & F_SKIP_DRAW)) {
        u32 idx = G8(RS32(RS_C) + 1);
        if ((f & F_VISIBLE) || !(f & F_MAT_SET) || idx != RS8(RS_MAT)) {
            u32 mats = RS32(RS_MATS);
            u32 md = mats + dict_off(mats + 4, idx);
            u32 h = G32(A_MAT_TABLE + 4 * G16(md));
            if (h == H_MAT_DEFAULT) mat_default(variant, md, idx);
            else call(h, 0x01FF8720u, rsa, variant, md, idx);
        }
    }
    RS32(RS_C) += 2;
}

static void sbc_shp(u32 variant) {
    u32 f = RS32(RS_FLAG);
    if (!(f & F_SKIP_DRAW) && (f & F_VISIBLE) && !(f & F_MAT_HIDDEN)) {
        u32 idx = G8(RS32(RS_C) + 1);
        u32 shps = RS32(RS_SHPS);
        u32 sd = shps + dict_off(shps, idx);
        u32 h = G32(A_SHP_TABLE + 4 * G16(sd));
        if (h == H_SHP_DEFAULT) {
            int timing = cb_timing(5);
            if (!(RS32(RS_FLAG) & F_NOGECMD)) ge_dl(sd + G32(sd + 8), G32(sd + 0xC), cur_model);
            cb_c(5, timing, 0x01FF86A8u);
        } else {
            call(h, 0x01FF862Cu, rsa, variant, sd, idx);
        }
    }
    RS32(RS_C) += 2;
}

/* joint scale from the model (scaling rules: basic, Maya) */
static void scale_basic(u32 j, u32 p, u32 nflag) {
    if (nflag & 4) G32(j + J_FLAG) |= JF_SCALE_ONE;
    else G32(j + J_SCALE) = G32(p), G32(j + J_SCALE + 4) = G32(p + 4), G32(j + J_SCALE + 8) = G32(p + 8);
    G32(j + J_FLAG) |= JF_SCALEEX0_ONE | JF_SCALEEX1_ONE;
}

static void scale_maya(u32 j, u32 p, u32 c, u32 nflag) {
    u32 opt = G8(c + 3);
    u32 rsg = G32(A_RS); /* the game reads the render state through NNS_G3dRS here */
    if (nflag & 4) {
        G32(j + J_FLAG) |= JF_SCALE_ONE;
        if (opt & 2) {
            u32 n = G8(c + 1);
            G32(rsg + RS_SCALEONE + 4 * (n >> 5)) |= 1u << (n & 31);
        }
    } else {
        G32(j + J_SCALE) = G32(p), G32(j + J_SCALE + 4) = G32(p + 4), G32(j + J_SCALE + 8) = G32(p + 8);
        if (opt & 2) {
            u32 n = G8(c + 1);
            G32(rsg + RS_SCALEONE + 4 * (n >> 5)) &= ~(1u << (n & 31));
            G32(A_INVSCALE + n * 0x18) = G32(p + 12);
            G32(A_INVSCALE + 4 + n * 0x18) = G32(p + 16);
            G32(A_INVSCALE + 8 + n * 0x18) = G32(p + 20);
        }
    }
    if (opt & 1) {
        u32 parent = G8(c + 2);
        G32(j + J_FLAG) |= JF_MAYA_SSC;
        if (G32(G32(A_RS) + RS_SCALEONE + 4 * (parent >> 5)) & (1u << (parent & 31))) {
            G32(j + J_FLAG) |= JF_SCALEEX0_ONE;
        } else {
            u32 s = A_INVSCALE + parent * 0x18;
            G32(j + J_SCALEEX0) = G32(s), G32(j + J_SCALEEX0 + 4) = G32(s + 4), G32(j + J_SCALEEX0 + 8) = G32(s + 8);
        }
    }
    G32(j + J_FLAG) |= JF_SCALEEX1_ONE;
}

/* the joint's matrix to the 3D engine (basic, Maya) */
static void jntmtx_basic(u32 j) {
    u32 f = G32(j + J_FLAG);
    if (!(f & JF_TRANS_ZERO)) {
        if (!(f & JF_ROT_ZERO)) ge_op(0x19, (const u32 *)gp(j + J_ROT), 12);
        else ge_op(0x1C, (const u32 *)gp(j + J_TRANS), 3);
    } else if (!(f & JF_ROT_ZERO)) {
        ge_op(0x1A, (const u32 *)gp(j + J_ROT), 9);
    }
    if (!(G32(j + J_FLAG) & JF_SCALE_ONE)) ge_op(0x1B, (const u32 *)gp(j + J_SCALE), 3);
}

static void jntmtx_maya(u32 j) {
    u32 f = G32(j + J_FLAG);
    int trans = !(f & JF_TRANS_ZERO);
    if ((f & JF_MAYA_SSC) && !(f & JF_SCALEEX0_ONE)) {
        if (trans) ge_op(0x1C, (const u32 *)gp(j + J_TRANS), 3), trans = 0;
        ge_op(0x1B, (const u32 *)gp(j + J_SCALEEX0), 3);
    }
    if (!(G32(j + J_FLAG) & JF_ROT_ZERO)) {
        if (trans) ge_op(0x19, (const u32 *)gp(j + J_ROT), 12);
        else ge_op(0x1A, (const u32 *)gp(j + J_ROT), 9);
    } else if (trans) {
        ge_op(0x1C, (const u32 *)gp(j + J_TRANS), 3);
    }
    if (!(G32(j + J_FLAG) & JF_SCALE_ONE)) ge_op(0x1B, (const u32 *)gp(j + J_SCALE), 3);
}

static void sbc_nodedesc(u32 variant) {
    u32 c = RS32(RS_C);
    u32 node = G8(c + 1);
    u32 len = 4;
    RS8(RS_NODEDESC) = (u8)node;
    RS32(RS_FLAG) |= F_NODEDESC_SET;
    u32 f = RS32(RS_FLAG);
    int has_src = variant == 0x40 || variant == 0x60, has_dst = variant == 0x20 || variant == 0x60;
    if (f & F_SKIP_MTXCALC) {
        if (has_src) len++;
        if (has_dst) {
            len++;
            if (!(f & F_NOGECMD)) {
                u32 idx = G8(RS32(RS_C) + 4);
                ge_op(0x14, &idx, 1);
            }
        }
        RS32(RS_C) += len;
        return;
    }
    if (has_src) {
        len++;
        if (!(RS32(RS_FLAG) & F_NOGECMD)) {
            u32 idx = G8(RS32(RS_C) + (variant == 0x40 ? 4 : 5));
            ge_op(0x14, &idx, 1);
        }
    }
    RS32(RS_JNTRES) = rsa + RS_TMPJNT;
    int timing = cb_timing(6);
    u32 ro = RS32(RS_RO);
    u32 rec = G32(ro + RO_RECJNT);
    u32 j;
    int have;
    if (rec) {
        j = rec + node * 0x58;
        have = !(RS32(RS_FLAG) & F_RECORD); /* playback */
    } else {
        j = rsa + RS_TMPJNT;
        have = 0;
    }
    if (!have) {
        G32(j + J_FLAG) = 0;
        u32 anm = G32(ro + RO_ANMJNT);
        if (!anm || !call(G32(ro + RO_BLENDJNT), 0x01FF838Cu, j, anm, node, 0)) {
            /* the model's own pose */
            u32 ni = RS32(RS_NODEINFO);
            u32 nd = ni + dict_off(ni, node);
            u32 p = nd + 4;
            if (G16(nd) & 1) G32(j + J_FLAG) |= JF_TRANS_ZERO;
            else G32(j + J_TRANS) = G32(p), G32(j + J_TRANS + 4) = G32(p + 4), G32(j + J_TRANS + 8) = G32(p + 8), p += 12;
            u32 nf = G16(nd);
            if (nf & 2) {
                G32(j + J_FLAG) |= JF_ROT_ZERO;
            } else if (nf & 8) { /* pivot-compressed rotation */
                u32 piv = (nf & 0xF0) >> 4;
                s32 a = GS16(p), b = GS16(p + 2);
                memset(gp(j + J_ROT), 0, 36);
                p += 4;
                u32 t = A_PIVOT + 4 * piv;
                GS32(j + J_ROT + 4 * piv) = (G16(nd) & 0x100) ? -0x1000 : 0x1000;
                GS32(j + J_ROT + 4 * G8(t)) = a;
                GS32(j + J_ROT + 4 * G8(t + 1)) = b;
                if (G16(nd) & 0x200) b = -b;
                GS32(j + J_ROT + 4 * G8(t + 2)) = b;
                if (G16(nd) & 0x400) a = -a;
                GS32(j + J_ROT + 4 * G8(t + 3)) = a;
            } else {
                GS32(j + J_ROT) = GS16(nd + 2);
                for (int k = 0; k < 8; k++) GS32(j + J_ROT + 4 + 4 * k) = GS16(p + 2 * k);
                p += 16;
            }
            u32 fs = RS32(RS_FSCALE);
            if (fs == F_SCALE_BASIC) scale_basic(j, p, G16(nd));
            else if (fs == F_SCALE_MAYA) scale_maya(j, p, RS32(RS_C), G16(nd));
            else call(fs, 0x01FF8514u, j, p, RS32(RS_C), G16(nd));
        }
    }
    RS32(RS_JNTRES) = j;
    if (!(RS32(RS_FLAG) & F_NOGECMD)) {
        u32 fm = RS32(RS_FJNTMTX);
        if (fm == F_JNTMTX_BASIC) jntmtx_basic(RS32(RS_JNTRES));
        else if (fm == F_JNTMTX_MAYA) jntmtx_maya(RS32(RS_JNTRES));
        else call(fm, 0x01FF8530u, RS32(RS_JNTRES), 0, 0, 0);
    }
    RS32(RS_JNTRES) = 0;
    u32 skip = 0;
    if (timing == 3) {
        cb_c(6, timing, 0x01FF855Cu);
        skip = RS32(RS_FLAG) & F_CB_SKIP;
    }
    if (has_dst) {
        len++;
        if (!skip && !(RS32(RS_FLAG) & F_NOGECMD)) {
            u32 idx = G8(RS32(RS_C) + 4);
            ge_op(0x13, &idx, 1);
        }
    }
    RS32(RS_C) += len;
}

/* the hint bits NNS_G3dDraw refreshes when the render object's animations changed: which
 * materials, joints and nodes some animation in the chain has data for */
static void hint_refresh(u32 hint, u32 anm) {
    for (; anm; anm = G32(anm + 0x10)) {
        u32 n = G8(anm + 0x19);
        for (u32 i = 0; i < n; i++)
            if (G16(anm + 0x1A + 2 * i) & 0x100) G32(hint + 4 * (i >> 5)) |= 1u << (i & 31);
    }
}

static u32 g3d_stats[3]; /* models walked natively, structure commands natively, by the game's handlers */

static void walk(u32 rs_addr, u32 ro) {
    u8 *saved_rs = rs;
    u32 saved_rsa = rsa;
    const NrModel *saved_model = cur_model;
    rsa = rs_addr;
    rs = gp(rs_addr);
    memset(rs, 0, RS_SIZE);
    RS32(RS_SCALEONE) = 1;
    RS32(RS_FLAG) = F_VISIBLE;
    u32 mdl = G32(ro + RO_MDL);
    cur_model = nr_model(mdl);
    RS32(RS_C) = G32(ro + RO_USERSBC) ? G32(ro + RO_USERSBC) : mdl + G32(mdl + 4);
    RS32(RS_RO) = ro;
    RS32(RS_NODEINFO) = mdl + 0x40;
    RS32(RS_MATS) = mdl + G32(mdl + 8);
    RS32(RS_SHPS) = mdl + G32(mdl + 0xC);
    RS32(RS_FSCALE) = G32(A_TBL_SCALE + 4 * G8(mdl + 0x15));
    RS32(RS_FJNTMTX) = G32(A_TBL_JNTMTX + 4 * G8(mdl + 0x15));
    RS32(RS_FTEXMTX) = G32(A_TBL_TEXMTX + 4 * G8(mdl + 0x16));
    RS32(RS_POSSCALE) = G32(mdl + 0x1C);
    RS32(RS_INVPOSSCALE) = G32(mdl + 0x20);
    u32 cb = G32(ro + RO_CB);
    if (cb && G8(ro + RO_CBCMD) < 0x20) {
        RS32(RS_CB + 4 * G8(ro + RO_CBCMD)) = cb;
        RS8(RS_CBT + G8(ro + RO_CBCMD)) = G8(ro + RO_CBTIMING);
    }
    u32 rf = G32(ro + RO_FLAG);
    if (rf & 1) RS32(RS_FLAG) |= F_RECORD;
    if (rf & 2) RS32(RS_FLAG) |= F_NOGECMD;
    if (rf & 4) RS32(RS_FLAG) |= F_SKIP_DRAW;
    if (rf & 8) RS32(RS_FLAG) |= F_SKIP_MTXCALC;
    if (G32(ro + RO_CBINIT)) call(G32(ro + RO_CBINIT), 0x01FF8FCCu, rsa, 0, 0, 0);
    g3d_stats[0]++;
    do {
        RS32(RS_FLAG) &= ~F_CB_SKIP;
        u32 op = G8(RS32(RS_C));
        u32 h = G32(A_SBC_TABLE + 4 * (op & 0x1F)), v = op & 0xE0;
        g3d_stats[1]++;
        switch (h) {
        case H_NOP: sbc_nop(); break;
        case H_RET: sbc_ret(); break;
        case H_NODE: sbc_node(); break;
        case H_MTX: sbc_mtx(); break;
        case H_MAT: sbc_mat(v); break;
        case H_SHP: sbc_shp(v); break;
        case H_NODEDESC: sbc_nodedesc(v); break;
        case H_POSSCALE: sbc_posscale(v); break;
        default:
            g3d_stats[1]--, g3d_stats[2]++;
            call(h, 0x01FF9030u, rsa, v, 0, 0);
            break;
        }
    } while (!(RS32(RS_FLAG) & F_RETURN));
    G32(ro + RO_FLAG) &= ~1u;
    rs = saved_rs;
    rsa = saved_rsa;
    cur_model = saved_model;
}

/* NNS_G3dDraw(renderObj), natively; 0 when the render object or its model is not in RAM */
static int draw(Cpu *c) {
    u32 ro = c->r[0], sp = c->r[13];
    if (!in_ram(ro) || !in_ram(G32(ro + RO_MDL)) || !in_ram(sp - 0x400)) return 0;
    Cpu *saved_gc = gc;
    u32 saved_gsp = gsp;
    gc = c;
    if ((G32(ro + RO_FLAG) & 0x10) == 0x10) {
        memset(gp(ro + RO_HINTMAT), 0, 8);
        memset(gp(ro + RO_HINTJNT), 0, 8);
        memset(gp(ro + RO_HINTVIS), 0, 8);
        if (G32(ro + RO_ANMMAT)) hint_refresh(ro + RO_HINTMAT, G32(ro + RO_ANMMAT));
        if (G32(ro + RO_ANMJNT)) hint_refresh(ro + RO_HINTJNT, G32(ro + RO_ANMJNT));
        if (G32(ro + RO_ANMVIS)) hint_refresh(ro + RO_HINTVIS, G32(ro + RO_ANMVIS));
        G32(ro + RO_FLAG) &= ~0x10u;
    }
    /* the game's frame: push {r4, lr}, 0x198 bytes, the render state at +0xC; its walk then goes
     * about 0x60 deeper before calling out */
    u32 frame = sp - 8 - 0x198;
    gsp = frame - 0x60;
    u32 cur = G32(A_RS);
    if (cur) {
        walk(cur, ro);
    } else {
        G32(A_RS) = frame + 0xC;
        walk(frame + 0xC, ro);
        G32(A_RS) = 0;
    }
    c->r[13] = sp;
    c->r[0] = A_RS, c->r[1] = 0;
    gc = saved_gc;
    gsp = saved_gsp;
    return 1;
}

/* --- the check: both walks from the same memory ---------------------------------------------------- */

#ifndef __psp__
#include <stdio.h>
static u8 *snap_main, *snap_dtcm, *snap_io, *after_main, *after_dtcm, *after_io;
static u32 *ref_cap, ref_n;
static u32 check_lo, check_hi = ~0u, check_bad, check_n;

static void snapshot(u8 **m, u8 **d, u8 **io) {
    if (!*m) *m = malloc(sizeof g_main), *d = malloc(sizeof g_dtcm), *io = malloc(sizeof g_io);
    memcpy(*m, g_main, sizeof g_main);
    memcpy(*d, g_dtcm, sizeof g_dtcm);
    memcpy(*io, g_io, sizeof g_io);
}

void gx_state_save(void);
void gx_state_restore(void);

static void restore(void) {
    memcpy(g_main, snap_main, sizeof g_main);
    memcpy(g_dtcm, snap_dtcm, sizeof g_dtcm);
    memcpy(g_io, snap_io, sizeof g_io);
    gx_state_restore(); /* the game's handlers write some commands straight to the 3D engine's ports */
}

static void report_cap(const char *what, const u32 *a, u32 na, const u32 *b, u32 nb) {
    u32 i = 0;
    while (i < na && i < nb && a[i] == b[i]) i++;
    plat_log("  %s: native %u words, game %u, first difference at %u:", what, na, nb, i);
    u32 s = i > 6 ? i - 6 : 0;
    plat_log("\n    native:");
    for (u32 k = s; k < na && k < i + 10; k++) plat_log(" %08X", a[k]);
    plat_log("\n    game:  ");
    for (u32 k = s; k < nb && k < i + 10; k++) plat_log(" %08X", b[k]);
    plat_log("\n");
}

static void compare_mem(const char *what, const u8 *a, const u8 *b, u32 n, u32 base) {
    u32 shown = 0;
    for (u32 i = 0; i < n; i += 4)
        if (*(const u32 *)(a + i) != *(const u32 *)(b + i)) {
            if (shown++ < 8)
                plat_log("  %s %08X: native %08X game %08X\n", what, base + i, *(const u32 *)(a + i),
                         *(const u32 *)(b + i));
        }
    if (shown > 8) plat_log("  %s: %u words differ\n", what, shown);
}

static int in_check;

static int check(Cpu *c) {
    if (in_check || g_frame < check_lo || g_frame > check_hi) return 0;
    in_check = 1;
    Cpu c0 = *c;
    u32 irq0 = g_irq_pending;
    snapshot(&snap_main, &snap_dtcm, &snap_io);
    gx_state_save();
    /* native, recorded */
    capture = 1, cap_n = 0;
    if (!draw(c)) {
        capture = 0, in_check = 0;
        return 0;
    }
    snapshot(&after_main, &after_dtcm, &after_io);
    u32 *nat = malloc(cap_n * 4 + 4), nn = cap_n;
    memcpy(nat, cap, cap_n * 4);
    Cpu c1 = *c;
    /* the game's own walk, recorded, from the same memory */
    restore();
    *c = c0;
    g_irq_pending = irq0;
    cap_n = 0;
    F_01FF8CF0(c);
    capture = 0;
    check_n++;
    u32 ro = c0.r[0];
    int bad = nn != cap_n || memcmp(nat, cap, nn * 4) != 0;
    /* memory the native walk must leave as the game's does: main RAM, DTCM above the stack pointer */
    u32 sp = c0.r[13], above = sp - 0x027E0000u < 0x4000u ? sp - 0x027E0000u : 0x4000u;
    int mem_bad = memcmp(after_main, g_main, sizeof g_main) != 0 ||
                  memcmp(after_dtcm + above, g_dtcm + above, sizeof g_dtcm - above) != 0;
    if ((bad || mem_bad) && check_bad++ < 20) {
        plat_log("g3d check f%u renderObj %08X model %08X: %s%s (command buffer %08X, sp %08X)\n", g_frame, ro,
                 G32(ro + RO_MDL), bad ? "commands differ " : "", mem_bad ? "memory differs" : "", G32(A_GEBUF),
                 c0.r[13]);
        if (bad) report_cap("commands", nat, nn, cap, cap_n);
        if (mem_bad) {
            compare_mem("main", after_main, g_main, sizeof g_main, 0x02000000u);
            compare_mem("dtcm", after_dtcm + above, g_dtcm + above, sizeof g_dtcm - above, 0x027E0000u + above);
        }
        compare_mem("io", after_io, g_io, sizeof g_io, 0x04000000u);
    }
    (void)c1;
    free(nat);
    /* the game's walk stands (its commands were recorded, not executed): run its result for real */
    restore();
    *c = c0;
    g_irq_pending = irq0;
    in_check = 0;
    F_01FF8CF0(c);
    return 1;
}

void g3d_report(void) {
    if (g_g3d == 2) plat_log("g3d check: %u models compared, %u differed\n", check_n, check_bad);
    plat_log("g3d: %u models walked natively; structure commands: %u native, %u by the game's handlers\n",
             g3d_stats[0], g3d_stats[1], g3d_stats[2]);
}
#else
void g3d_report(void) {}
#endif

void HLE_G3dDraw(Cpu *c) {
#ifndef __psp__
    if (g_g3d == 2) {
        static int init;
        if (!init) {
            init = 1;
            const char *e = getenv("MKDS_G3D_FRAMES");
            if (e) sscanf(e, "%u:%u", &check_lo, &check_hi);
        }
        if (check(c)) return;
        F_01FF8CF0(c);
        return;
    }
#endif
#ifdef RT_PROFILE
    /* the profiler's NNS_G3dDraw section covers the native walk too (the game's function is not entered) */
    const u32 sec_saved = g_prof_sec, fn_saved = g_prof_fn;
    g_prof_sec |= 2u;
    g_prof_fn = PROF_G3D;
    int done = g_g3d && draw(c);
    g_prof_sec = sec_saved;
    g_prof_fn = fn_saved;
    if (done) return;
#else
    if (g_g3d && draw(c)) return;
#endif
    F_01FF8CF0(c);
}
