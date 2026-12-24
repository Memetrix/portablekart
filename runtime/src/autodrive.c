/* The game's own CPU driver on the player's kart (g_cpu_player: switch file mkds_cpu_player on the
 * PSP, MKDS_CPU_PLAYER on the host), so whole races and Grand Prix play themselves for checks of the
 * race screens. The race's controller setup (020431E4) gives each racer a controller slot of a type
 * (1/2 pad, 3 CPU, 4 and 7 other kinds; slots 0x5C bytes at 0x02175608, type at +0x3C); afterwards the
 * player's slot (racer index at race setup +0x62, slot of racer i at +0x7C + i * 0x30) becomes a CPU. */
#include "rt.h"

int g_cpu_player;

#define CTRL_SLOTS 0x02175608u
#define RACE_SETUP_PTR 0x021759A0u
#define BATTLE_MODE 2 /* race setup +8: 0 Grand Prix, 1 time trials, 2 battle */
#define BATTLE_STATE 0x0217B1DCu /* balloons of racer i at +0x4C + i * 0x70 (255: out) */
#define KARTS 0x0217ACF8u  /* 0x5A8 bytes each, position (fx32 x, y, z) at +0x80 */

void HLE_RaceControllers(Cpu *c) {
    u32 cfg = rd32(RACE_SETUP_PTR);
    int me = (cfg >> 22) == 8 ? (s8)rd8(cfg + 0x62) : -1;
    if ((cfg >> 22) == 8 && rd32(cfg + 8) == BATTLE_MODE) me = -1; /* battle: the pad drives (autodrive_battle) */
#ifndef __psp__
    extern char *getenv(const char *);
    int keep = getenv("MKDS_CPU_KEEPKIND") != 0; /* test: the player stays a player (kind), only its controller is the CPU's */
#else
    int keep = 0;
#endif
    if (g_cpu_player && me >= 0 && me <= 7 && !keep) {
        plat_log("cpu player: racer %d kind %u -> 1\n", me, rd32(cfg + 0x70 + (u32)me * 0x30));
        wr32(cfg + 0x70 + (u32)me * 0x30, 1);
    }
    F_020431E4(c);
    if (!g_cpu_player || me < 0 || me > 7) return;
    u32 slot = rd32(cfg + 0x7C + (u32)me * 0x30);
    if (slot >= 10) return;
    u32 t = CTRL_SLOTS + slot * 0x5C + 0x3C;
    plat_log("cpu player: racer %d (controller slot %u, type %u) driven by the game's CPU driver\n", me, slot, rd32(t));
    wr32(t, 3);
    /* a wireless race simulates every kart on every console from the shared inputs: the other
     * players' karts get the CPU driver too, so all consoles still compute the same race */
    extern int net_ready(void);
    if (!net_ready()) return;
    for (int i = 0; i < 8; i++) {
        u32 s = rd32(cfg + 0x7C + (u32)i * 0x30);
        if (i == me || s >= 10) continue;
        u32 ti = CTRL_SLOTS + s * 0x5C + 0x3C;
        if (rd32(ti) != 4) continue; /* only the network players' slots */
        plat_log("cpu player: racer %d (slot %u, type %u) driven by the CPU driver too\n", i, s, rd32(ti));
        wr32(ti, 3);
    }
}

/* After a run's input script: A for a few frames every second outside the race and once it is over
 * (results, standings, the next race of the Grand Prix, menus); nothing while the CPU drives. */
int g_net_bot; /* a host copy as a multiplayer opponent (MKDS_NET_BOT): accelerates through races */
/* Battle: the game's CPU driver on the player's kart lost at once (no balloons for it), so the pad
 * drives: A held, steering toward the nearest rival (heading from the kart's own last moves), the
 * item (L) every 1.5 s, and a short reverse when the kart is stuck. */
static u32 autodrive_battle(u32 cfg) {
    int me = (s8)rd8(cfg + 0x62);
    u32 karts = rd32(KARTS);
    if (me < 0 || me > 7 || (karts >> 22) != 8) return 1;
    static s32 hx[8], hz[8];
    static u32 stuck;
    /* fewer than three balloons: SELECT held, off the gas, blows up the next one */
    u32 bs = rd32(BATTLE_STATE);
    if ((bs >> 22) == 8 && rd8(bs + 0x4C + (u32)me * 0x70) < 3) return 4;
    u32 k = karts + (u32)me * 0x5A8 + 0x80;
    s32 x = (s32)rd32(k), z = (s32)rd32(k + 8);
    int h = (int)(g_frame & 7);
    s32 vx = x - hx[h], vz = z - hz[h]; /* the move over the last 8 frames */
    hx[h] = x, hz[h] = z;
    s64 best = -1;
    s32 tx = 0, tz = 0;
    for (int i = 0; i < 8; i++) {
        if (i == me) continue;
        u32 o = karts + (u32)i * 0x5A8 + 0x80;
        s32 dx = ((s32)rd32(o) - x) >> 8, dz = ((s32)rd32(o + 8) - z) >> 8;
        s64 d = (s64)dx * dx + (s64)dz * dz;
        if (d > 0 && (best < 0 || d < best)) best = d, tx = dx, tz = dz;
    }
    u32 keys = 1;
    s64 v2 = (s64)(vx >> 8) * (vx >> 8) + (s64)(vz >> 8) * (vz >> 8);
    static u32 reverse_until;
    if (g_frame < reverse_until) return 2 | 0x20; /* B and left: backing off a wall */
    stuck = v2 < 16 ? stuck + 1 : 0;
    if (stuck > 60) {
        stuck = 0, reverse_until = g_frame + 50;
        return 2 | 0x20;
    }
    if (best >= 0 && v2 >= 4) {
        s64 cross = (s64)(vx >> 8) * tz - (s64)(vz >> 8) * tx;
        keys |= cross > 0 ? 0x20 : 0x10;
    }
    if (g_frame % 90 < 4) keys |= 0x200; /* L: the item */
    return keys;
}

u32 autodrive_keys(void) {
    int scene = (s16)rd16(0x021653BAu);
    u32 res = rd32(0x021755FCu);
    int over = (res >> 22) == 8 && rd32(res + 0x4CC) == 1;
    u32 cfg = rd32(RACE_SETUP_PTR);
    if (scene == 2 && !over && !g_net_bot && (cfg >> 22) == 8 && rd32(cfg + 8) == BATTLE_MODE) return autodrive_battle(cfg);
    if (scene == 2 && !over) return g_net_bot ? 1u : 0u;
    return (g_frame % 60) < 4 ? 1u : 0u;
}
