/* DS 3D geometry engine front end -> polygon lists for a rasterizer backend (software on the host,
 * GE on the PSP). */
#pragma once
#include "rt.h"

typedef struct GxVertex {
    float x, y, z, w;     /* clip space */
    float r, g, b;        /* 0..31 */
    float s, t;           /* texels */
} GxVertex;

typedef struct GxTex {
    u32 param;            /* TEXIMAGE_PARAM */
    u32 pltt;             /* PLTT_BASE */
} GxTex;

/* A display list the front end has decoded once and the backend can draw with hardware transform
 * (see gx.c, "display list cache"). */
typedef struct GxDlVert {
    s16 u, v;             /* texcoords, raw 12.4 */
    u16 color;            /* RGB555 | 0x8000 */
    s16 x, y, z;          /* 4.12 */
    s16 n[3];             /* normal, 1.0.9 << 3 as the NORMAL command scales it */
    u8 bone, pad;         /* skinned lists: which of the list's matrix slots (GxDl.bone_slot) moves it */
} GxDlVert;

#define GX_DL_BONES 8     /* matrix slots a skinned list may use: the GE's bone matrices */
#define GX_SLOT_CURRENT 0xFF /* bone_slot of the matrix current when the list is sent (its first vertices) */

#define CLUSTER_TRIS 48   /* triangles per cluster */
#define SUB_TRIS 8        /* per sub-cluster, tested alone when its cluster cannot go to the GE whole */

typedef struct GxCluster {
    int first, count;     /* index range of the triangle list */
    int vfirst, vcount;   /* its own vertices (consecutive clusters' ranges are consecutive) */
    float bmin[3], bmax[3]; /* raw 4.12 units */
    int nsub;
    float sub[CLUSTER_TRIS / SUB_TRIS][6]; /* sub-cluster boxes: min xyz, max xyz */
} GxCluster;

typedef struct GxDl {
    u32 addr, nwords, hash;
    u8 ok;                /* only vertex commands: drawable from the cache */
    u8 has_color, has_tex, has_normals, has_begin;
    GxDlVert *verts;      /* the clusters' vertices, each cluster's without repeats */
    int nverts;
    u16 *idx;             /* triangle list as indices into verts, DS winding kept (strips unrolled) */
    int nidx;
    GxCluster *clusters;  /* runs of up to CLUSTER_TRIS triangles in list order, with their boxes */
    int nclusters;
    u8 *ge;               /* static GE vertices (per verts entry): [u8 weights] if skinned, [float u v (texels)]
                           * if has_tex, [u16 colour] if has_color, s16 x y z, padded to 4 bytes with floats */
    int ge_stride;
    u8 *ge_lit;           /* for the GE's own lighting: [u8 weights] if skinned, [float u v] if has_tex, s16 normal
                           * (1.0 = 32767), x y z */
    int ge_lit_stride;
    /* skinned lists (MTX_RESTOREs between vertices, NNS shapes with several joints): each vertex moves
     * with one of up to GX_DL_BONES matrix-stack slots, drawn with the GE's bone matrices */
    u8 skinned, nbones;
    u8 bone_slot[GX_DL_BONES];
    u8 end_slot;          /* the slot the list restores last (the matrix it leaves current) */
    u8 end_n_slot;        /* the slot current at its last NORMAL (the colour it leaves behind) */
    float bmin[3], bmax[3];
    /* front-end state the list leaves behind */
    u32 end_color;
    s16 end_s, end_t, end_n[3], end_v[3];
    int end_prim, end_nstrip, end_strip_count;
    u32 used;
    s8 used_scene;        /* the game's scene it was last drawn in (gx.c lets a race's go after it) */
    const void *owner;    /* the model whose shape this is (g3d.c): its lists are not re-checked each draw */
    struct GxDl *next;
} GxDl;

/* the game's scene now (0x021653BA) and whether a screen is in a fade (MASTER_BRIGHT of either engine):
 * caches are let go and rebuilt inside fades and loads, never on a frame the player is looking at */
int gx_scene(void);
int gx_screen_live(void);
void gx_tick(void); /* once a game frame: lets a race's display lists go after it (gx.c) */
/* the display-list cache: lists held and their heap bytes */
void gx_dl_stats(u32 *lists, u32 *bytes);

/* per-frame vertices for lit or translucent lists: colours computed by the front end */
typedef struct GxDynVert {
    float u, v;           /* texels */
    u32 color;            /* ABGR8888 */
    s16 x, y, z, pad;
} GxDynVert;

typedef struct GxBatch {
    const GxDl *dl;
    int first, count;     /* index range (dl->idx), or count indices at ix */
    const u16 *ix;        /* the triangles of a cluster near the camera the GE can take (GxFrame.idx), or NULL */
    int vfirst;           /* dyn[0] is the colour of vertex vfirst (dynamic batches) */
    const GxDynVert *dyn;
    float world[16];      /* DS position matrix (rows), raw 20.12 values */
    float proj[16];       /* DS projection, same layout */
    float uv_scale[2], uv_off[2]; /* texel-space transform for texcoord mode 1 */
    u32 color;            /* vertex colour for static lists without COLOR commands */
    /* skinned lists: nbones matrices at GxFrame.bones[bone0..] (DS position matrices, like world) */
    u8 nbones;
    u16 bone0;
    /* hardware lighting (lit lists): the DS light and material state at submission */
    u8 lit, lights;
    u8 zclip;             /* a piece crossing the near plane: the GE clips it (GU_CLIP_PLANES), gx.c ge_clip_box */
    u32 dif_amb, spe_emi, light_col[4];
    float light_dir[4][3];
} GxBatch;

typedef struct GxPoly {
    u8 nverts;            /* 3..10 after clipping */
    u8 alpha;             /* 0..31 (0 = wireframe) */
    u8 mode;              /* 0 modulate, 1 decal, 2 toon/highlight, 3 shadow */
    u8 id;
    u32 attr;             /* POLYGON_ATTR as latched */
    GxTex tex;
    u16 first;            /* index of the first vertex in GxFrame.verts (batch index for batches) */
    u8 translucent;
    u8 batch;             /* 1: a display list drawn with hardware transform (GxFrame.batches[first]) */
    u8 narrow;            /* drawn through a 4:3 projection (not the 16:9-widened race camera): the
                           * renderer keeps its aspect where the screen's scale is not uniform */
    const void *tag;      /* the material it was drawn with by the native walk (an NrMat, assets.h), or NULL */
} GxPoly;

/* the DS limits: 2048 polygons and 6144 vertices per frame (clipping can add vertices) */
#define GX_MAX_POLYS (g_low_mem ? 1024 : 2048)
#define GX_MAX_VERTS (g_low_mem ? 2048 : 12288) /* (nearly everything goes to the GE as batches) */

#define GX_MAX_BATCHES (g_low_mem ? 384 : 1024)
#define GX_MAX_BONES 256
#define GX_MAX_DYN (g_low_mem ? 4096 : 16384)
#define GX_MAX_IDX (g_low_mem ? 4096 : 16384)

typedef struct GxFrame {
    int npolys, nverts, nbatches, ndyn, nidx, nbones;
    int skipped;          /* built while the vertex work was skipped (g_gx_skip_draw): not handed to the backend */
    float bones[GX_MAX_BONES][16]; /* skinned batches' matrices */
    float bw_min, bw_max; /* w extent of the cluster boxes drawn as batches */
    float zclip_w;        /* the near plane's w of the pieces the GE clips (0: none); the frame's depth range starts there */
    GxBatch *batches;     /* (the arrays: gx_init, sizes above) */
    GxDynVert *dyn;
    u16 *idx;              /* indices of batches with their own triangle lists (GxBatch.ix) */
    GxPoly *polys;
    GxVertex *verts;
    u32 swap_param;       /* SWAP_BUFFERS parameter: bit 0 manual translucent sort, bit 1 W-buffer */
    int vx0, vy0, vx1, vy1; /* viewport at swap (DS screen pixels, y up from bottom) */
    u32 disp3dcnt, clear_color, clear_depth;
    u16 toon[32];
    u16 edge[8];
    u32 fog_color, fog_offset;
    u8 fog_table[32];
    u8 alpha_ref;
} GxFrame;

extern GxFrame *g_gx_ready;   /* the last complete frame, rendered by the backend at VBlank */
extern int g_gx_hw_transform; /* backend draws cached display lists itself (PSP); 0 = all on the CPU */

/* the material the native model walk set (an NrMat), until a texture command from elsewhere */
void gx_set_tag(const void *tag);

/* texture memory as the 3D engine sees it */
u8 *gx_tex_slot(u32 addr);        /* 512 KB texture image space, NULL if unmapped */
u16 *gx_pal_slot(u32 addr);       /* 96 KB texture palette space */

/* backend (render3d_*.c) */
void r3d_render(const GxFrame *f);
