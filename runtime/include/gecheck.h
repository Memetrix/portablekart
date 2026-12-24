/* Host GE checker (tools/gecheck): the PSP renderer compiled on the Mac, each texture and sprite it
 * hands the GE compared with a DS decode written from GBATEK, and every GE texture checked for what the
 * real GE needs (power-of-two sizes it would otherwise round down, a stride that covers the width). */
#pragma once
#include "cpu.h"
#ifdef GE_CHECK
void gecheck_tex(u32 param, u32 pltt, int psm, int w, int h, int bw, const void *data, const u32 *clut, int swz);
void gecheck_obj(int sub, int n, u16 a0, u16 a1, u16 a2, int w, int h, int bw, const u8 *tex, int direct, const u32 *clut);
void gecheck_bgtile(int sub, int bpp8, int tile, const u8 *atlas, const u8 *vram_tile);
void gecheck_up(int w, int h, int bw, const u8 *tex, int direct, const u32 *clut, const u8 *up, int up_rgba);
extern u32 gecheck_cmds; /* the libgu stand-ins' running hash of the calls made */
void gecheck_hud_replay(int same); /* obj_ge.c: a race HUD frame its recording would have drawn (same: 1 the same calls, 0 not; -1 a frame recorded) */
#define GECHECK(x) x
#else
#define GECHECK(x)
#endif
