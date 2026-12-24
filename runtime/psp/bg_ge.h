/* a 2D engine's picture drawn by the GE (bg_ge.c) */
#pragma once

/* where a DS screen goes on the PSP screen: top left corner and scale */
typedef struct {
    float x, y, sx, sy;
} Place;

void bg_ge_begin(void); /* once per frame, before drawing either engine */
/* backdrop, BG layers and sprites back to front; draw3d is called at the 3D layer's place (main) */
void bg_ge_draw(int sub, const Place *pl, void (*draw3d)(const Place *));
