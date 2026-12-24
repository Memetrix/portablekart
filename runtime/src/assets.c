/* The game's models and textures by the names in its files.
 *
 * A model the native walk draws (g3d.c) is registered here the first time: its name from the model
 * set's dictionary (MDL0), and for each material the names of the texture and palette bound to it
 * (the material block's two dictionaries). When the renderer converts a texture it asks for its
 * name: the bound one, or, when an animation switched textures (faces, signs), the one at that
 * address in the model's texture block (TEX0). "model/texture" is the name a replacement from the
 * player's pack is looked up by. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "assets.h"

static inline int in_main(u32 a) { return (a >> 22) == (0x02000000u >> 22); }
#define G8(a) (g_main[(a) & 0x3FFFFFu])
#define G16(a) (*(u16 *)&g_main[(a) & 0x3FFFFEu])
#define G32(a) (*(u32 *)&g_main[(a) & 0x3FFFFCu])

/* entry i of an NNS dictionary at d: address of its data unit, and its name */
static u32 dict_n(u32 d) { return G8(d + 1); }
static u32 dict_data(u32 d, u32 i) {
    u32 e = d + G16(d + 6);
    return e + 4 + G16(e) * i;
}
static void dict_name(u32 d, u32 i, char out[17]) {
    u32 e = d + G16(d + 6);
    u32 names = e + G16(e + 2);
    for (int k = 0; k < 16; k++) out[k] = (char)G8(names + 16 * i + k);
    out[16] = 0;
}

#define BUCKETS 64
static NrModel *models[BUCKETS];
u32 g_nr_models;

static u32 model_sig(u32 mdl) {
    return G32(mdl) ^ G32(mdl + 4) * 31u ^ (u32)G8(mdl + 0x18) << 8 ^ (u32)G8(mdl + 0x19) << 16 ^ G32(mdl + 0x24) * 7u;
}

/* the model set (MDL0 block) holding mdl and the model's name in it */
static void find_name(u32 mdl, char out[17]) {
    strcpy(out, "?");
    for (u32 a = (mdl & ~3u) - 4, n = 0; n < 0x8000 && in_main(a); a -= 4, n++) {
        if (G32(a) != 0x304C444Du) continue; /* "MDL0" */
        u32 d = a + 8;
        for (u32 i = 0; i < dict_n(d); i++)
            if (a + G32(dict_data(d, i)) == mdl) {
                dict_name(d, i, out);
                return;
            }
    }
}

const NrModel *nr_model(u32 mdl) {
    if (!in_main(mdl)) return 0;
    u32 sig = model_sig(mdl);
    u32 b = (mdl >> 2) & (BUCKETS - 1);
    for (NrModel *m = models[b]; m; m = m->next)
        if (m->mdl == mdl && m->sig == sig) return m;
    NrModel *m = calloc(1, sizeof *m);
    if (!m) return 0;
    m->mdl = mdl;
    m->sig = sig;
    find_name(mdl, m->name);
    u32 mats = mdl + G32(mdl + 8);
    m->nmat = (int)dict_n(mats + 4);
    m->mats = calloc((size_t)(m->nmat ? m->nmat : 1), sizeof(NrMat));
    if (!m->mats) {
        free(m);
        return 0;
    }
    for (int i = 0; i < m->nmat; i++) {
        NrMat *t = &m->mats[i];
        t->model = m;
        dict_name(mats + 4, (u32)i, t->name);
        t->param = G32(mats + G32(dict_data(mats + 4, (u32)i)) + 0x14);
    }
    /* texture and palette -> materials: each name's unit is (offset of a material index list, count) */
    for (int which = 0; which < 2; which++) {
        u32 d = mats + G16(mats + 2 * which);
        for (u32 i = 0; i < dict_n(d); i++) {
            u32 u = dict_data(d, i);
            u32 list = mats + G16(u), cnt = G8(u + 2);
            char nm[17];
            dict_name(d, i, nm);
            for (u32 j = 0; j < cnt; j++) {
                u32 mi = G8(list + j);
                if (mi < (u32)m->nmat) memcpy(which ? m->mats[mi].pltt : m->mats[mi].tex, nm, 17);
            }
        }
    }
    m->next = models[b];
    models[b] = m;
    g_nr_models++;
    plat_log("assets: model %s (%d materials) at %08X\n", m->name, m->nmat, mdl);
    return m;
}

/* --- texture names ---------------------------------------------------------------------------------- */

/* a texture block's texture dictionary and the parameter of one of its entries by name (0 if absent) */
static u32 tex0_param(u32 tex0, const char *name) {
    u32 d = tex0 + G16(tex0 + 0xE);
    char nm[17];
    for (u32 i = 0; i < dict_n(d); i++) {
        dict_name(d, i, nm);
        if (!strcmp(nm, name)) return G32(dict_data(d, i));
    }
    return 0;
}

#define TEX_ID(p) ((p) & 0x1FF0FFFFu) /* VRAM address, size, format */

/* the model's texture block: one whose dictionary has a bound texture of the model at a consistent
 * place (searched once, through main RAM) */
static void find_tex0(NrModel *m) {
    m->tex0_state = 2;
    const NrMat *ref = 0;
    for (int i = 0; i < m->nmat && !ref; i++)
        if (m->mats[i].tex[0]) ref = &m->mats[i];
    if (!ref) return;
    for (u32 a = 0x02000000u; a < 0x02400000u; a += 4) {
        if (G32(a) != 0x30584554u) continue; /* "TEX0" */
        if (G16(a + 0xE) >= G32(a + 4)) continue;
        u32 p = tex0_param(a, ref->tex);
        if (p && ((p ^ ref->param) & 0x1FF00000u) == 0) {
            m->tex0 = a;
            m->tex0_state = 1;
            return;
        }
    }
}

const char *nr_tex_name(const NrMat *t, u32 param) {
    if (!t || !t->tex[0]) return 0;
    if (TEX_ID(param) == TEX_ID(t->param)) return t->tex;
    /* switched by an animation: the entry at the same place relative to a bound texture of the same
     * kind (4x4-compressed textures have their own base) */
    NrModel *m = (NrModel *)t->model;
    if (m->tex0_state == 0) {
        find_tex0(m);
        plat_log("assets: %s's texture block %s%08X\n", m->name, m->tex0 ? "at " : "not found ", m->tex0);
    }
    if (m->tex0_state != 1) return 0;
    int k4 = ((param >> 26) & 7) == 5;
    for (int i = 0; i < m->nmat; i++) {
        const NrMat *r = &m->mats[i];
        if (!r->tex[0] || ((((r->param >> 26) & 7) == 5) != k4)) continue;
        u32 rp = tex0_param(m->tex0, r->tex);
        if (!rp) continue;
        u32 base = (r->param - rp) & 0xFFFF;
        u32 d = m->tex0 + G16(m->tex0 + 0xE);
        static char nm[17];
        for (u32 j = 0; j < dict_n(d); j++) {
            u32 p = G32(dict_data(d, j));
            if (((p + base) & 0xFFFF) == (param & 0xFFFF) && ((p ^ param) & 0x1FF00000u) == 0) {
                dict_name(d, j, nm);
                return nm;
            }
        }
        plat_log("assets: %s: no texture at %08X (base %04X from %s)\n", m->name, param, base, r->tex);
        return 0;
    }
    return 0;
}

/* --- every model file in main RAM ----------------------------------------------------------------
 * The model files (BMD0: "BMD0", byte order FEFF, version, file size, header size 0x10, block count,
 * block offsets) the game holds now, and each model of their MDL0 block, registered; fn gets each
 * model and the guest address of each of its materials. For converting their textures before they
 * are first drawn (the renderer's precompile at the race start). */
/* the addresses of the model files in main RAM (at most max) */
int nr_find_models(u32 *files, int max) {
    int n = 0;
    for (u32 a = 0x02000000u; a + 0x20 < 0x02400000u && n < max; a += 4) {
        if (G32(a) != 0x30444D42u || G16(a + 4) != 0xFEFF || G16(a + 0xC) != 0x10) continue; /* "BMD0" */
        u32 size = G32(a + 8), nblk = G16(a + 0xE);
        if (size < 0x20 || size > 0x200000u || a + size > 0x02400000u || !nblk || nblk > 2) continue;
        u32 mb = a + G32(a + 0x10);
        if (mb >= a + size || G32(mb) != 0x304C444Du) continue; /* "MDL0" */
        files[n++] = a;
        a += (size - 4) & ~3u;
    }
    return n;
}

/* each model of the model files at these addresses that are still there; fn returns 0 to stop */
int nr_each_model_in(const u32 *files, int nfiles, int (*fn)(const NrModel *m, u32 md, int mat)) {
    int n = 0;
    for (int f = 0; f < nfiles; f++) {
        u32 a = files[f];
        if (G32(a) != 0x30444D42u || G16(a + 4) != 0xFEFF || G16(a + 0xC) != 0x10) continue;
        u32 size = G32(a + 8);
        if (size < 0x20 || size > 0x200000u || a + size > 0x02400000u) continue;
        u32 mb = a + G32(a + 0x10);
        if (mb >= a + size || G32(mb) != 0x304C444Du) continue;
        u32 d = mb + 8;
        for (u32 i = 0; i < dict_n(d); i++) {
            u32 mdl = mb + G32(dict_data(d, i));
            if (mdl >= a + size) continue;
            const NrModel *m = nr_model(mdl);
            if (!m) continue;
            n++;
            u32 mats = mdl + G32(mdl + 8);
            for (int j = 0; j < m->nmat; j++)
                if (!fn(m, mats + G32(dict_data(mats + 4, (u32)j)), j)) return -1;
        }
    }
    return n;
}
