/* 2D-engine sprites drawn by the GE (obj_ge.c) */
#pragma once
#include "gpu2d.h"

void obj_ge_begin(int sub, const Gpu2dVram *v); /* once per frame and engine, before drawing its sprites */
int obj_ge_draw_prio(int sub, int prio, float ox, float oy, float sx, float sy); /* returns the sprites drawn */
int obj_ge_draw(float sx, float sy, float ox); /* the race: main engine, all priorities */
int obj_ge_draw_hud(float s);                  /* the 16:9 race: same, sprites at scale s moved to the corners */

/* Part of an engine's sprites somewhere else (the race HUD's pieces of the DS bottom screen): the
 * sprites of the priorities in prio_mask whose centre lies in the DS rectangle (x0,y0)-(x1,y1), and
 * when r is nonzero within r of (ax,ay), drawn at scale s with DS point (ax,ay) at PSP (bx,by).
 * The engine's obj_ge_begin must have run this frame (once: it restarts the decode arena). */
typedef struct {
    int x0, y0, x1, y1, r;
    float ax, ay, bx, by, s;
} ObjRegion;
int obj_ge_draw_region(int sub, u32 prio_mask, const ObjRegion *r);
int obj_ge_hud_fast(void); /* the race HUD's cheaper path (mkds_hud_fast, or g_hud_alt) */
void obj_ge_stats(u32 *reused, u32 *decoded);  /* paletted sprites since the last call */
void obj_ge_hud_stats(u32 *replays, u32 *records); /* race HUD frames replayed / recorded since the last call */
