/* Calibration loop logged at boot: the same C on the host and the PSP, to compare raw speed. */
#include "rt.h"

static u32 bench_mem[4096];

u32 bench_run(void) {
    u32 h = 1;
    for (u32 i = 0; i < 2000000; i++) {
        u32 a = bench_mem[i & 4095];
        h = (h ^ a) * 16777619u + i;
        bench_mem[(h >> 7) & 4095] = h;
    }
    return h;
}

/* Memory and code-fetch costs (the PSP's 16 KB caches; PPSSPP models neither): reads over the 4 MB
 * of guest RAM in line order, one word per 64-byte line, and in random order; and straight-line
 * code bigger than the instruction cache against the same work in a small loop. */
#define S1 x = x * 3u + (x >> 5);
#define S4 S1 S1 S1 S1
#define S16 S4 S4 S4 S4
#define S64 S16 S16 S16 S16
#define S256 S64 S64 S64 S64
static u32 __attribute__((noinline)) code_big(u32 x) { /* 4096 steps, ~48 KB of code */
    S256 S256 S256 S256 S256 S256 S256 S256 S256 S256 S256 S256 S256 S256 S256 S256
    return x;
}
static u32 __attribute__((noinline)) code_small(u32 x) { /* the same 4096 steps in a loop */
    for (int i = 0; i < 256; i++) { S16 }
    return x;
}

static void bench_memory(void) {
    const u32 *m = (const u32 *)g_main;
    u32 n = sizeof g_main / 4, h = 0;
    u64 t0 = plat_time_us();
    for (int rep = 0; rep < 4; rep++)
        for (u32 i = 0; i < n; i += 16) h += m[i];
    u64 t1 = plat_time_us();
    u32 r = 12345;
    for (u32 i = 0; i < 4 * (n / 16); i++) {
        r = r * 1103515245u + 12345u;
        h += m[(r >> 8) & (n - 1)];
    }
    u64 t2 = plat_time_us();
    u32 x = 1;
    for (int i = 0; i < 200; i++) x = code_big(x);
    u64 t3 = plat_time_us();
    for (int i = 0; i < 200; i++) x = code_small(x);
    u64 t4 = plat_time_us();
    u32 lines = 4 * (n / 16);
    plat_log("bench: RAM line reads %.0f ns each in order, %.0f ns at random; straight code %.2f ms vs looped %.2f ms "
             "(%.0f ns per extra 64-byte line) (%08X)\n",
             (t1 - t0) * 1000.0 / lines, (t2 - t1) * 1000.0 / lines, (t3 - t2) / 1000.0, (t4 - t3) / 1000.0,
             ((double)(t3 - t2) - (double)(t4 - t3)) * 1000.0 / (200.0 * 48 * 1024 / 64), h ^ x);
}

void bench_log(void) {
    bench_memory();
    u64 t0 = plat_time_us();
    u32 h = bench_run();
    u64 t1 = plat_time_us();
    /* 64-bit multiply-accumulate like the GX front end */
    s64 acc = 0;
    for (s32 i = 0; i < 1000000; i++) acc += ((s64)i * (s64)(i ^ 0x5555)) >> 12;
    u64 t2 = plat_time_us();
    float f = 0;
    for (s32 i = 0; i < 200000; i++) f += (float)((s64)i * 4096);
    u64 t3 = plat_time_us();
    plat_log("bench: int loop %.2f ms, s64 mac %.2f ms, s64->float %.2f ms (%08X %08X %d)\n", (t1 - t0) / 1000.0,
             (t2 - t1) / 1000.0, (t3 - t2) / 1000.0, h, (u32)acc, (int)f);
}
