/* Sampling profiler (RT_PROFILE): a platform thread calls prof_sample() periodically; the report
 * lists the guest functions (and runtime parts, ids below 0x100) that were running. */
#include <string.h>
#include "rt.h"

#ifdef RT_PROFILE
volatile u32 g_prof_fn, g_prof_sec;
volatile u32 g_prof_zone; /* where the player's kart is (main.c): samples kept apart per zone, for a differential profile */

#define SLOTS 8192
#define ZONES 3
static u32 zkeys[ZONES][SLOTS], zcounts[ZONES][SLOTS], ztotal[ZONES];
static u32 zmiss[ZONES][SLOTS], zmiss_total[ZONES]; /* instruction-cache misses since the previous sample, charged to the sampled function */
u32 (*g_prof_imiss)(void); /* the CPU's i-miss counter (PSP profile build with kprof), or none */
static u32 *keys = zkeys[0], *counts = zcounts[0];
static u32 total;
static u32 sec_all[3], sec_rt[3]; /* samples inside each section (recomp.h PROF_SEC), and in the runtime there */

static const char *name(u32 a);

void prof_sample(void) {
    u32 a = g_prof_fn, sec = g_prof_sec, z = g_prof_zone;
    if (z >= ZONES) z = 0;
    keys = zkeys[z], counts = zcounts[z];
    for (int b = 0; b < 3; b++)
        if (sec & (1u << b)) {
            sec_all[b]++;
            if (a < 0x100) sec_rt[b]++;
        }
    u32 dm = 0;
    if (g_prof_imiss) {
        static u32 last;
        u32 m = g_prof_imiss();
        dm = last ? m - last : 0;
        last = m;
        if (dm > 100000) dm = 0; /* (a counter reset) */
        zmiss_total[z] += dm;
    }
    u32 h = (a * 2654435761u) >> 19;
    for (u32 i = 0; i < SLOTS; i++) {
        u32 s = (h + i) & (SLOTS - 1);
        if (keys[s] == a || counts[s] == 0) {
            keys[s] = a;
            counts[s]++;
            zmiss[z][s] += dm;
            break;
        }
    }
    total++;
    ztotal[z]++;
}

static const char *name(u32 a) {
    switch (a) {
    case 0: return "(boot)";
    case PROF_GX: return "runtime: GX front end";
    case PROF_DIV: return "runtime: divider/sqrt";
    case PROF_WAIT: return "runtime: waiting for VBlank";
    case PROF_PRESENT: return "runtime: present (GE list, sync)";
    case PROF_2D: return "runtime: 2D compositor";
    case PROF_IO: return "runtime: other I/O";
    case PROF_DISPATCH: return "runtime: indirect call lookup";
    case PROF_GX_VTX: return "runtime: GX vertex transform";
    case PROF_GX_POLY: return "runtime: GX polygon setup";
    case PROF_GX_LIGHT: return "runtime: GX lighting";
    case PROF_GX_MTX: return "runtime: GX matrix ops";
    case PROF_GX_CLIP: return "runtime: GX clipping";
    case PROF_R3D_BATCH: return "runtime: GE list, cached-list batches";
    case PROF_R3D_CPU: return "runtime: GE list, CPU-path polygons";
    case PROF_R3D_TEX: return "runtime: GE list, texture lookup/convert";
    case PROF_R3D: return "runtime: GE list, 3D setup";
    case PROF_OBJ: return "runtime: GE list, sprites";
    case PROF_G3D: return "runtime: model walk (g3d.c)";
    case PROF_GX_DL: return "runtime: GX cached lists (culling, batches)";
    case PROF_GX_FIFO: return "runtime: GX FIFO words, interpreted lists";
    }
    return 0;
}

static void report_zone(int z, const char *zname) {
    u32 t = ztotal[z];
    if (!t) return;
    u32 *K = zkeys[z], *C = zcounts[z];
    u32 guest = 0, idle = 0;
    for (u32 i = 0; i < SLOTS; i++)
        if (C[i] && !name(K[i])) {
            if (K[i] == 0x0200FD04u) idle += C[i]; /* OS_Halt: waiting for the next interrupt */
            else guest += C[i];
        }
    plat_log("profile%s%s: %u samples; guest code %.1f%%, halted %.1f%%, runtime %.1f%%\n", zname ? " zone " : "", zname ? zname : "", t,
             guest * 100.0 / t, idle * 100.0 / t, (t - guest - idle) * 100.0 / t);
    u32 *M = zmiss[z], mt = zmiss_total[z];
    if (mt) { /* where the instruction-cache misses fall (each sample interval's misses on the function sampled) */
        plat_log("  i-miss by function (%u misses in the zone):\n", mt);
        static u32 Mc[SLOTS];
        memcpy(Mc, M, sizeof Mc);
        for (int k = 0; k < 30; k++) {
            u32 best = 0, bi = 0;
            for (u32 i = 0; i < SLOTS; i++)
                if (Mc[i] > best) best = Mc[i], bi = i;
            if (!best) break;
            const char *n = name(K[bi]);
            if (n) plat_log("    %5.1f%%  %s\n", best * 100.0 / mt, n);
            else plat_log("    %5.1f%%  %08X\n", best * 100.0 / mt, K[bi]);
            Mc[bi] = 0;
        }
        memset(M, 0, SLOTS * 4);
        zmiss_total[z] = 0;
    }
    for (int k = 0; k < 40; k++) {
        u32 best = 0, bi = 0;
        for (u32 i = 0; i < SLOTS; i++)
            if (C[i] > best) best = C[i], bi = i;
        if (!best) break;
        const char *n = name(K[bi]);
        if (n) plat_log("  %5.1f%%  %s\n", best * 100.0 / t, n);
        else plat_log("  %5.1f%%  %08X\n", best * 100.0 / t, K[bi]);
        C[bi] = 0;
    }
    memset(K, 0, SLOTS * 4);
    memset(C, 0, SLOTS * 4);
    ztotal[z] = 0;
}

void prof_report(void) {
    if (!total) return;
    static const char *const sec_name[3] = {"3D scene (02062078)", "NNS_G3dDraw", "shapes one by one (0201290C)"};
    for (int b = 0; b < 3; b++)
        plat_log("  section %-28s %5.1f%% (game %.1f%%, runtime %.1f%%)\n", sec_name[b], sec_all[b] * 100.0 / total,
                 (sec_all[b] - sec_rt[b]) * 100.0 / total, sec_rt[b] * 100.0 / total);
    memset(sec_all, 0, sizeof sec_all);
    memset(sec_rt, 0, sizeof sec_rt);
    if (!ztotal[1] && !ztotal[2]) report_zone(0, 0);
    else {
        static const char *const zn[ZONES] = {"other", "slow (the valley)", "fast (the straights)"};
        for (int z = 0; z < ZONES; z++) report_zone(z, zn[z]);
    }
    total = 0;
}
#else
void prof_sample(void) {}
void prof_report(void) {}
#endif
