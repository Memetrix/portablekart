/* GE backend of the 3D layer (render3d_ge.c) */
#pragma once
#include "rt.h"

void r3d_ge_draw(float sx, float sy, float ox, float oy); /* the pending GX frame, DS screen at (ox, oy) scaled */
void r3d_ge_vram_changed(void);                  /* texture/palette banks were remapped */
u32 r3d_ge_tex_generation(void);                 /* bumped with every remap of texture VRAM */
u32 r3d_ge_clear_color(void);
extern u32 g_r3d_tris, g_r3d_batches;
int r3d_ge_pending_polys(void);
void r3d_ge_tex_stats(u32 *used, u32 *used_bytes, u32 *all_bytes);
void r3d_ge_tex_heap(u32 *heap, u32 *entries, u32 *freed, u32 *freed_heap); /* the cache's heap bytes; stale ones freed since the last call */
void r3d_ge_conv_stats(u32 *n, u32 *us, u32 *worst_us); /* conversions since the last call, us, worst frame us */
