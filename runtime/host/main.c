/* Host build (macOS): runs the recompiled game headless for differential tests.
 *
 *   build/host/mkds rom/mkds.nds [-n FRAMES] [-i inputs.txt] [-o outdir]
 *
 * inputs.txt: lines "FRAMES KEYMASK" (DS key bits, 1 = held), as tools/harness/inputs.py writes.
 * Writes outdir/frames.tsv: frame, crc32 of main RAM / DTCM / ITCM.
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include "rt.h"

static FILE *rom;
static FILE *frames_out;
static u32 max_frames = 600;
static u32 *input_frames, *input_keys;
static int input_n;
static jmp_buf done;
static const char *outdir = "build/host_run";
static FILE *game_out; /* MKDS_GAMEHASH: outdir/game.tsv */

void plat_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void dump_ram(void);
void plat_fatal(const char *msg) {
    dump_ram();
    fprintf(stderr, "fatal at frame %u: %s\n", g_frame, msg);
    if (frames_out) fflush(frames_out);
    exit(2);
}

/* MKDS_ROMMAP=file: the image's 64 KB blocks the run read, OR-ed into that file's bitmap at exit
 * (the working set a PSP would need in RAM) */
static u8 rom_used[1024];
static void rommap_write(void) {
    const char *p = getenv("MKDS_ROMMAP");
    if (!p) return;
    u8 old[1024] = {0};
    FILE *f = fopen(p, "rb");
    if (f) { if (fread(old, 1, sizeof old, f) != sizeof old) {} fclose(f); }
    for (int i = 0; i < 1024; i++) old[i] |= rom_used[i];
    f = fopen(p, "wb");
    if (f) fwrite(old, 1, sizeof old, f), fclose(f);
}
int plat_rom_read(u32 off, void *dst, u32 len) {
    static int reg;
    if (!reg++) atexit(rommap_write);
    for (u32 b = off >> 16; len && b <= (off + len - 1) >> 16 && b < 8192; b++) rom_used[b >> 3] |= (u8)(1 << (b & 7));
    fseek(rom, off, SEEK_SET);
    return fread(dst, 1, len, rom) == len;
}

/* save memory: MKDS_SAVE=path loads it; runs start from a blank (erased) chip otherwise */
void plat_save_load(u8 *buf, u32 size) {
    const char *p = getenv("MKDS_SAVE");
    FILE *f = p ? fopen(p, "rb") : 0;
    if (!f) return;
    if (fread(buf, 1, size, f) != size) fprintf(stderr, "save: short read\n");
    fclose(f);
}

#include <time.h>
#include <math.h>
u64 plat_time_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000u + (u64)ts.tv_nsec / 1000u;
}

/* fixed clock: runs must be reproducible */
void plat_clock(u32 *y, u32 *mo, u32 *d, u32 *dow, u32 *h, u32 *mi, u32 *s) {
    *y = 2026, *mo = 10, *d = 11, *dow = 0, *h = 12, *mi = 0, *s = 0;
}

static u32 script_keys(void) {
    u32 f = 0;
    for (int i = 0; i < input_n; i++) {
        if (g_frame < f + input_frames[i]) return input_keys[i];
        f += input_frames[i];
    }
    extern int g_cpu_player;
    u32 autodrive_keys(void);
    extern int g_net_bot;
    if (getenv("MKDS_BOT_STOP") && atoi(getenv("MKDS_BOT_STOP")) && g_frame > (u32)atoi(getenv("MKDS_BOT_STOP")) && g_frame < (u32)atoi(getenv("MKDS_BOT_STOP")) + 14000 && (s16)rd16(0x021653BA) == 2 && rd32(rd32(0x021755FC) + 0x4CC) != 1) {
        /* tests: a racer who stands still for good */
    } else if (getenv("MKDS_AUTOPILOT")) { /* as the PSP's mkds_autopilot (ui.c ui_autopilot_keys): the player's own pad */
        u32 res = rd32(0x021755FCu), karts = rd32(0x0217ACF8u), c = rd32(0x02175600u);
        int scene = (s16)rd16(0x021653BAu), over = (res >> 22) == 8 && rd32(res + 0x4CC) == 1;
        if (scene != 2 || over) return (g_frame % 60) < 4 ? 1u : 0u;
        if ((karts >> 22) != 8 || (c >> 22) != 8) return 1;
        u32 cfg = rd32(0x021759A0u), own = (cfg >> 22) == 8 ? rd8(cfg + 0x62) : 0; /* a console that joined is not racer 0 */
        if (own < 8) karts += own * 0x5A8;
        float kx = (float)(s32)rd32(karts + 0x80), kz = (float)(s32)rd32(karts + 0x88);
        u32 pts = rd32(c + 0x64), n = rd32(c + 0x68);
        if ((pts >> 22) != 8 || n < 3 || n > 511) return 1;
        static u32 at, race_frame;
        if (g_frame - race_frame > 120) at = 0;
        race_frame = g_frame;
        /* against a wall (24.12.2026: the player's opponent stood off the road for a whole race): no way made in 2 s,
         * so back for one, then on from the nearest point of the route */
        static float wx, wz;
        static u32 wat, back;
        u32 look = 4;
        if (g_frame - wat > 300) wat = g_frame, wx = kx, wz = kz, back = 0;
        else if (g_frame - wat == 120) {
            float mx = (kx - wx) / 4096, mz = (kz - wz) / 4096;
            if (mx * mx + mz * mz < 60 * 60 && rd32(res + 8)) back = g_frame + 60, fprintf(stderr, "autopilot: stuck at %d,%d, frame %u\n", (int)(kx / 4096), (int)(kz / 4096), g_frame);
            wat = g_frame, wx = kx, wz = kz;
        }
        if (back && (s32)(back - g_frame) <= 0) back = 0, look = n;
        u32 best = at;
        float bd = 1e30f;
        for (u32 k = 0; k < look; k++) {
            u32 i = (at + k) % n;
            float dx = (float)(s32)rd32(pts + i * 24) - kx, dz = (float)(s32)rd32(pts + i * 24 + 8) - kz;
            if (dx * dx + dz * dz < bd) bd = dx * dx + dz * dz, best = i;
        }
        at = best;
        u32 t = (best + 2) % n;
        float tx = (float)(s32)rd32(pts + t * 24), tz = (float)(s32)rd32(pts + t * 24 + 8);
        float fx = (float)(s32)rd32(karts + 0x50), fz = (float)(s32)rd32(karts + 0x58);
        float dx = tx - kx, dz = tz - kz, len = sqrtf(dx * dx + dz * dz) * 4096.0f;
        float cross = len > 0 ? (fx * dz - fz * dx) / len : 0;
        if (back) return 2u | (cross > 0 ? 1u << 5 : 1u << 4);
        static int lp = -1; /* MKDS_BOT_L=N: the item button for 6 frames every N, as below */
        if (lp < 0) lp = getenv("MKDS_BOT_L") ? atoi(getenv("MKDS_BOT_L")) : 0;
        u32 use = lp && g_frame % (u32)lp < 6 ? 1u << 9 : 0;
        return use | 1u | (cross > 0.06f ? 1u << 4 : cross < -0.06f ? 1u << 5 : 0);
    }
    u32 k = g_cpu_player || g_net_bot ? autodrive_keys() : 0;
    /* MKDS_BOT_L=N (test runs): the item button (L) pressed for 6 frames every N frames of the race,
     * as a player's input (it goes through the netcode like any key) */
    static int bot_l = -2;
    static u32 race_at;
    if (bot_l == -2) bot_l = getenv("MKDS_BOT_L") ? atoi(getenv("MKDS_BOT_L")) : -1;
    /* MKDS_DS_GIVE=S (test runs, every copy): at data-sharing step S every kart gets one blue shell
     * (item 7), the same game state on every console */
    static int give_step = -2, given;
    if (give_step == -2) give_step = getenv("MKDS_DS_GIVE") ? atoi(getenv("MKDS_DS_GIVE")) : -1;
    extern u32 wm_ds_step(void);
    if (give_step > 0 && !given && (s16)rd16(0x021653BAu) == 2 && wm_ds_step() >= (u32)give_step) {
        u32 m = rd32(0x0217BC2Cu);
        if ((m >> 22) == 8) {
            for (u32 i = 0; i < 8; i++) wr32(m + 0x4C + i * 0x210, 7), wr32(m + 0x54 + i * 0x210, 1);
            given = 1, fprintf(stderr, "DS_GIVE step %u frame %u: a blue shell to every kart\n", wm_ds_step(), g_frame);
        }
    }
    if (bot_l > 0 && (s16)rd16(0x021653BAu) == 2) {
        if (!race_at) race_at = g_frame;
        if ((g_frame - race_at) % (u32)bot_l < 6) k |= 1u << 9;
    }
    return k;
}

/* MKDS_AUTOGAS (test runs): the PSP's auto gas on the host (ui.c autogas_now: in a running race, its
 * clock past 0 and not over, A unless B), for comparing a run with it to one holding A by script;
 * MKDS_AUTOGAS_LOG prints the frame the race clock starts */
/* MKDS_PRESSHOLD (test runs): ui.c press_hold, × and ○ pressed while a menu screen is still deaf
 * held and given once it listens (the same rules, once a frame) */
static u32 press_hold_host(u32 k) {
    static int scr_was = -2;
    static u32 since, deaf_from, prev, held, give, give_n, swallow, xq;
    u32 m = rd32(0x0217B41Cu);
    int scr = (s16)rd16(0x021653BAu) == 1 && (m >> 22) == 8 ? (int)rd32(m + 0xC) : -1;
    if (scr != scr_was) scr_was = scr, since = g_frame, swallow |= held, held = give_n = xq = 0;
    swallow &= k; /* a press held for a screen that went before it listened: lost, as on the DS, and
                   * not a new press on the next one */
    k &= ~swallow;
    u32 e = k & ~prev;
    prev = k;
    if (scr < 0 || scr == 0 || scr == 2 || scr == 3 || scr == 24 || scr == 29 || scr == 31) return k; /* passing screens */
    int deaf = g_frame - since < 24;
    if (scr == 26 && !deaf) {
        u32 o = rd32(0x021A9BD4u);
        int ok = (o >> 22) == 8 && rd32(o) == 0x022CC794u;
        u32 st = ok ? rd32(o + 0x48) : 0, nx = ok ? rd32(o + 0x4C) : 0;
        deaf = ok && (st != nx || st == 3 || st == 4);
    }
    if (!deaf || !held) deaf_from = g_frame;
    if (deaf && g_frame - deaf_from < 60) {
        if (e & 3) fprintf(stderr, "PRESSHOLD %u screen %d holds %x\n", g_frame, scr, e & 3);
        if (e & 1) xq += xq < (scr == 26 ? 2u : 1u); /* the ghost: × and × (the card's question) both kept */
        if (e & 2) {
            if (xq) xq = 0; /* × then ○ before the screen listened: neither */
            else held |= 2;
        }
        held = (held & 2) | (xq ? 1u : 0u);
        k &= ~held;
    } else if (held && !give_n) {
        give = held, give_n = 3, fprintf(stderr, "PRESSHOLD %u screen %d gives %x\n", g_frame, scr, give);
        held = xq > 1 ? 1u : 0u, xq = xq > 1, deaf_from = g_frame; /* the second ×: when the question has opened */
    }
    if (give_n) give_n--, k |= give;
    return k;
}
u32 plat_keys(void) {
    u32 wm_auto_keys(u32 k); /* quick race: the group made, joined and started for the player */
    u32 k = wm_auto_keys(script_keys());
    static int ph = -1;
    if (ph < 0) ph = getenv("MKDS_PRESSHOLD") != 0;
    if (ph) {
        static u32 at = ~0u, in, out;
        if (g_frame != at || k != in) at = g_frame, in = k, out = press_hold_host(k);
        k = out;
    }
    static int on = -1;
    if (on < 0) on = getenv("MKDS_AUTOGAS") != 0;
    u32 res = rd32(0x021755FCu);
    int running = (s16)rd16(0x021653BAu) == 2 && (res >> 22) == 8 && rd32(res + 8) != 0 && rd8(res + 0x20 + 0x18) <= 3;
    static int logged;
    if (running && !logged && getenv("MKDS_AUTOGAS_LOG")) logged = 1, fprintf(stderr, "race clock runs from frame %u\n", g_frame);
    if (on && running) k = (k & 2) ? (k & ~1u) : (k | 1u);
    return k;
}

/* A guest frame that takes seconds is a hang: report where the code is. */
#include <signal.h>
#include <unistd.h>
static void dump_ram(void) {
    const char *p = getenv("MKDS_DUMP");
    if (!p) return;
    FILE *f = fopen(p, "wb");
    if (f) {
        extern u8 g_vram[];
        fwrite(g_main, 1, sizeof g_main, f);
        fwrite(g_vram, 1, VRAM_TOTAL, f); /* after main RAM: tools that read 4 MB are unaffected */
        fclose(f);
    }
}

static void on_alarm(int sig) {
    (void)sig;
    dump_ram();
    fprintf(stderr, "hang at frame %u\n", g_frame);
#ifdef RT_TRACE
    fprintf(stderr, "  last functions entered:");
    for (int i = 48; i > 0; i--) fprintf(stderr, " %08X", g_trace[(g_trace_i - i) & 255]);
    fprintf(stderr, "\n");
#endif
    _exit(3);
}

static u32 dump_every, shot_every;
static u64 t_last;

/* both screens as a 256x384 PNG */
static void write_png(const char *path) {
    static u8 raw[384 * (1 + 256 * 3)];
    u8 *o = raw;
    for (int y = 0; y < 384; y++) {
        *o++ = 0;
        const u16 *line = g_screen[y / 192][y % 192];
        for (int x = 0; x < 256; x++) {
            u16 c = line[x];
            *o++ = (u8)(((c & 31) << 3) | ((c & 31) >> 2));
            *o++ = (u8)((((c >> 5) & 31) << 3) | (((c >> 5) & 31) >> 2));
            *o++ = (u8)((((c >> 10) & 31) << 3) | (((c >> 10) & 31) >> 2));
        }
    }
    uLongf zlen = compressBound(sizeof raw);
    u8 *z = malloc(zlen);
    compress2(z, &zlen, raw, sizeof raw, 6);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    static const u8 sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    fwrite(sig, 1, 8, f);
    #define BE32(v) (u8)((v) >> 24), (u8)((v) >> 16), (u8)((v) >> 8), (u8)(v)
    u8 ihdr[17] = {'I', 'H', 'D', 'R', BE32(256), BE32(384), 8, 2, 0, 0, 0};
    u8 len[4] = {BE32(13)};
    fwrite(len, 1, 4, f);
    fwrite(ihdr, 1, 17, f);
    u32 crc = (u32)crc32(0, ihdr, 17);
    u8 cb[4] = {BE32(crc)};
    fwrite(cb, 1, 4, f);
    u8 l2[4] = {BE32((u32)zlen)};
    fwrite(l2, 1, 4, f);
    fwrite("IDAT", 1, 4, f);
    fwrite(z, 1, zlen, f);
    crc = (u32)crc32(crc32(0, (const u8 *)"IDAT", 4), z, zlen);
    u8 cb2[4] = {BE32(crc)};
    fwrite(cb2, 1, 4, f);
    u8 iend[12] = {0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
    fwrite(iend, 1, 12, f);
    fclose(f);
    free(z);
}

#ifdef RT_MEMSIM
/* a 16 KB 2-way set-associative cache with 64-byte lines and LRU, fed with guest data addresses */
#define MS_SETS 128
static u32 ms_tag[MS_SETS][2], ms_lru[MS_SETS];
static u64 ms_acc, ms_miss;
static int ms_on;
static u32 ms_region_miss[16]; /* by address >> 24 */
static u32 ms_kind[4]; /* main RAM, DTCM, ITCM, other */
static u32 ms_io[0x1000]; /* I/O accesses by register (word) */

u32 g_ms_mirror;
void memsim(u32 a) {
    /* accesses to main RAM's mirrors or past DTCM (0x02400000-0x02FFFFFF but not DTCM itself) */
    if ((a - 0x02400000u) < 0xC00000u && (a - 0x027E0000u) >= 0x4000u) {
        if (g_ms_mirror++ < 5) fprintf(stderr, "mirror access %08X (frame %u)\n", a, g_frame);
    }
    if (!ms_on) return;
    if ((a >> 24) == 4 && (a & 0xFFFFFF) < 0x4000) ms_io[(a & 0x3FFF) >> 2]++;
    ms_kind[(a - 0x02000000u) < 0x400000u ? 0 : (a - 0x027E0000u) < 0x4000u ? 1 : (a >> 24) == 1 ? 2 : 3]++;
    u32 line = a >> 6, set = line & (MS_SETS - 1), tag = line + 1;
    ms_acc++;
    if (ms_tag[set][0] == tag) { ms_lru[set] = 1; return; }
    if (ms_tag[set][1] == tag) { ms_lru[set] = 0; return; }
    ms_miss++;
    ms_region_miss[(a >> 24) & 15]++;
    int way = ms_lru[set];
    ms_tag[set][way] = tag;
    ms_lru[set] = !way;
}
static void memsim_frame(void) {
    const char *e = getenv("MKDS_MEMSIM");
    if (!e) return;
    u32 from = (u32)atoi(e), to = strchr(e, ':') ? (u32)atoi(strchr(e, ':') + 1) : from + 60;
    if (g_frame + 1 == from) ms_on = 1;
    if (g_frame + 1 == to) {
        ms_on = 0;
        u32 n = to - from;
        fprintf(stderr, "guest data per frame: %.0f accesses, %.0f misses (%.1f%%); misses by region:", (double)ms_acc / n,
                (double)ms_miss / n, 100.0 * ms_miss / (ms_acc ? ms_acc : 1));
        for (int r = 0; r < 16; r++)
            if (ms_region_miss[r]) fprintf(stderr, " %02X: %.0f", r, (double)ms_region_miss[r] / n);
        fprintf(stderr, "\nguest data accesses per frame: main RAM %.0f, DTCM %.0f, ITCM %.0f, other %.0f\n",
                (double)ms_kind[0] / n, (double)ms_kind[1] / n, (double)ms_kind[2] / n, (double)ms_kind[3] / n);
        for (int k = 0; k < 16; k++) {
            int best = 0;
            for (int i = 1; i < 0x1000; i++)
                if (ms_io[i] > ms_io[best]) best = i;
            if (!ms_io[best]) break;
            fprintf(stderr, "  I/O %08X: %.0f per frame\n", 0x04000000 + best * 4, (double)ms_io[best] / n);
            ms_io[best] = 0;
        }
    }
}
#else
static void memsim_frame(void) {}
#endif

#ifdef RT_COUNT
/* calls per guest function between the frames MKDS_COUNT=from:to */
#define CN 65536
static u32 cnt_key[CN], cnt_val[CN];
static int counting;
void rt_count(u32 a) {
    if (!counting) return;
    u32 h = (a * 2654435761u) >> 16;
    while (cnt_key[h] && cnt_key[h] != a) h = (h + 1) & (CN - 1);
    cnt_key[h] = a;
    cnt_val[h]++;
}
static int cmp_cnt(const void *x, const void *y) {
    u32 a = cnt_val[*(const int *)x], b = cnt_val[*(const int *)y];
    return a < b ? 1 : a > b ? -1 : 0;
}
static void count_frame(void) {
    const char *e = getenv("MKDS_COUNT");
    if (!e) return;
    u32 from = (u32)atoi(e), to = strchr(e, ':') ? (u32)atoi(strchr(e, ':') + 1) : from + 60;
    if (g_frame + 1 == from) counting = 1;
    if (g_frame + 1 == to) {
        counting = 0;
        static int idx[CN];
        int n = 0;
        u64 total = 0;
        for (int i = 0; i < CN; i++)
            if (cnt_key[i]) idx[n++] = i, total += cnt_val[i];
        qsort(idx, n, sizeof idx[0], cmp_cnt);
        fprintf(stderr, "calls per frame over %u frames: %.0f in %d functions\n", to - from, (double)total / (to - from), n);
        for (int i = 0; i < n && i < (getenv("MKDS_COUNT_ALL") ? n : 60); i++)
            fprintf(stderr, "  %08X %8.0f\n", cnt_key[idx[i]], (double)cnt_val[idx[i]] / (to - from));
    }
}
#else
static void count_frame(void) {}
#endif

static void icount_frame(void);
/* MKDS_RACELOG: every 300 frames the scene, and in a race the player's place and lap and whether the
 * race is over (results object *0x021755FC: places at +0x50 + i * 0x8C, over at +0x4CC) */
static void race_log(void) {
    static int on = -1;
    if (on < 0) on = getenv("MKDS_RACELOG") != 0;
    if (!on || g_frame % 300) return;
    u32 res = *(u32 *)&g_main[0x1755FC];
    int scene = (s16)*(u16 *)&g_main[0x1653BA];
    if ((res >> 22) == 8) {
        const u8 *r = g_main + (res & 0x3FFFFF);
        fprintf(stderr, "racelog f%u scene %d: place %u, lap %u, over %u\n", g_frame, scene, *(u16 *)(r + 0x50) & 15,
                *(u16 *)(r + 0x50) >> 4, *(u32 *)(r + 0x4CC));
    } else
        fprintf(stderr, "racelog f%u scene %d\n", g_frame, scene);
}
#include "assets.h"
static int scan_cb(const NrModel *m, u32 md, int mat) {
    fprintf(stderr, "  scan %s mat %d md %08X param %08X pltt %04X tex '%s'\n", m->name, mat, md, *(u32 *)&g_main[(md + 0x14) & 0x3FFFFF],
            *(u16 *)&g_main[(md + 0x1C) & 0x3FFFFF], m->mats[mat].tex);
    return 1;
}
static void scan_debug(void) {
    static long at = -2;
    if (at == -2) at = getenv("MKDS_SCAN_AT") ? atol(getenv("MKDS_SCAN_AT")) : -1;
    static u32 files[256];
    if ((long)g_frame == at) fprintf(stderr, "scan: %d models\n", nr_each_model_in(files, nr_find_models(files, 256), scan_cb));
}
static void dump_at(void) { /* MKDS_DUMP_AT=frame[,frame...]: main RAM to MKDS_DUMP then (a list: MKDS_DUMP.frame each) */
    const char *at = getenv("MKDS_DUMP_AT"), *p = getenv("MKDS_DUMP");
    if (!at || !p) return;
    int list = strchr(at, ',') != 0;
    for (char *e; *at; at = *e ? e + 1 : e) {
        long f = strtol(at, &e, 10);
        if (e == at) break;
        if ((long)g_frame != f) continue;
        if (!list) { dump_ram(); continue; }
        char path[512];
        snprintf(path, sizeof path, "%s.%ld", p, f);
        FILE *o = fopen(path, "wb");
        if (o) fwrite(g_main, 1, sizeof g_main, o), fclose(o);
    }
}
/* MKDS_WIN_CUP (test runs): as the PSP's mkds_win_cup, the player's Grand Prix total after race 3
 * raised to 120 during the last race, so the game awards the gold and runs its unlock check */
static void win_cup(void) {
    static int on = -1;
    if (on < 0) on = getenv("MKDS_WIN_CUP") != 0;
    if (!on || (s16)rd16(0x021653BAu) != 2) return;
    u32 g = rd32(0x0217A9FCu);
    if ((g >> 22) != 8) return;
    int last = -1;
    for (int r = 0; r < 4; r++)
        for (int i = 0; i < 8; i++)
            if (rd8(g + (u32)(r * 8 + i) * 10 + 2)) last = r;
    if (last == 2 && rd16(g + 2 * 8 * 10) < 120) {
        wr16(g + 2 * 8 * 10, 120), wr8(g + 2 * 8 * 10 + 2, 1);
        fprintf(stderr, "win cup at frame %u\n", g_frame);
    }
}
/* MKDS_SAVE_POKE=off=value[,off=value]: bytes written into the save's RAM copy (*(*0x0217A9E8) + off)
 * from frame 250 on, to see how the game shows a record value (test runs) */
static void save_poke(void) {
    const char *p = getenv("MKDS_SAVE_POKE");
    static long from = -2;
    if (from == -2) from = getenv("MKDS_SAVE_POKE_FROM") ? atol(getenv("MKDS_SAVE_POKE_FROM")) : 250;
    if (!p || (long)g_frame < from) return;
    u32 sv = rd32(0x0217A9E8), sb = (sv >> 22) == 8 ? rd32(sv) : 0;
    if ((sb >> 22) != 8) return;
    while (*p) {
        char *e;
        u32 off = (u32)strtoul(p, &e, 0);
        if (*e != '=') break;
        u32 v = (u32)strtoul(e + 1, &e, 0);
        wr8(off >= 0x02000000u ? off : sb + off, (u8)v); /* an absolute address, or an offset in the save */
        p = *e == ',' ? e + 1 : e;
    }
}
/* MKDS_PEN=from-to:x,y[;from-to:x,y...] (test runs): the pen down at a bottom-screen pixel */
int plat_pen(int *x, int *y) {
    const char *p = getenv("MKDS_PEN");
    while (p && *p) {
        char *e;
        long a = strtol(p, &e, 10), b = strtol(e + 1, &e, 10);
        int px = (int)strtol(e + 1, &e, 10), py = (int)strtol(e + 1, &e, 10);
        if ((long)g_frame >= a && (long)g_frame <= b) return *x = px, *y = py, 1;
        p = *e == ';' ? e + 1 : e;
        if (*e != ';') break;
    }
    return 0;
}
/* MKDS_NAME_AT=frame:name[,frame:name] (test runs): at that frame the name goes where the PSP's system
 * keyboard puts it (ui.c osk_keys): the game keyboard's field (*0x0217D3E0 + 0x44) and its string
 * (*0x0217B314 + 0x38: text at +0x50, length +0xE, last index +0x10, when it looks like that) */
static void name_at(void) {
    const char *p = getenv("MKDS_NAME_AT");
    while (p && *p) {
        char *e;
        long f = strtol(p, &e, 10);
        if (*e != ':') return;
        const char *nm = e + 1;
        int n = 0;
        while (nm[n] && nm[n] != ',' && n < 10) n++;
        if ((long)g_frame == f) {
            u32 kb = rd32(0x0217D3E0), st = rd32(0x0217B314) + 0x38;
            fprintf(stderr, "name_at f%u: kb %08X st %08X text %08X max %u\n", g_frame, kb, st, rd32(st + 8), rd16(st + 0x12));
            if ((kb >> 22) == 8)
                for (int i = 0; i < 11; i++) wr16(kb + 0x44 + (u32)i * 2, i < n ? (u8)nm[i] : 0);
            if ((st >> 22) == 8 && rd32(st + 8) == st + 0x50 && rd16(st + 0x12) == 10) {
                for (int i = 0; i < 11; i++) wr16(st + 0x50 + (u32)i * 2, i < n ? (u8)nm[i] : 0);
                wr16(st + 0xE, (u16)n);
                wr16(st + 0x10, (u16)(n - 1));
            }
        }
        p = strchr(nm, ',');
        if (!p) return;
        p++;
    }
}
/* MKDS_PEEK=from:ptr:off[:off...] (test runs): from that frame, each frame whose value changed, the u32
 * at *ptr + off for each off (hex), with the keys the script gives */
static void peek_log(void) {
    static long from = -2;
    static u32 ptr, offs[8], n, last[8];
    if (from == -2) {
        const char *p = getenv("MKDS_PEEK");
        from = -1;
        if (p) {
            char *e;
            from = strtol(p, &e, 0);
            if (*e == ':') ptr = (u32)strtoul(e + 1, &e, 16);
            while (*e == ':' && n < 8) offs[n++] = (u32)strtoul(e + 1, &e, 16);
        }
    }
    if (from < 0 || (long)g_frame < from) return;
    u32 b = rd32(ptr), v[8];
    int ch = 0;
    if (!n) { /* no offsets: the word at ptr itself */
        static u32 lb = 1;
        if (b != lb) fprintf(stderr, "PEEK %u keys %x: %x\n", g_frame, script_keys(), b), lb = b;
        return;
    }
    for (u32 i = 0; i < n; i++) v[i] = (b >> 22) == 8 ? rd32(b + offs[i]) : 0xDEAD, ch |= v[i] != last[i], last[i] = v[i];
    if (!ch) return;
    fprintf(stderr, "PEEK %u keys %x:", g_frame, script_keys());
    for (u32 i = 0; i < n; i++) fprintf(stderr, " %x", v[i]);
    fprintf(stderr, "\n");
}
/* MKDS_ITEMLOG (test runs): in a race, each racer's held item and the live objects per item pool, on
 * every change (which pool an item lands in when a racer uses it) */
static void item_log(void) {
    static int on = -1;
    if (on < 0) on = getenv("MKDS_ITEMLOG") != 0;
    if (!on || (s16)rd16(0x021653BAu) != 2) return;
    u32 m = rd32(0x0217BC2Cu);
    if ((m >> 22) != 8) return;
    u32 t = rd32(m + 0x18);
    if ((t >> 22) != 8) return;
    char line[2048];
    int n = 0;
    for (int i = 0; i < 8; i++) n += snprintf(line + n, sizeof line - n, "%d ", (int)rd32(m + 0x4C + (u32)i * 0x210));
    n += snprintf(line + n, sizeof line - n, "| ");
    for (int k = 0; k < 14; k++) {
        u32 e = t + (u32)k * 0x44, p = rd32(e + 0x14), c = rd32(e + 0x18), live = 0;
        for (u32 i = 0; (p >> 22) == 8 && c < 64 && i < c; i++) {
            u32 o = rd32(p + i * 4);
            if ((o >> 22) == 8 && rd32(o + 0x34)) live = live * 0 + live + 1, n += snprintf(line + n, sizeof line - n, "%d:%x/%x ", k, rd32(o + 0x34), rd32(o + 0x14) & 0xFF);
        }
        (void)live;
    }
    static char last[2048];
    if (strcmp(line, last)) fprintf(stderr, "ITEMS %u %s\n", g_frame, line), strcpy(last, line);
}
/* MKDS_OAMLOG=from:to:every (test runs): the sub engine's visible OBJs (tile, x, y) */
static void oam_log(void) {
    static u32 lo = ~0u, hi, ev;
    if (lo == ~0u) {
        lo = 0, hi = 0, ev = 1;
        if (getenv("MKDS_OAMLOG")) sscanf(getenv("MKDS_OAMLOG"), "%u:%u:%u", &lo, &hi, &ev);
    }
    if (!hi || g_frame < lo || g_frame > hi || (g_frame - lo) % ev) return;
    extern u8 g_oam[];
    fprintf(stderr, "OAM %u", g_frame);
    for (int i = 0; i < 128; i++) {
        const u8 *o = g_oam + 0x400 + i * 8;
        u16 a0 = o[0] | o[1] << 8, a1 = o[2] | o[3] << 8, a2 = o[4] | o[5] << 8;
        if ((a0 & 0x300) == 0x200) continue; /* hidden */
        fprintf(stderr, " %x@%d,%d", a2 & 0x3FF, a1 & 0x1FF, a0 & 0xFF);
    }
    fprintf(stderr, "\n");
}
/* MKDS_GIVE=frame:item[,frame:item...] (test runs): the player's item slot gets that item (one) at
 * those frames (*0x0217BC2C + 0x4C id, + 0x54 count) */
static void give_item(void) {
    const char *p = getenv("MKDS_GIVE");
    if (!p || (s16)rd16(0x021653BAu) != 2) return;
    u32 m = rd32(0x0217BC2Cu);
    if ((m >> 22) != 8) return;
    while (*p) {
        char *e;
        u32 f = (u32)strtoul(p, &e, 0), id = *e == ':' ? (u32)strtoul(e + 1, &e, 0) : 19;
        if (f == g_frame) wr32(m + 0x4C, id), wr32(m + 0x54, 1), fprintf(stderr, "GIVE %u item %u\n", g_frame, id);
        p = *e == ',' ? e + 1 : e;
        if (!*e) break;
    }
}
/* MKDS_ITEMSET=n (test runs): the VS item set as ui.c applies it (1 no blue shell, 2 none, 3 the CPUs
 * draw from the player's odds), in every race scene */
static void item_set_test(void) {
    const char *e = getenv("MKDS_ITEMSET");
    if (!e || (s16)rd16(0x021653BAu) != 2) return;
    int set = atoi(e);
    u32 pl = rd32(0x0217BC44u + 4), cpu = rd32(0x0217BC4Cu + 4);
    if ((pl >> 22) != 8 || (cpu >> 22) != 8) return;
    for (int r = 0; r < 8; r++)
        for (int i = 0; i < 18; i++) {
            u32 a = pl + (u32)r * 36 + (u32)i * 2, c = cpu + (u32)r * 36 + (u32)i * 2;
            if ((set == 1 && i == 7) || set == 2) wr16(a, 0), wr16(c, 0);
            if (set == 3) wr16(c, rd16(a));
            if (set >= 100) wr16(a, i == set - 100 ? 200 : 0), wr16(c, i == set - 100 ? 200 : 0); /* only item set-100 */
            if (set == 4) wr16(a, 0), wr16(c, 0);
            if (set == 5 || set == 6) { /* as ui.c's SHELLS ONLY / BANANAS ONLY (no zero rows: see ui.c) */
                u32 keep = set == 5 ? (1u << 0) | (1u << 1) | (1u << 7) | (1u << 9) | (1u << 10) : (1u << 2) | (1u << 11);
                if (!(keep >> i & 1)) wr16(a, 0), wr16(c, 0);
                if (i == 17)
                    for (u32 tb = 0; tb < 2; tb++) {
                        u32 row = (tb ? cpu : pl) + (u32)r * 36, sum = 0, first = 99;
                        for (u32 q = 0; q < 18; q++) { sum += rd16(row + q * 2); if (first == 99 && (keep >> q & 1)) first = q; }
                        if (!sum) wr16(row + first * 2, 1);
                    }
            }
        }
}
/* MKDS_VS_ALLCUPS (test runs): every cup open on a cup screen, in its object only (ui.c COURSES ALL) */
static void all_cups_test(void) {
    if (getenv("MKDS_VS_MIRROR") && (s16)rd16(0x021653BAu) == 1) { /* VS rules' class as Mirror (3), unlock or not */
        u32 r = rd32(0x0217D348u);
        if ((r >> 22) == 8) wr32(r + 0x68, 3);
    }
    if (!getenv("MKDS_VS_ALLCUPS") || (s16)rd16(0x021653BAu) != 1) return;
    u32 o = rd32(0x0217D340u);
    if ((o >> 22) != 8) return;
    for (u32 c = 0; c < 8; c++) wr32(o + 0x48 + c * 4, rd32(o + 0x48 + c * 4) | 1);
}
/* MKDS_SHYGUY=kart (test runs): when the race scene comes, racer 0 is Shy Guy (character 12) with
 * that kart in the race setup, before the race loads its models */
static void shyguy_test(void) {
    const char *e = getenv("MKDS_SHYGUY");
    static int was;
    int sc = (s16)rd16(0x021653BAu);
    /* the menus' state (*0x02174DFC: 8 racers x 0x18, +0 character, +4 kart): Shy Guy from the cup
     * screens on (screen 7 Grand Prix cup, 23 and 25 time trials, 11-13 VS), the driver put back on
     * any other menu screen (the menus have no Shy Guy model) */
    static u32 saved_ch = ~0u, saved_k;
    u32 m = rd32(0x02174DFCu), mgr = rd32(0x0217B41Cu);
    int scr = (mgr >> 22) == 8 ? (int)rd32(mgr + 0xC) : -1;
    /* as ui.c: once the race menu decides on CHANGE DRIVER (5) or QUIT (9) (its manager's +0xC 1,
     * +0x24 the item), the stand-in back in the menus' state, the race setup and the kart select */
    static u32 stand_ch = ~0u, stand_k;
    if (saved_ch != ~0u) stand_ch = saved_ch, stand_k = saved_k;
    if (e && sc == 2 && stand_ch != ~0u && (m >> 22) == 8) {
        u32 pm = rd32(0x0217B334u), c = rd32(0x021759A0u), q = rd32(0x0217ACE8u);
        u32 id = (pm >> 22) == 8 && rd32(pm + 0xC) == 1 ? rd32(pm + 0x24) : 99;
        static u32 done_at;
        if ((id == 5 || id == 9) && g_frame - done_at > 60) {
            done_at = g_frame;
            if (rd32(m) == 12) wr32(m, stand_ch), wr32(m + 4, stand_k);
            saved_ch = ~0u;
            if ((c >> 22) == 8 && rd32(c + 0x68) == 12) wr32(c + 0x68, stand_ch), wr32(c + 0x6C, stand_k);
            if ((q >> 22) == 8 && rd32(q + 0x24) == 12) wr32(q + 0x24, stand_ch), wr32(q + 0x28, stand_k);
            fprintf(stderr, "SHYGUY back %u (menu item %u)\n", g_frame, id);
        }
    }
    if (e && sc == 1 && (m >> 22) == 8) {
        int at_cup = scr == 7 || scr == 23 || scr == 25 || scr == 26 || (scr >= 11 && scr <= 13);
        if (at_cup) {
            if (saved_ch == ~0u) saved_ch = rd32(m), saved_k = rd32(m + 4);
            const char *c = getenv("MKDS_SHYGUY_CH"); /* (another character instead, for comparing the CPU field) */
            wr32(m, c ? (u32)atoi(c) : 12), wr32(m + 4, (u32)atoi(e));
        } else if (saved_ch != ~0u) wr32(m, saved_ch), wr32(m + 4, saved_k), saved_ch = ~0u;
    }
    if (sc == 2 && was != 2) { /* the field as the race has it */
        u32 c = rd32(0x021759A0u);
        if ((c >> 22) == 8) {
            fprintf(stderr, "FIELD %u", g_frame);
            for (int i = 0; i < 8; i++) fprintf(stderr, " %d", (int)rd32(c + 0x68 + (u32)i * 0x30));
            fprintf(stderr, "\n");
        }
    }
    was = sc;
}
/* MKDS_REDTEST (test runs): every 300 frames of a race the racer just behind the player gets a red
 * shell (as the PSP's mkds_give_red); each live red shell's distance to the player, the angle of its
 * last move toward the player and its +0x14 flags are logged every frame it moves (REDSHELL) */
static void red_test(void) {
    if (!getenv("MKDS_REDTEST") || (s16)rd16(0x021653BAu) != 2) return;
    u32 m = rd32(0x0217BC2Cu), res = rd32(0x021755FCu), karts = rd32(0x0217ACF8u);
    if ((m >> 22) != 8 || (res >> 22) != 8 || (karts >> 22) != 8) return;
    int me = rd16(res + 0x50) & 15;
    if (g_frame % 300 == 0)
        for (int i = 1; i < 8; i++)
            if ((rd16(res + 0x50 + (u32)i * 0x8C) & 15) == me + 1 && rd32(m + 0x4C + (u32)i * 0x210) == 19)
                wr32(m + 0x4C + (u32)i * 0x210, 1), wr32(m + 0x54 + (u32)i * 0x210, 1), fprintf(stderr, "REDGIVE %u racer %d\n", g_frame, i);
    u32 t = rd32(m + 0x18);
    if ((t >> 22) != 8) return;
    u32 e = t + 1 * 0x44, p = rd32(e + 0x14), c = rd32(e + 0x18);
    float px = (float)(s32)rd32(karts + 0x80) / 4096, pz = (float)(s32)rd32(karts + 0x88) / 4096;
    static float lx[32], lz[32];
    for (u32 j = 0; (p >> 22) == 8 && j < c && j < 32; j++) {
        u32 o = rd32(p + j * 4);
        if ((o >> 22) != 8 || !rd32(o + 0x34)) continue;
        float sx = (float)(s32)rd32(o + 0x50) / 4096, sz = (float)(s32)rd32(o + 0x58) / 4096;
        float dx = sx - px, dz = sz - pz, d = sqrtf(dx * dx + dz * dz), vx = sx - lx[j], vz = sz - lz[j], vl = sqrtf(vx * vx + vz * vz);
        float cosang = vl > 0 && d > 0 ? (-dx * vx - dz * vz) / (vl * d) : 0;
        fprintf(stderr, "REDSHELL %u #%u st %u f14 %x d %.0f v %.1f cos %.2f\n", g_frame, j, rd32(o + 0x34), rd32(o + 0x14), d, vl, cosang);
        lx[j] = sx, lz[j] = sz;
    }
}
static void no_items_test(void) { /* MKDS_ITEMSET=4: every racer's item slot emptied each frame (NO ITEMS) */
    const char *e = getenv("MKDS_ITEMSET");
    if (!e || atoi(e) != 4 || (s16)rd16(0x021653BAu) != 2) return;
    u32 m = rd32(0x0217BC2Cu);
    if ((m >> 22) != 8) return;
    for (int i = 0; i < 8; i++) {
        u32 a = m + 0x4C + (u32)i * 0x210;
        if (rd32(a - 0x30)) fprintf(stderr, "ROULETTE %u racer %d stopped\n", g_frame, i);
        wr32(a - 0x30, 0), wr32(a - 0x2C, 0), wr32(a - 0x20, 19); /* the roulette (spinning, its timer, the item it will give) */
        wr32(a, 19), wr32(a + 8, 0);
    }
}
void plat_vblank(void) {
    if (getenv("MKDS_WAKELOG") && g_frame % 300 == 0) { extern u32 g_timer_wakes; static u32 last; extern u32 g_timer_wake_by[4]; fprintf(stderr, "wakes f%u scene %d: %u in 300 frames (by timer %u %u %u %u; cnt %04X %04X %04X %04X)\n", g_frame, (s16)rd16(0x021653BAu), g_timer_wakes - last, g_timer_wake_by[0], g_timer_wake_by[1], g_timer_wake_by[2], g_timer_wake_by[3], IO16(0x102), IO16(0x106), IO16(0x10A), IO16(0x10E)); last = g_timer_wakes; } give_item(); red_test(); no_items_test(); all_cups_test(); shyguy_test(); item_set_test(); item_log(); oam_log(); count_frame(); memsim_frame(); icount_frame(); race_log(); scan_debug(); dump_at(); win_cup(); save_poke(); name_at(); peek_log(); }

/* the GE checker's per-frame pass (tools/gecheck), only in its build */
void gecheck_frame(void) __attribute__((weak));
void plat_frame(void) {
    alarm(5);
    if (gecheck_frame) gecheck_frame();
    if (getenv("MKDS_NET")) { /* networked copies run at the DS's own pace (59.83 Hz) */
        static u64 next;
        u64 now = plat_time_us();
        if (!next || now > next + 100000) next = now;
        static int step_us; /* MKDS_FRAME_US: another console's clock (a PSP's 16683) */
        if (!step_us) step_us = getenv("MKDS_FRAME_US") ? atoi(getenv("MKDS_FRAME_US")) : 16715;
        next += (u32)step_us;
        if (next > now) usleep((useconds_t)(next - now));
    }
    {
        extern int g_batch_log;
        g_batch_log = getenv("MKDS_BATCHLOG") && g_frame + 1 == (u32)atoi(getenv("MKDS_BATCHLOG"));
        extern int g_gx_log;
        if (getenv("MKDS_GXLOG") && g_frame + 1 == (u32)atoi(getenv("MKDS_GXLOG"))) g_gx_log = 8;
    }
    if (getenv("MKDS_DISPLOG")) { /* display registers per frame: MKDS_DISPLOG=from:to */
        static u32 lo = ~0u, hi;
        if (lo == ~0u) sscanf(getenv("MKDS_DISPLOG"), "%u:%u", &lo, &hi);
        if (g_frame >= lo && g_frame <= hi)
            fprintf(stderr, "f%u POWCNT1 %04X DISPCNT %08X sub %08X DISPCAPCNT %08X BRIGHT %04X sub %04X\n", g_frame, IO16(0x304), IO32(0),
                    IO32(0x1000), IO32(0x64), IO16(0x6C), IO16(0x106C));
    }
    if (getenv("MKDS_TIMING")) {
        u64 now = plat_time_us();
        static u64 acc;
        static int n;
        if (t_last) acc += now - t_last;
        if (++n == 60) {
            fprintf(stderr, "f%u ms/frame: game %.3f 2d %.3f 3d %.3f\n", g_frame + 1, (acc - g_time_2d - g_time_3d) / 60000.0,
                    g_time_2d / 60000.0, g_time_3d / 60000.0);
            acc = 0;
            n = 0;
            g_time_2d = g_time_3d = 0;
        }
        t_last = now;
    }
    if (getenv("MKDS_GXHIST") && g_frame + 1 == 2000) {
        extern u32 g_gx_hist[256];
        memset(g_gx_hist, 0, sizeof g_gx_hist);
    }
    if (getenv("MKDS_GXHIST") && g_frame + 1 == 2060) {
        extern u32 g_gx_hist[256];
        for (int i = 0; i < 256; i++)
            if (g_gx_hist[i]) fprintf(stderr, "gx cmd %02X: %u per frame\n", i, g_gx_hist[i] / 60);
    }
    if (getenv("MKDS_GXSTAT") && (g_frame + 1) % 60 == 0) {
        extern u32 g_gx_stat[6];
        fprintf(stderr, "f%u gx polys: full %u far %u clipped %u culled %u kept %u, vertices %u\n", g_frame + 1,
                g_gx_stat[0], g_gx_stat[1], g_gx_stat[2], g_gx_stat[3], g_gx_stat[4], g_gx_stat[5]);
        memset(g_gx_stat, 0, sizeof g_gx_stat);
        extern u32 g_gx_dl_why[8], g_gx_dl_stat[4];
        fprintf(stderr, "    lists: texgen %u shadow %u texmtx %u pos %u toon %u depth-eq %u | lit CPU %u GE %u | pieces GE %u culled %u CPU %u\n",
                g_gx_dl_why[0], g_gx_dl_why[1], g_gx_dl_why[2], g_gx_dl_why[3], g_gx_dl_why[6], g_gx_dl_why[7], g_gx_dl_why[4],
                g_gx_dl_why[5], g_gx_dl_stat[0], g_gx_dl_stat[1], g_gx_dl_stat[2]);
        memset(g_gx_dl_why, 0, sizeof g_gx_dl_why);
        memset(g_gx_dl_stat, 0, sizeof g_gx_dl_stat);
        extern u32 g_gx_box_why[5];
        fprintf(stderr, "    CPU boxes: w<=0 %u far %u near %u guard x %u guard y %u\n", g_gx_box_why[0], g_gx_box_why[1],
                g_gx_box_why[2], g_gx_box_why[3], g_gx_box_why[4]);
        memset(g_gx_box_why, 0, sizeof g_gx_box_why);
        extern u32 g_gx_geclip_stat[4];
        fprintf(stderr, "    near-plane pieces: GE %u culled %u CPU %u, clusters split %u\n", g_gx_geclip_stat[0], g_gx_geclip_stat[1],
                g_gx_geclip_stat[2], g_gx_geclip_stat[3]);
        memset(g_gx_geclip_stat, 0, sizeof g_gx_geclip_stat);
        extern u32 g_gx_tri_why[4];
        fprintf(stderr, "    CPU-piece triangles: near %u far %u guard %u, to the GE %u\n", g_gx_tri_why[0], g_gx_tri_why[1],
                g_gx_tri_why[2], g_gx_tri_why[3]);
        memset(g_gx_tri_why, 0, sizeof g_gx_tri_why);
        extern u32 g_gx_lit_why[3];
        fprintf(stderr, "    CPU-lit lists: no buffer %u, shininess table %u, matrix %u\n", g_gx_lit_why[0], g_gx_lit_why[1],
                g_gx_lit_why[2]);
        memset(g_gx_lit_why, 0, sizeof g_gx_lit_why);
    }
    if (getenv("MKDS_FOGLOG") && shot_every && (g_frame + 1) % shot_every == 0) {
        fprintf(stderr, "f%u fog: DISP3DCNT %04X color %08X offset %04X table", g_frame + 1, IO16(0x060), IO32(0x358), IO16(0x35C));
        for (int i = 0; i < 32; i++) fprintf(stderr, " %u", g_io[0x360 + i] & 0x7F);
        fprintf(stderr, "\n");
    }
    if (getenv("MKDS_IOLOG") && shot_every && (g_frame + 1) % shot_every == 0)
        fprintf(stderr, "f%u POWCNT1 %04X DISPCNT A %08X B %08X CAP %08X DISP3DCNT %04X MB %04X %04X\n", g_frame + 1, IO16(0x304),
                IO32(0x000), IO32(0x1000), IO32(0x064), IO16(0x060), IO16(0x06C), IO16(0x106C));
    if (getenv("MKDS_IOLOG") && shot_every && (g_frame + 1) % shot_every == 0)
        for (int e = 0; e < 2; e++)
            fprintf(stderr, "    %s BGCNT %04X %04X %04X %04X BG2 PA %04X PB %04X PC %04X PD %04X X %08X Y %08X VRAMCNT %02X %02X %02X %02X %02X %02X %02X %02X %02X\n",
                    e ? "sub " : "main", IO16(e * 0x1000 + 8), IO16(e * 0x1000 + 10), IO16(e * 0x1000 + 12), IO16(e * 0x1000 + 14),
                    IO16(e * 0x1000 + 0x20), IO16(e * 0x1000 + 0x22), IO16(e * 0x1000 + 0x24), IO16(e * 0x1000 + 0x26),
                    IO32(e * 0x1000 + 0x28), IO32(e * 0x1000 + 0x2C), g_io[0x240], g_io[0x241], g_io[0x242], g_io[0x243], g_io[0x244],
                    g_io[0x245], g_io[0x246], g_io[0x248], g_io[0x249]);
    if (shot_every && (g_frame + 1) % shot_every == 0) {
        char path[512];
        snprintf(path, sizeof path, "%s/shot_%05u.png", outdir, g_frame + 1);
        write_png(path);
    }
    if (getenv("MKDS_LAYERS") && shot_every && (g_frame + 1) % shot_every == 0) {
        /* each BG layer alone (256x192 u16, bit 15 = drawn): layer_<engine>_<bg>_<frame>.raw */
        extern void gpu2d_layer_soft(int sub, int n, u16 *dst);
        static u16 px[192 * 256];
        for (int e = 0; e < 2; e++)
            for (int n = 0; n < 4; n++) {
                char path[512];
                snprintf(path, sizeof path, "%s/layer_%s_%d_%05u.raw", outdir, e ? "sub" : "main", n, g_frame + 1);
                gpu2d_layer_soft(e, n, px);
                FILE *f = fopen(path, "wb");
                if (f) {
                    fwrite(px, 2, 192 * 256, f);
                    fclose(f);
                }
            }
        char path[512];
        snprintf(path, sizeof path, "%s/vram_%05u.bin", outdir, g_frame + 1); /* VRAM (A first), palettes, I/O, OAM */
        FILE *f = fopen(path, "wb");
        if (f) {
            fwrite(g_vram, 1, VRAM_TOTAL, f);
            fwrite(g_pal, 1, sizeof g_pal, f);
            fwrite(g_io, 1, sizeof g_io, f);
            fwrite(g_oam, 1, sizeof g_oam, f);
            fclose(f);
        }
    }
    if (dump_every && (g_frame + 1) % dump_every == 0) {
        char path[512];
        snprintf(path, sizeof path, "%s/ram_%05u.bin", outdir, g_frame + 1);
        FILE *f = fopen(path, "wb");
        if (f) {
            fwrite(g_main, 1, sizeof g_main, f);
            fwrite(g_dtcm, 1, sizeof g_dtcm, f);
            fclose(f);
        }
    }
    /* main RAM without the SDK's GX DMA record at 021802E8 (8 words): the native model path (g3d.c)
     * sends display lists without that DMA, and nothing in the game reads the record back */
    u32 m = (u32)crc32(0, g_main, 0x1802E8);
    m = (u32)crc32(m, g_main + 0x180308, sizeof g_main - 0x180308);
    u32 d = (u32)crc32(0, g_dtcm, sizeof g_dtcm);
    u32 i = (u32)crc32(0, g_itcm, sizeof g_itcm);
    fprintf(frames_out, "%u\t%08x\t%08x\t%08x\n", g_frame, m, d, i);
    if (game_out) {
        /* MKDS_GAMEHASH: the race itself, apart from any UI: the eight karts (*0x0217ACF8, 0x5A8 bytes
         * each) and the race results (*0x021755FC: times, places) */
        u32 ka = *(u32 *)&g_main[0x17ACF8], ra = *(u32 *)&g_main[0x1755FC];
        u32 kh = 0, rh = 0;
        if ((ka >> 22) == 8 && (ka & 0x3FFFFF) + 8 * 0x5A8 <= sizeof g_main) kh = (u32)crc32(0, g_main + (ka & 0x3FFFFF), 8 * 0x5A8);
        if ((ra >> 22) == 8 && (ra & 0x3FFFFF) + 0x4B0 <= sizeof g_main) rh = (u32)crc32(0, g_main + (ra & 0x3FFFFF), 0x4B0);
        fprintf(game_out, "%u\t%08x\t%08x\n", g_frame, kh, rh);
    }
    if (g_frame + 1 >= max_frames) longjmp(done, 1);
}

#if defined(RT_ICOUNT) && defined(RT_PROFILE)
/* guest instructions per function between frames MKDS_ICOUNT=from:to (make hosticount): the top 80
 * on stderr, and every function's own and inclusive count per frame in outdir/icount.tsv */
u32 g_icnt[1 << 20], g_incl[1 << 20];
u64 g_ic_total;
/* the call tree: instructions per (caller, callee) edge, with everything below it */
#define EN (1 << 16)
static u32 edge_p[EN], edge_c[EN], edge_n[EN], edge_k[EN];
int g_ic_on;
#define ic_on g_ic_on
u32 g_iexec[1 << 20];
/* (function, guest instruction) pairs run in the window: the code each function really executes */
#define CN (1 << 21)
static u32 cov_f[CN], cov_a[CN];
void ic_cover(u32 fn, u32 a) {
    if (!ic_on) return;
    u32 h = ((fn * 2654435761u) ^ (a * 40503u)) & (CN - 1);
    while (cov_a[h] && !(cov_f[h] == fn && cov_a[h] == a)) h = (h + 1) & (CN - 1);
    cov_f[h] = fn, cov_a[h] = a;
}
void ic_edge(u32 parent, u32 fn, u32 n) {
    if (!ic_on) return;
    u32 h = ((parent * 2654435761u) ^ (fn * 40503u)) & (EN - 1);
    while (edge_k[h] && !(edge_p[h] == parent && edge_c[h] == fn)) h = (h + 1) & (EN - 1);
    edge_p[h] = parent, edge_c[h] = fn, edge_n[h] += n, edge_k[h]++;
}
static u32 ic_slot_addr(u32 i) { return i >= 0xFC000u ? 0x01FF8000u + ((i & 0x3FFFu) << 1) : 0x02000000u + (i << 1); }
/* Which scenes each function runs in, for the recompiler's trusted memory sites (tools/recomp/race_only.sh):
 * a bit per scene (the game's scene id at 021653BA; 62 for ids past 61), and bit 63 for a frame whose
 * scene changed (the loads and teardowns on the way in or out), which also gets both scenes' bits.
 * outdir/scenemap.tsv at exit. */
u64 g_scm[1 << 20], g_scbit = 1ull << 62;
u32 g_sclast[1 << 20];
static u32 sc_seen[63];
static int sc_prev = -1;
static int sc_bit(int sc) { return sc >= 0 && sc < 62 ? sc : 62; }
static void scene_frame(void) {
    int sc = (s16)rd16(0x021653BAu);
    sc_seen[sc_bit(sc)]++;
    if (sc_prev >= 0 && sc != sc_prev) /* changed during this frame: its functions also ran in the new scene's frame */
        for (u32 i = 0; i < (1u << 20); i++)
            if (g_sclast[i] == g_frame) g_scm[i] |= 1ull << sc_bit(sc) | 1ull << 63;
    sc_prev = sc;
    g_scbit = 1ull << sc_bit(sc);
}
void scene_write(const char *dir) {
    char path[1024];
    snprintf(path, sizeof path, "%s/scenemap.tsv", dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (u32 i = 0; i < (1u << 20); i++)
        if (g_scm[i]) fprintf(f, "%08X\t%016llX\n", ic_slot_addr(i), (unsigned long long)g_scm[i]);
    fclose(f);
    fprintf(stderr, "scenes (frames):");
    for (int i = 0; i < 63; i++)
        if (sc_seen[i]) fprintf(stderr, " %d: %u", i, sc_seen[i]);
    fprintf(stderr, "\n");
}
u32 *g_itrace, g_itrace_n, g_itrace_cap;
/* runtime function entries in the trace (make hosticount instruments runtime/src after inlining): the pair
 * (0xFFFFFFFE, index) with the function's name at that index in itrace_fns.txt, so the cache model can
 * place the runtime code the game calls (natives, the GX emulation, thread switches) at its PSP address */
#include <dlfcn.h>
#define ITF_N 4096
static const void *itf_ptr[ITF_N];
static u32 itf_n;
__attribute__((no_instrument_function)) void __cyg_profile_func_enter(void *fn, void *site) {
    (void)site;
    if (!g_itrace_cap || g_itrace_n + 1 >= g_itrace_cap) return;
    u32 h = (u32)(((uintptr_t)fn >> 2) * 2654435761u) & (ITF_N - 1);
    while (itf_ptr[h] && itf_ptr[h] != fn) h = (h + 1) & (ITF_N - 1);
    if (!itf_ptr[h]) {
        if (itf_n + 1 >= ITF_N) return;
        itf_ptr[h] = fn, itf_n++;
    }
    g_itrace[g_itrace_n++] = 0xFFFFFFFEu, g_itrace[g_itrace_n++] = h;
}
__attribute__((no_instrument_function)) void __cyg_profile_func_exit(void *fn, void *site) { (void)fn, (void)site; }
static void itrace_fns_write(const char *dir) {
    char path[1024];
    snprintf(path, sizeof path, "%s/itrace_fns.txt", dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (u32 h = 0; h < ITF_N; h++)
        if (itf_ptr[h]) {
            Dl_info info;
            const char *name = dladdr(itf_ptr[h], &info) && info.dli_sname ? info.dli_sname : "?";
            fprintf(f, "%u\t%s\n", h, name);
        }
    fclose(f);
}
static void itrace_frame(void) {
    static u32 lo = ~0u, hi;
    if (lo == ~0u) { lo = hi = 0; if (getenv("MKDS_ITRACE")) sscanf(getenv("MKDS_ITRACE"), "%u:%u", &lo, &hi); }
    if (!hi) return;
    if (g_frame + 1 == lo) { g_itrace = malloc(512u << 20); g_itrace_n = 0; g_itrace_cap = g_itrace ? (512u << 20) / 4 : 0; }
    if (g_itrace_cap && g_frame + 1 > lo && g_itrace_n + 1 < g_itrace_cap) g_itrace[g_itrace_n++] = 0xFFFFFFFFu, g_itrace[g_itrace_n++] = 0xFFFFFFFFu; /* frame mark */
    if (g_frame + 1 == hi && g_itrace) {
        char path[1024];
        snprintf(path, sizeof path, "%s/itrace.bin", outdir);
        FILE *f = fopen(path, "wb");
        if (f) fwrite(g_itrace, 4, g_itrace_n, f), fclose(f);
        fprintf(stderr, "itrace: %u entries (%s), %u runtime functions seen\n", g_itrace_n / 2, path, itf_n);
        itrace_fns_write(outdir);
        g_itrace_cap = 0;
    }
}
static void icount_frame(void) {
    itrace_frame();
    scene_frame();
    /* MKDS_IFRAMES=N: every frame that ran more than N guest instructions (the loads) */
    static long ifr = -1;
    static u64 ifr_prev;
    if (ifr < 0) ifr = getenv("MKDS_IFRAMES") ? atol(getenv("MKDS_IFRAMES")) : 0;
    if (ifr) {
        u64 d = g_ic_total - ifr_prev;
        ifr_prev = g_ic_total;
        if (d > (u64)ifr) fprintf(stderr, "iframe %u: %llu guest instructions\n", g_frame, (unsigned long long)d);
    }
    static u32 lo = ~0u, hi;
    if (lo == ~0u) {
        lo = hi = 0;
        if (getenv("MKDS_ICOUNT")) sscanf(getenv("MKDS_ICOUNT"), "%u:%u", &lo, &hi);
    }
    if (!hi) return;
    static u64 total0;
    if (g_frame + 1 == lo) memset(g_icnt, 0, sizeof g_icnt), memset(g_incl, 0, sizeof g_incl), total0 = g_ic_total, ic_on = 1;
    if (g_frame + 1 != hi) return;
    ic_on = 0;
    static u32 idx[1 << 20];
    u32 n = 0;
    u64 total = g_ic_total - total0;
    for (u32 i = 0; i < (1u << 20); i++)
        if (g_icnt[i] || g_incl[i]) idx[n++] = i;
    double frames = hi - lo;
    char path[1024];
    snprintf(path, sizeof path, "%s/icount.tsv", outdir);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "addr\town\tinclusive\n");
        for (u32 i = 0; i < n; i++)
            fprintf(f, "%08X\t%.5f\t%.0f\n", ic_slot_addr(idx[i]), g_icnt[idx[i]] / frames, g_incl[idx[i]] / frames);
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/icexec.tsv", outdir);
    f = fopen(path, "w");
    if (f) {
        for (u32 i = 0; i < (1u << 20); i++)
            if (g_iexec[i]) fprintf(f, "%08X\t%.2f\n", ic_slot_addr(i), g_iexec[i] / frames);
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/icover.tsv", outdir);
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "function\tinstruction\n");
        for (u32 i = 0; i < CN; i++)
            if (cov_a[i]) fprintf(f, "%08X\t%08X\n", cov_f[i], cov_a[i]);
        fclose(f);
    }
    snprintf(path, sizeof path, "%s/icount_edges.tsv", outdir);
    f = fopen(path, "w");
    if (f) {
        fprintf(f, "caller\tcallee\tcalls\tinclusive\n");
        for (u32 i = 0; i < EN; i++)
            if (edge_k[i]) fprintf(f, "%08X\t%08X\t%.1f\t%.0f\n", edge_p[i], edge_c[i], edge_k[i] / frames, edge_n[i] / frames);
        fclose(f);
    }
    for (u32 i = 0; i < n && i < 80; i++) /* selection of the top 80 by own count */
        for (u32 j = i + 1; j < n; j++)
            if (g_icnt[idx[j]] > g_icnt[idx[i]]) { u32 t = idx[i]; idx[i] = idx[j]; idx[j] = t; }
    fprintf(stderr, "guest instructions per frame (frames %u..%u): %.0f in %u functions (%s)\n", lo, hi, total / frames, n, path);
    u64 acc = 0;
    for (u32 i = 0; i < n && i < 80; i++) {
        acc += g_icnt[idx[i]];
        fprintf(stderr, "  %08X %8.0f  %5.1f%% (cumulative %5.1f%%)\n", ic_slot_addr(idx[i]), g_icnt[idx[i]] / frames,
                100.0 * g_icnt[idx[i]] / total, 100.0 * acc / total);
    }
}
#else
static void icount_frame(void) {}
#endif

#ifdef RT_BRANCH
/* Branch profile (make hostbranch): for each conditional guest instruction, how often its condition
 * held and how often not; outdir/branches.tsv at exit (tools/recomp/branches.sh merges the runs). */
#define BRN (1 << 20)
static u32 br_key[BRN], br_cnt[BRN][2];
u32 br_note(u32 a, u32 c) {
    u32 h = (a * 2654435761u) >> 12;
    while (br_key[h & (BRN - 1)] && br_key[h & (BRN - 1)] != a) h++;
    h &= BRN - 1;
    br_key[h] = a;
    br_cnt[h][c]++;
    return c;
}
static void branches_write(const char *dir) {
    char path[1024];
    snprintf(path, sizeof path, "%s/branches.tsv", dir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    for (u32 i = 0; i < BRN; i++)
        if (br_key[i]) fprintf(f, "%08X\t%u\t%u\n", br_key[i], br_cnt[i][1], br_cnt[i][0]);
    fclose(f);
}
#endif

#ifdef RT_SITES
/* Census of generic memory access sites (make hostsites): for each guest instruction, which memory it
 * reached (1 main RAM, 2 DTCM, 4 the 0x027FFxxx system area, 8 anything else, 16 main RAM's last
 * 16 KB page (0x023FC000) directly, 32 ITCM) and how often;
 * written to outdir/sites.tsv at exit, merged with what is there (several runs, one file). */
#define SITES (1u << 20)
static u32 site_key[SITES], site_cnt[SITES];
static u8 site_mask[SITES];
static u32 site_frame[SITES], sites_this_frame;
void site_note(u32 site, u32 a, u32 size) {
    u32 h = (site * 2654435761u) >> 12;
    while (site_key[h] && site_key[h] != site) h = (h + 1) & (SITES - 1);
    site_key[h] = site;
    site_cnt[h]++;
    site_mask[h] |= (a - 0x023FC000u) < 0x4000u ? 16 : (a >> 22) == 8 ? 1 : (a - 0x027E0000u) < 0x4000u ? 2
                  : (a - 0x027FF000u) < 0x1000u ? 4 : (a - 0x01FF8000u) < 0x8000u ? 32 : 8;
    if (a & (size - 1)) site_mask[h] |= 64; /* unaligned for its size */
    if (site_frame[h] != g_frame + 1) site_frame[h] = g_frame + 1, sites_this_frame++;
}
static void sites_write(const char *outdir) {
    char path[512];
    snprintf(path, sizeof path, "%s/sites.tsv", outdir);
    FILE *f = fopen(path, "w");
    if (!f) return;
    u32 n = 0, by[64] = {0};
    for (u32 i = 0; i < SITES; i++)
        if (site_key[i]) {
            fprintf(f, "%08X\t%u\t%u\n", site_key[i], site_mask[i], site_cnt[i]);
            n++;
            by[site_mask[i] & 63]++;
        }
    fclose(f);
    u32 last = 0, itcm = 0;
    for (int k = 0; k < 64; k++) last += k & 16 ? by[k] : 0, itcm += k & 32 ? by[k] : 0;
    fprintf(stderr, "sites: %u generic access sites reached; main RAM only %u, DTCM only %u, both %u, with others %u "
            "(main RAM's last page directly %u, ITCM %u)\n", n, by[1], by[2], by[3], n - by[1] - by[2] - by[3], last, itcm);
}
#endif

int main(int argc, char **argv) {
    const char *inputs = 0;
    if (argc < 2) {
        fprintf(stderr, "usage: %s rom.nds [-n frames] [-i inputs.txt] [-o outdir]\n", argv[0]);
        return 1;
    }
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-n") && i + 1 < argc) max_frames = (u32)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-i") && i + 1 < argc) inputs = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) outdir = argv[++i];
        else if (!strcmp(argv[i], "-d") && i + 1 < argc) dump_every = (u32)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) shot_every = (u32)atoi(argv[++i]);
    }
    rom = fopen(argv[1], "rb");
    if (!rom) {
        perror(argv[1]);
        return 1;
    }
    if (inputs) {
        FILE *f = fopen(inputs, "r");
        if (!f) {
            perror(inputs);
            return 1;
        }
        input_frames = malloc(sizeof(u32) * 4096);
        input_keys = malloc(sizeof(u32) * 4096);
        while (input_n < 4096 && fscanf(f, "%u %x", &input_frames[input_n], &input_keys[input_n]) == 2) input_n++;
        fclose(f);
    }
    char path[512];
    snprintf(path, sizeof path, "mkdir -p '%s'", outdir);
    if (system(path) != 0) return 1;
    if (getenv("MKDS_GAMEHASH")) {
        char gp[1024];
        snprintf(gp, sizeof gp, "%s/game.tsv", outdir);
        game_out = fopen(gp, "w");
    }
    {
        extern int g_no_sub_ui;
        g_no_sub_ui = getenv("MKDS_NO_SUB_UI") != 0;
        extern int g_cpu_player;
        extern int g_no_sound_frame;
        g_no_sound_frame = getenv("MKDS_NO_SOUND_FRAME") != 0;
        g_cpu_player = getenv("MKDS_CPU_PLAYER") != 0; /* the game's CPU driver on the player's kart */
        extern int g_net_bot;
        g_net_bot = getenv("MKDS_NET_BOT") != 0; /* multiplayer opponent: A through menus, accelerates in races */
        if (getenv("MKDS_GX_DEFER")) g_gx_defer = atoi(getenv("MKDS_GX_DEFER")); /* 0: GX commands run at once */
    }
    snprintf(path, sizeof path, "%s/frames.tsv", outdir);
    frames_out = fopen(path, "w");
    if (getenv("MKDS_COURSE")) g_course = (u32)atoi(getenv("MKDS_COURSE"));
    g_wide = getenv("MKDS_WIDE") != 0;
    g_g3d = 1; /* models walked natively, as on the PSP; MKDS_G3D=0 the game's own walk, =check both */
    if (getenv("MKDS_G3D")) g_g3d = strcmp(getenv("MKDS_G3D"), "check") == 0 ? 2 : atoi(getenv("MKDS_G3D"));
    if (getenv("MKDS_HWTL")) {
        extern int g_gx_hw_transform;
        g_gx_hw_transform = 1; /* the PSP's display list path, drawn by the software rasterizer */
        extern int g_gx_no_dyn;
        g_gx_no_dyn = getenv("MKDS_NODYN") != 0;
        extern int g_gx_hw_light;
        g_gx_hw_light = getenv("MKDS_HWLIGHT") != 0; /* the PSP's choice of GE-lit lists (drawn CPU-lit here) */
        extern int g_gx_ge_clip;
        g_gx_ge_clip = getenv("MKDS_GECLIP") != 0; /* (counts only: the host draws clipped batches unclipped) */
    }
    signal(SIGALRM, on_alarm);
    alarm(5);
    if (setjmp(done) == 0) boot_run();
    fclose(frames_out);
    if (game_out) fclose(game_out);
    g3d_report();
    { void native_report(void); native_report(); }
    {
        extern u32 g_gx_flushes;
        if (g_gx_defer) fprintf(stderr, "gx: deferred work run in %.1f bursts per frame\n", g_frame ? (double)g_gx_flushes / g_frame : 0.0);
    }
#ifdef RT_TRACE
    {
        extern u32 g_site_miss;
        fprintf(stderr, "window access sites that reached other memory: %u\n", g_site_miss);
    }
#endif
#ifdef RT_SITES
    sites_write(outdir);
#endif
#if defined(RT_ICOUNT) && defined(RT_PROFILE)
    { void scene_write(const char *dir); scene_write(outdir); }
#endif
#ifdef RT_BRANCH
    branches_write(outdir);
#endif
#ifdef RT_MEMSIM
    {
        extern u32 g_ms_mirror;
        fprintf(stderr, "accesses to main RAM mirrors or past DTCM: %u\n", g_ms_mirror);
    }
#endif
    if (getenv("MKDS_HWTL")) {
        extern u32 g_gx_tri_why[4], g_gx_box_why[5], g_gx_dl_stat[4];
        fprintf(stderr, "CPU-path triangles: near %u far %u guard %u GE-safe %u; boxes to the CPU: w<=0 %u far %u near %u guard x %u y %u\n",
                g_gx_tri_why[0], g_gx_tri_why[1], g_gx_tri_why[2], g_gx_tri_why[3], g_gx_box_why[0], g_gx_box_why[1],
                g_gx_box_why[2], g_gx_box_why[3], g_gx_box_why[4]);
    }
    fprintf(stderr, "ran %u frames\n", g_frame);
    { /* MKDS_SAVE_OUT=path: the save chip as the game left it (test saves for the emulator) */
        extern u8 g_save[256 << 10];
        const char *o = getenv("MKDS_SAVE_OUT");
        FILE *f = o ? fopen(o, "wb") : 0;
        if (f) fwrite(g_save, 1, sizeof g_save, f), fclose(f);
    }
    return 0;
}

/* --- coroutines on pthreads: one runs, the others wait on their condition variable ----------- */
#include <pthread.h>

struct PlatCo {
    pthread_t th;
    pthread_cond_t cv;
    int run;
    void (*fn)(void *);
    void *arg;
};

static pthread_mutex_t co_mu = PTHREAD_MUTEX_INITIALIZER;
static PlatCo main_co = {.cv = PTHREAD_COND_INITIALIZER, .run = 1};

PlatCo *plat_co_self(void) { return &main_co; }

static void *co_entry(void *p) {
    PlatCo *co = p;
    pthread_mutex_lock(&co_mu);
    while (!co->run) pthread_cond_wait(&co->cv, &co_mu);
    pthread_mutex_unlock(&co_mu);
    co->fn(co->arg);
    return 0;
}

PlatCo *plat_co_create(void (*fn)(void *), void *arg) {
    PlatCo *co = calloc(1, sizeof *co);
    pthread_cond_init(&co->cv, 0);
    co->fn = fn;
    co->arg = arg;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8 << 20);
    pthread_create(&co->th, &at, co_entry, co);
    return co;
}

/* the thread stays parked on its condition variable (a few per run at most) */
void plat_co_destroy(PlatCo *co) { (void)co; }

void plat_co_switch(PlatCo *from, PlatCo *to) {
    pthread_mutex_lock(&co_mu);
    from->run = 0;
    to->run = 1;
    pthread_cond_signal(&to->cv);
    while (!from->run) pthread_cond_wait(&from->cv, &co_mu);
    pthread_mutex_unlock(&co_mu);
}
