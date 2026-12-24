/* The microphone: Balloon Battle blows up balloons with it, as the DS does. While the game samples its
 * microphone (arm7.c, g_mic_on) this thread listens to the PSP's and says whether somebody blows into it
 * (g_mic_blow). The PSP-3000 and the PSP Go have one built in, the PSP-2000 takes a headset's; where there
 * is none the input refuses or gives a flat line, and SELECT does it alone.
 *
 * Breath over a microphone is loud and nearly all low rumble. The console's own small speaker, which the
 * microphone hears too, gives hardly any of that: level and share of lows tell them apart. */
#include <pspkernel.h>
#include <pspaudio.h>
#include "rt.h"

#define RATE 11025
#define N 256        /* samples a block: 23 ms */
#define GAIN 4096
#define LOUD 9000    /* a blow's peak at least, of 32767 */
#define ON_BLOCKS 3  /* 70 ms of it begin a blow, */
#define OFF_BLOCKS 6 /* 140 ms without end it */

extern volatile int g_mic_on, g_mic_blow;
static volatile int heard; /* the input moves: there is a microphone */
int psp_mic_heard(void) { return heard; }

static int mic_thread(SceSize args, void *argp) {
    (void)args, (void)argp;
    static s16 buf[N] __attribute__((aligned(64)));
    int ready = 0, fails = 0, loud = 0, quiet = 0, live = 0;
    s32 lp = 0;
    u32 last_sum = 0, top_peak = 0, top_low = 0, blows = 0, blocks = 0;
    for (;;) {
        if (!g_mic_on) {
            if (blocks) plat_log("mic: %u blocks, %s; loudest %u with %u%% lows; %u blows\n", blocks, heard ? "live" : "flat", top_peak, top_low, blows);
            g_mic_blow = 0, loud = quiet = 0, blocks = top_peak = top_low = blows = 0;
            sceKernelDelayThread(100 * 1000);
            continue;
        }
        if (!ready) {
            int r = sceAudioInputInit(0, GAIN, 0);
            if (r < 0) {
                plat_log("mic: none (%08X)\n", (u32)r);
                return sceKernelExitDeleteThread(0);
            }
            ready = 1;
        }
        int r = sceAudioInputBlocking(N, RATE, buf);
        if (r < 0) { /* (around sleep it may refuse for a moment) */
            g_mic_blow = 0;
            if (++fails == 1 || fails == 50) plat_log("mic: input refused (%08X)\n", (u32)r);
            if (fails == 50) return sceKernelExitDeleteThread(0);
            sceKernelDelayThread(100 * 1000);
            continue;
        }
        blocks++;
        /* the same block again: no microphone (a flat line; PPSSPP without a device gives one ramp for ever) */
        u32 sum = 0;
        for (int i = 0; i < N; i++) sum = (sum << 5 | sum >> 27) ^ (u16)buf[i];
        int same = sum == last_sum;
        last_sum = sum;
        s32 mean = 0, lo = 32767, hi = -32768;
        for (int i = 0; i < N; i++) {
            s32 v = buf[i];
            mean += v;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        mean /= N;
        if (same) live = 0, heard = 0;
        else if (hi - lo > 8 && live < 8 && ++live == 8) heard = 1;
        u32 peak = (u32)(hi - mean > mean - lo ? hi - mean : mean - lo), all = 1, low = 0;
        for (int i = 0; i < N; i++) { /* the lows: one pole at about 300 Hz */
            s32 v = (buf[i] - mean) >> 4;
            lp += ((v << 8) - lp) * 5 >> 5;
            s32 l = lp >> 8;
            all += (u32)(v * v) >> 8, low += (u32)(l * l) >> 8;
        }
        u32 share = low >= all ? 100 : (u32)((u64)low * 100 / all);
        if (heard && peak > top_peak) top_peak = peak, top_low = share;
        if (heard && peak >= LOUD && share >= 45) {
            quiet = 0;
            if (++loud == ON_BLOCKS && !g_mic_blow) g_mic_blow = 1, blows++;
        } else {
            if (loud < ON_BLOCKS) loud = 0;
            if (++quiet >= OFF_BLOCKS) g_mic_blow = 0, loud = 0;
        }
    }
    return 0;
}

/* test runs (switch mkds_mic_test, emulators): two seconds of blowing, three of quiet */
static int mic_test_thread(SceSize args, void *argp) {
    (void)args, (void)argp;
    heard = 1;
    for (;;) {
        g_mic_blow = 0;
        sceKernelDelayThread(3000 * 1000);
        g_mic_blow = g_mic_on;
        sceKernelDelayThread(2000 * 1000);
    }
    return 0;
}

void psp_mic_start(int test) {
    /* just under the sound's thread (0x1C): it waits for the input nearly all the time */
    SceUID th = sceKernelCreateThread("mic", test ? mic_test_thread : mic_thread, 0x1D, 0x1000, PSP_THREAD_ATTR_USER, 0);
    if (th >= 0) sceKernelStartThread(th, 0, 0);
}
