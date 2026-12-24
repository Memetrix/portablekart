/* The DS bottom screen's race map as a round radar (radar.c) */
#pragma once

#define RADAR_VIEW_R 112 /* DS pixels of the game's map the disc shows (radius) */
#define RADAR_AHEAD 0    /* the disc's centre on the player, as the DS's own zoomed map keeps him: 106 DS pixels
                          * seen behind (with the 6 px margin), ~1.5 s even at 150cc; 40 left 66 behind,
                          * 1.2 s of a red shell at 50cc (audit, red test) */

void radar_draw(float cx, float cy, float r); /* centre and radius in PSP pixels */
int radar_map_matrix(float m[4]); /* map offset -> DS screen offset in the disc (R_DS = 64) */
/* the whole track in a box (bounds: map pixels x0 y0 x1 y1, or NULL for the layers' own); player (px, pz) in map pixels; map -> screen: (map - m[0..1]) * m[2] + (x, y) */
int radar_draw_full(float x, float y, float w, float h, float px, float pz, const float *bounds, float map_out[3]);
