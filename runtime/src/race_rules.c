/* Race options that change how the game's CPUs race, set by the menus (ui.c: VS RACES) and read by
 * the game's own code through replacements of single functions (tools/recomp/hle.json "Name+": the
 * game's version stays compiled and runs first). Physics, items in hand and the racers are never
 * changed here. */
#include "rt.h"
#include <math.h>
#ifndef __psp__
#include <stdio.h>
#include <stdlib.h>
#endif

/* 1: the CPUs keep their own pace (no rubber band). Set per race by the UI (VS only); 0 is the
 * game's behaviour. */
int g_race_no_rubber;

/* --- 0207D9F0: a CPU's pace against the field (the "rubber band") ---------------------------------
 * (ai, kart, target): from the CPU's place and its distance to the racers around it the game moves a
 * cap on the CPU's target speed (ai +0x10): x0.97 or x0.90 a frame while it is ahead of where the
 * course data wants it, pushed up while it is behind, x1.05 back up otherwise, and never past the
 * target (r2) nor under a floor. The caller then drives at min(target, cap). With no rubber band the
 * cap is the CPU's own target: it neither waits for the field nor is pulled to it. */
void F_0207D9F0(Cpu *c);
void HLE_CpuPace(Cpu *c) {
    u32 ai = c->r[0], target = c->r[2];
    F_0207D9F0(c);
#ifndef __psp__
    static int env = -1;
    if (env < 0) env = getenv("MKDS_NO_RUBBER") != 0;
    if (env) g_race_no_rubber = 1;
#endif
    if (g_race_no_rubber) wr32(ai + 0x10, target);
}

/* 1: item boxes give nothing (VS NO ITEMS, set by the UI for VS races only). */
int g_race_no_items;

/* --- 020FA78C: an item box's gift to racer r0 (from the box smash): when the racer holds nothing it
 * runs the item chance and starts the roulette (020F87A8). With no items the gift is not run at all,
 * so no roulette ever starts and the box breaks with nothing in it. */
void F_020FA78C(Cpu *c);
void HLE_ItemBoxGive(Cpu *c) {
#ifndef __psp__
    static int env = -1;
    if (env < 0) env = getenv("MKDS_NO_ITEMS") != 0;
    if (env) g_race_no_items = 1;
#endif
    if (g_race_no_items) return;
    F_020FA78C(c);
}

/* --- 0206BF88(kart, damage): a kart enters a damage state (+0x180: 2 a slide, 3 a spin, 4 a tumble,
 * ...; host: VS and battle runs). Read only, for the race screen's "who hit whom" (ui.c, HIT FEED):
 * when an item did it, the current collision record (*(*0x0217BD10)) is that item, next to the kart:
 * +0x44 the item's kind (its pool: 0 green shell, 1 red, 2 banana, 5 blue, 7 fake box, 9 bob-omb), +0x78 low byte the racer
 * who threw it, +0x50/+0x58 its x/z (20.12). Only a damage in the frame the kart's item pass
 * (020FA4C8, KartItemTouch) found an item on it counts: a fire jet or a wall leaves a stale record. Host, MKDS_REDTEST (a red shell to the racer
 * behind the player every 300 frames): every hit on the player names the racer given the shell. */
typedef struct { u8 victim, attacker, item, damage; } HitEvent; /* (ui.c reads the same layout) */
HitEvent g_hit_events[8]; /* the last eight item hits, g_hit_count % 8 the next slot */
u32 g_hit_count;
/* --- 020FA4C8(kart): the kart against the live item objects (0x0217B5A4, count 0x0217B588): it fills
 * the collision record list (*0x0217BD10) with the items touching the kart and returns their number;
 * the item damage that follows (0206D18C) reads that record. A damage from anything else (a fire jet,
 * a wall) comes with no touch this frame and the record is a stale one, which named a racer's own
 * trailing shell (audit, t14: Wario by its red shell among Desert Hills' fire). */
static u32 item_touch_frame[8];
void F_020FA4C8(Cpu *c);
void HLE_KartItemTouch(Cpu *c) {
    u32 kart = c->r[0], kb = rd32(0x0217ACF8u);
    F_020FA4C8(c);
    if (c->r[0] && (kb >> 22) == 8 && kart >= kb && kart < kb + 8 * 0x5A8) item_touch_frame[(kart - kb) / 0x5A8] = g_frame + 1;
}
void F_0206BF88(Cpu *c);
void HLE_KartDamage(Cpu *c) {
    u32 kart = c->r[0], t = rd32(0x0217BD10u), rec = (t >> 22) == 8 ? rd32(t) : 0, kb = rd32(0x0217ACF8u);
    if ((rec >> 22) == 8 && (kb >> 22) == 8 && kart >= kb && kart < kb + 8 * 0x5A8 && rd32(kart + 0x180) == 0) {
        s32 dx = ((s32)rd32(rec + 0x50) - (s32)rd32(kart + 0x80)) >> 12, dz = ((s32)rd32(rec + 0x58) - (s32)rd32(kart + 0x88)) >> 12;
        u32 item = rd32(rec + 0x44), by = rd32(rec + 0x78) & 0xFF;
        u32 v = (kart - kb) / 0x5A8;
        int touched = item_touch_frame[v] == g_frame + 1; /* an item touched it in this frame's item pass */
#ifndef __psp__
        if (getenv("MKDS_HITLOG") && !touched) fprintf(stderr, "NOTITEM %u victim %u (record: item %u by %u, %d units) lr %x\n", g_frame, v, item, by, (int)sqrtf((float)((s64)dx * dx + (s64)dz * dz)), c->ret);
#endif
        if (touched && (s64)dx * dx + (s64)dz * dz < 40 * 40 && item <= 16 && by < 8) { /* (s64: far apart, the squares overflow s32) */
            HitEvent *e = &g_hit_events[g_hit_count & 7];
            e->victim = (u8)((kart - kb) / 0x5A8), e->attacker = (u8)by, e->item = (u8)item, e->damage = (u8)c->r[1];
            g_hit_count++;
#ifndef __psp__
            if (getenv("MKDS_HITLOG"))
                fprintf(stderr, "HIT %u victim %u by %u item %u damage %u\n", g_frame, e->victim, by, item, e->damage);
#endif
        }
    }
    F_0206BF88(c);
}
