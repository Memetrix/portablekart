/* PSP sound output: one audio channel from boot to exit, fed by this thread. Until native sound is
 * switched on (psp_audio_enable: the switch file mkds_sound, or a game folder named ...SND) it outputs
 * silence: on the Go an IO wait with all our threads asleep and no audio going out waits for a 30 s
 * timeout, so the channel must never stop (boot, loads, sleep and resume). With sound on, the game
 * thread runs the ARM9's commands as they come (snd.c); this thread runs the sequencer and the mixer on
 * the sound's own clock. Silent, it waits below the game thread (0x30 against 0x20). With sound on it
 * runs above it (0x1C): it needs about 1 ms of each 16.7 ms frame, and below the game it only got the
 * CPU when the game waited, so on heavy frames and loads a block came late and the output ran dry (the
 * crackle; up to 9 of 312 blocks lost in 10 s on the Go, rc9). Its work per block is bounded (16
 * voices; samples decoded a slice a tick, snd.c), so the game loses at most that. */
#include <pspkernel.h>
#include <pspaudio.h>
#include <stdio.h>
#include <string.h>
#include "rt.h"
#include "snd.h"
#include <pspsdk.h>

#define BUF 1024 /* samples per output block: 32 ms at 32 kHz */
extern int snd_threaded;
static s16 out[2][BUF * 2] __attribute__((aligned(64)));
static int rate, ch = -1, boot_ok = -1; /* boot_ok: -1 not tried, 0 failed, 1 running */
static volatile int sound_on;
static volatile u32 mix_us, mix_blocks;
static SceUID thread = -1;
#define PRIO_SILENT 0x30
#define PRIO_SOUND 0x1C

/* the CPU time this thread has really used (not wall time, which counts preemption too) */
static u32 run_us(void) {
    SceKernelThreadRunStatus st;
    memset(&st, 0, sizeof st);
    st.size = sizeof st;
    if (sceKernelReferThreadRunStatus(sceKernelGetThreadId(), &st) < 0) return 0;
    return st.runClocks.low;
}

static int audio_thread(SceSize args, void *argp) {
    (void)args, (void)argp;
    pspSdkDisableFPUExceptions(); /* (each thread has its own: a thread starts with them on, and one stops the whole console) */
    int k = 0;
    u32 run0 = run_us();
    u32 t_report = sceKernelGetSystemTimeLow(), acc = 0, blocks = 0;
    /* a block is late when the next one goes out more than a block's time after the output call
     * returned: the one queued then has played out, and the channel sounds nothing until it comes */
    u32 t_ret = 0, late = 0, late_us = 0, worst_us = 0;
    u32 blk_sum[4] = {0}, blk_max[4] = {0}; /* sequencer, decoding, mixing, the whole snd_mix */
    /* after each load (new wave data: a course, a menu), the worst gap over the next 3 s on its own line,
     * so a single bad block shows even in a quiet 10 s window */
    extern volatile u32 snd_loads, snd_load_frame;
    u32 ld_seen = snd_loads, ld_open = 0, ld_frame = 0, ld_t = 0, ld_worst = 0, ld_late = 0;
    for (;;) {
        if (!sound_on) { /* silence, the channel kept going */
            memset(out[k], 0, sizeof out[k]);
            /* zeros at full volume: the setup confirmed on the Go (rc2 2703405) */
            int r = rate == 32000 ? sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, out[k]) : sceAudioOutputBlocking(ch, PSP_AUDIO_VOLUME_MAX, out[k]);
            if (r < 0) sceKernelDelayThread(10000); /* around sleep and resume the output may refuse for a moment */
            k ^= 1;
            t_report = t_ret = sceKernelGetSystemTimeLow(), acc = blocks = late = late_us = worst_us = 0, run0 = run_us();
            continue;
        }
        u32 t0 = sceKernelGetSystemTimeLow();
        snd_mix(out[k], BUF);
        u32 t1 = sceKernelGetSystemTimeLow();
        acc += t1 - t0, blocks++;
        { /* per block: the sequencer (with the decoding of new samples in it), the decoding alone, the mixing */
            extern u32 snd_blk_tick, snd_blk_fill, snd_blk_mix;
            u32 b[4] = {snd_blk_tick, snd_blk_fill, snd_blk_mix, t1 - t0};
            for (int i = 0; i < 4; i++) {
                blk_sum[i] += b[i];
                if (b[i] > blk_max[i]) blk_max[i] = b[i];
            }
        }
        if (t1 - t_report >= 10000000u) { /* every 10 s: what mixing costs */
            float secs = (t1 - t_report) / 1000000.0f;
            plat_log("snd: mixing %u us per %d-sample block (%.1f%% of the CPU, %.2f ms of each 16.7 ms frame), %u blocks\n",
                     acc / (blocks ? blocks : 1), BUF, acc / 10000.0f / secs, acc / 1000.0f / secs / 60.0f, blocks);
            u32 run1 = run_us();
            plat_log("snd: the sound thread ran %u us of CPU in %.1f s (%.1f%%, %.2f ms of each 16.7 ms frame), the output call included\n",
                     run1 - run0, secs, (run1 - run0) / 10000.0f / secs, (run1 - run0) / 1000.0f / secs / 60.0f);
            run0 = run1;
            extern u32 snd_us_cmd, snd_us_tick, snd_us_mix;
            plat_log("snd: commands (game thread) %u us, sequencer and envelopes %u us, mixing %u us\n", snd_us_cmd, snd_us_tick, snd_us_mix);
            snd_us_cmd = snd_us_tick = snd_us_mix = 0;
            extern u32 snd_n_starts, snd_n_music_starts, snd_n_music_cut, snd_n_no_voice;
            extern int snd_voices_on(void), snd_music_on(void);
            plat_log("snd: %u sequences started (%u music), %u music cut by a new sequence, %u notes found no voice; now %d voices, %d music players\n",
                     snd_n_starts, snd_n_music_starts, snd_n_music_cut, snd_n_no_voice, snd_voices_on(), snd_music_on());
            snd_n_starts = snd_n_music_starts = snd_n_music_cut = snd_n_no_voice = 0;
            plat_log("snd: %u blocks late (the output ran dry %.1f ms in all), at most %.1f ms from one output to the next block (a block is %.1f ms)\n",
                     late, late_us / 1000.0f, worst_us / 1000.0f, BUF * 1000.0f / rate);
            late = late_us = worst_us = 0;
            {
                u32 nb = blocks ? blocks : 1;
                plat_log("snd: per %.1f ms block, average/worst us: sequencer %u/%u (decoding new samples %u/%u), mixing %u/%u, all %u/%u (on average %.2f ms of each 16.7 ms frame, the worst block %.2f ms at once)\n",
                         BUF * 1000.0f / rate, blk_sum[0] / nb, blk_max[0], blk_sum[1] / nb, blk_max[1], blk_sum[2] / nb, blk_max[2],
                         blk_sum[3] / nb, blk_max[3], blk_sum[3] / nb * (16.7f / (BUF * 1000.0f / rate)) / 1000.0f, blk_max[3] / 1000.0f);
                for (int i = 0; i < 4; i++) blk_sum[i] = blk_max[i] = 0;
            }
            mix_us = acc, mix_blocks = blocks;
            acc = blocks = 0, t_report = t1;
        }
        u32 gap = sceKernelGetSystemTimeLow() - t_ret, block_us = (u32)(BUF * 1000000ull / rate);
        if (gap > 1000000u) { /* over a second: the console slept (all threads stop), not a late block */
            plat_log("snd: the output stopped for %.1f s (sleep), carried on where it was\n", gap / 1000000.0f);
            gap = 0;
        }
        if (gap > worst_us) worst_us = gap;
        if (gap > block_us) late++, late_us += gap - block_us;
        if (snd_loads != ld_seen) { /* a load: (re)start its window */
            ld_seen = snd_loads, ld_t = sceKernelGetSystemTimeLow();
            if (!ld_open) ld_open = 1, ld_frame = snd_load_frame, ld_worst = ld_late = 0;
        }
        if (ld_open) {
            if (gap > ld_worst) ld_worst = gap;
            if (gap > block_us) ld_late++;
            if (sceKernelGetSystemTimeLow() - ld_t > 3000000u) {
                plat_log("snd: after the load at frame %u: at most %.1f ms from one output to the next block (a block is %.1f ms), %u blocks late\n",
                         ld_frame, ld_worst / 1000.0f, block_us / 1000.0f, ld_late);
                ld_open = 0;
            }
        }
        /* around sleep and resume the output may refuse for a moment: the same block again (dropping it
         * would cut the waveform, a click, and skip 32 ms of every voice), for half a second at most */
        for (int tries = 0; tries < 50; tries++) {
            int r = rate == 32000 ? sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, out[k]) : sceAudioOutputBlocking(ch, PSP_AUDIO_VOLUME_MAX, out[k]);
            if (r >= 0) break;
            sceKernelDelayThread(10000);
        }
        t_ret = sceKernelGetSystemTimeLow();
        k ^= 1;
    }
    return 0;
}

/* at the top of main: the channel and its thread, silent until psp_audio_enable */
int psp_audio_boot(void) {
    if (boot_ok >= 0) return boot_ok;
    boot_ok = 0;
    rate = 32000;
    if (sceAudioSRCChReserve(BUF, 32000, 2) < 0) {
        ch = sceAudioChReserve(PSP_AUDIO_NEXT_CHANNEL, BUF, PSP_AUDIO_FORMAT_STEREO);
        if (ch < 0) {
            plat_log("audio: no audio channel (%08X)\n", (u32)ch);
            return 0;
        }
        rate = 44100;
    }
    snd_set_rate(rate);
    SceUID th = sceKernelCreateThread("sound", audio_thread, PRIO_SILENT, 0x8000, PSP_THREAD_ATTR_USER, 0);
    thread = th;
    if (th < 0 || sceKernelStartThread(th, 0, 0) < 0) {
        plat_log("audio: no audio thread (%08X)\n", (u32)th);
        return 0;
    }
    plat_log("audio: channel open from boot, %d Hz, silent\n", rate);
    return boot_ok = 1;
}

/* native sound on: the thread mixes the game's sound instead of silence */
int psp_audio_enable(void) {
    if (!psp_audio_boot()) return 0;
    snd_lock_init();
    snd_threaded = 1;
    __sync_synchronize();
    sound_on = 1;
    sceKernelChangeThreadPriority(thread, PRIO_SOUND);
    plat_log("snd: native sound on, %d Hz\n", rate);
    return 1;
}

/* the stress test's switch file (mkds_snd_stress, "ms/N"): see snd.c */
void psp_snd_stress_file(const char *path) {
    char spec[32];
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return;
    int n = sceIoRead(fd, spec, sizeof spec - 1);
    sceIoClose(fd);
    if (n <= 0) return;
    spec[n] = 0;
    snd_stress(spec);
}

#ifdef MKDS_ME
/* the ME probe (switch file mkds_me, the "PortableKart ME probe" build): me.prx starts a loop on the
 * Media Engine that counts in this word; it should move */
extern int me_probe_start(u32 counter, int mode);
void plat_log_flush(void);
static u32 me_counter[16] __attribute__((aligned(64)));
void psp_me_probe(const char *game_dir) {
    char path[300];
    snprintf(path, sizeof path, "%s/me.prx", game_dir);
    SceUID m = pspSdkLoadStartModule(path, PSP_MEMORY_PARTITION_KERNEL);
    plat_log("me: loading %s: %08X\n", path, (u32)m);
    if (m < 0) return;
    volatile u32 *c = (volatile u32 *)(0x40000000u | (u32)me_counter); /* uncached: what the ME wrote */
    for (int mode = 1; mode <= 2; mode++) { /* the registers directly, then the SDK's order (me.c) */
        *c = 0;
        sceKernelDcacheWritebackInvalidateRange(me_counter, sizeof me_counter);
        plat_log("me: mode %d starting\n", mode);
        plat_log_flush(); /* (a hang here leaves the line in the log) */
        int r = me_probe_start((u32)me_counter, mode);
        sceKernelDelayThread(200 * 1000);
        u32 a = *c;
        sceKernelDelayThread(100 * 1000);
        u32 b = *c;
        plat_log("me: mode %d: start %d, counter %u then %u 100 ms later: %s\n", mode, r, a, b, b != a ? "running" : "not running");
        plat_log_flush();
        if (b != a) break;
    }
}
#endif
