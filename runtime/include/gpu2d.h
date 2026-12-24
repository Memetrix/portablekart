/* The 2D engines' state as the PSP's GE renderers need it (gpu2d.c). */
#pragma once
#include "rt.h"

typedef struct Gpu2dVram {
    u8 *bg[32];      /* BG VRAM as 16 KB pages (512 KB main, 128 KB sub); unmapped pages read as zero */
    u32 bg_mask;     /* page index mask: 31 main, 7 sub */
    u8 *obj[16];     /* OBJ VRAM pages (256 KB main, 128 KB sub) */
    u32 obj_mask;
    u16 *bg_ext[4];  /* extended BG palette slots, 8 KB each */
    u16 *obj_ext;    /* extended OBJ palette, 8 KB */
} Gpu2dVram;

void gpu2d_map_vram(Gpu2dVram *main, Gpu2dVram *sub);
int gpu2d_layer_type(int sub, int n);           /* BG n: 0 text, 1 affine, 2 extended affine */
void gpu2d_layer_soft(int sub, int n, u16 *dst); /* BG n alone, 256x192, bit 15 = opaque */
extern int g_2d_ge;
