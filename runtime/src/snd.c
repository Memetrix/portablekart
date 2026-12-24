/* Native sound driver: plays the ARM9's sound command lists (see docs/design/NATIVE_AUDIO.md).
 * It stands where the DS's ARM7 sequencer and mixer stood: sequence players read the game's
 * sequences, banks and wave archives straight from guest RAM, and 16 voices mix IMA-ADPCM, PCM and
 * PSG into 32768 Hz stereo. Written from the public descriptions of the formats; the DS's exact
 * curves (envelopes, volume) are approximated.
 * Host: MKDS_WAV=file.wav writes what plays (the emulator itself stays muted). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rt.h"
#include "snd.h"
#ifdef __PSP__
#include <pspkernel.h>
/* where the sound's time goes (audio.c logs it): commands (on the game thread), the sound thread's
 * sequencer and envelopes, its mixing */
u32 snd_us_cmd, snd_us_tick, snd_us_mix;
u32 snd_blk_tick, snd_blk_fill, snd_blk_mix; /* the last snd_mix call's share of each, microseconds */
#endif

static int RATE = 32768; /* the output rate: 32768 on the host, 32000 or 44100 on the PSP */
void snd_set_rate(int r) { RATE = r; }
#define NCH 16
#define NPLAYER 16
#define NTRACK 16
/* the envelope in the DS driver's units: 1/128 of its decibel step (0.1 dB), so 1/1280 dB; from -72.3 dB
 * (-723 << 7) to 0 */
#define ENV_MIN (-92544)
/* the DS's sound tick: 2728 * 64 cycles of 33.513982 MHz (5.21 ms); a frame is 560190 cycles */
#define TICK_SAMPLES (RATE * 174592.0 / 33513982.0)
#define FRAME_SAMPLES (RATE * 560190.0 / 33513982.0)

static int snd_log;
/* what the sound did since the last report (audio.c logs them every 10 s on the PSP) */
u32 snd_n_starts, snd_n_music_starts, snd_n_music_cut, snd_n_no_voice, snd_n_steal;
/* the game's sound data is byte-packed: reads at any address (the DS's own forces alignment) */
/* only main RAM: data the ARM9 is replacing must never send a read elsewhere (I/O), least of all
 * from the PSP's audio thread */
static u32 r8(u32 a) { return a - 0x02000000u < 0x400000u ? rd8(a) : 0; }
static u32 r16(u32 a) { return r8(a) | r8(a + 1) << 8; }
static u32 r32(u32 a) { return r16(a) | r16(a + 2) << 16; }

/* --- voices ------------------------------------------------------------------------------------- */

typedef struct {
    int on, kind;          /* kind: 0 sample, 1 PSG square, 2 noise */
    int player, track, prio;
    u32 data;              /* sample data (after the 12-byte wave header) */
    const u8 *mem;         /* the same in host memory */
    const s16 *pcm;        /* kind 3: the whole sample decoded once (the wave cache) */
    int fmt, loop;         /* 0 PCM8, 1 PCM16, 2 ADPCM */
    u32 loop_start, total; /* in samples */
    float rate;            /* the sample's rate */
    int ipos;              /* the sample the channel holds (negative: the start delay, before the first) */
    u32 frac, step;        /* the channel timer's progress to the next sample (16 bits), its step in 16.16 */
    int cur;               /* the held sample (streaming voices) */
    u32 dpos;              /* decoder position (next sample to decode) */
    int ad_pred, ad_idx, ad_loop_pred, ad_loop_idx, ad_loop_saved;
    int duty, lfsr;
    /* note */
    int key, base_key, vel, length; /* length in ticks, -1 while held by a tie */
    int pan;               /* the instrument's pan */
    /* envelope (1/128 dB units, 0 = full) */
    int env, phase;        /* phase: 0 attack, 1 decay, 2 sustain, 3 release */
    int att, dec, sus, rel;
    float amp_l, amp_r;
    int age;
    int vol_now;           /* the voice's loudness before pan, for the choice of a voice to take */
    int lfo_delay;         /* sound ticks the LFO has waited (it starts after the track's mod delay) */
    int lfo;               /* this tick's LFO output: 1/64 semitone (pitch), 0.1 dB (volume) or pan steps */
    int sus_level;         /* the sustain level, worked out at the note's start */
    int last_cents, last_db, last_pan; /* the inputs of step and amp_l/amp_r last time (they change rarely) */
    float last_lin;
    int sweep, sweep_len, sweep_n; /* the pitch slides from sweep (1/64 semitone) to 0 over sweep_len sound ticks */
    u32 lfo_counter;       /* the DS's: a 7-bit phase (128 a cycle) above an 8-bit fraction */
} Voice;
static Voice v[NCH];

static const int ima_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80,
    88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544,
    598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
    3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int ima_idx[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

static int decode_next(Voice *c) {
    u32 i = c->dpos;
    int s;
    if (c->fmt == 0) s = (s8)c->mem[i] << 8;
    else if (c->fmt == 1) s = (s16)(c->mem[i * 2] | c->mem[i * 2 + 1] << 8);
    else {
        if (c->loop && i == c->loop_start && !c->ad_loop_saved)
            c->ad_loop_pred = c->ad_pred, c->ad_loop_idx = c->ad_idx, c->ad_loop_saved = 1;
        int n = (c->mem[4 + i / 2] >> ((i & 1) * 4)) & 15;
        int st = ima_step[c->ad_idx], d = st >> 3;
        if (n & 1) d += st >> 2;
        if (n & 2) d += st >> 1;
        if (n & 4) d += st;
        c->ad_pred += (n & 8) ? -d : d;
        if (c->ad_pred > 32767) c->ad_pred = 32767;
        if (c->ad_pred < -32767) c->ad_pred = -32767; /* the DS clamps to +-0x7FFF (melonDS NextSample_ADPCM) */
        c->ad_idx += ima_idx[n & 7];
        if (c->ad_idx < 0) c->ad_idx = 0;
        if (c->ad_idx > 88) c->ad_idx = 88;
        s = c->ad_pred;
    }
    c->dpos++;
    if (c->dpos >= c->total) {
        if (c->loop && c->loop_start < c->total) {
            c->dpos = c->loop_start;
            if (c->fmt == 2 && c->ad_loop_saved) c->ad_pred = c->ad_loop_pred, c->ad_idx = c->ad_loop_idx;
        } else c->on = 2; /* played out */
    }
    return s;
}

static int voice_sample(Voice *c) {
    if (c->kind == 1) /* square: duty in eighths */
        return (int)(c->ipos & 7) <= c->duty ? 0x7FFF / 2 : -0x7FFF / 2;
    if (c->kind == 2) return (c->lfsr & 1) ? 0x7FFF / 2 : -0x7FFF / 2;
    return c->cur;
}

static void voice_advance(Voice *c) {
    c->frac += c->step;
    u32 whole = c->frac >> 16;
    c->frac &= 0xFFFF;
    c->ipos += whole;
    if (c->kind == 2) {
        while (whole-- > 0) c->lfsr = (c->lfsr >> 1) ^ ((c->lfsr & 1) ? 0x6000 : 0);
    }
}

/* --- sequence players --------------------------------------------------------------------------- */

typedef struct {
    int on, wait;
    u32 pc;
    int prog, vol, expr, pan, transpose, bend, bend_range, prio, tie, note_wait, mute;
    int att, dec, sus, rel;
    int porta, porta_key, porta_time;
    int mod_depth, mod_speed, mod_type, mod_range, mod_delay; /* the LFO (vibrato, tremolo, auto-pan) */
    int sweep;                                                 /* E3: a note's starting pitch offset, 1/64 semitone */
    int cond;
    u32 stack[3];
    int loops[3], sp;
    /* from the game (track parameters) */
    int x_pan, x_vol, x_pitch;
    int voice; /* the voice a tie holds */
    int voice_age, finish_wait; /* a note of length 0 in note-wait mode: the track waits until it has played out */
} Track;

typedef struct {
    int prepared, playing;
    u32 base, bank;
    int tempo, tempo_count, tempo_ratio, vol, prio, x_vol; /* tempo_ratio: 256 = as written */
    int music; /* a sequence of its own (SSEQ: the music), not one of an archive's (SSAR: effects) */
    s16 vars[16];
    Track t[NTRACK];
} Player;
static Player pl[NPLAYER];
/* the player's settings (ui.c's MUSIC and SOUND EFFECTS sliders): percent, full without a config.
 * Only stored: the boot call can come before sound is on; the mix applies them. */
static volatile int music_pct = 100, sfx_pct = 100;
void snd_set_volume(int music_pct_, int sfx_pct_) {
    music_pct = music_pct_ < 0 ? 0 : music_pct_ > 100 ? 100 : music_pct_;
    sfx_pct = sfx_pct_ < 0 ? 0 : sfx_pct_ > 100 ? 100 : sfx_pct_;
}
static float pct_gain(int pct) { float f = pct / 100.0f; return f * f; } /* the same squared curve */
/* sequence variables live in the shared work (command 0x1D), where the game writes them too:
 * player p's local variable i at +0x20 + 36 p + 2 i, global variable i at +0x260 + 2 i */
static u32 shared;
static u32 var_addr(int pi, int vi) {
    if (!shared) return 0;
    return vi < 16 ? shared + 0x20 + (u32)pi * 36 + (u32)vi * 2 : shared + 0x260 + (u32)(vi & 15) * 2;
}
static int var_get(int pi, int vi) { u32 a = var_addr(pi, vi); return a ? (s16)rd16(a) : -1; }
static void var_set(int pi, int vi, int x) { u32 a = var_addr(pi, vi); if (a) wr16(a, (u16)x); }

static u32 read_var(u32 *pc) {
    u32 x = 0;
    for (int i = 0; i < 4; i++) {
        u32 b = r8((*pc)++);
        x = (x << 7) | (b & 0x7F);
        if (!(b & 0x80)) break;
    }
    return x;
}
static u32 rd24(u32 a) { return r8(a) | r8(a + 1) << 8 | r8(a + 2) << 16; }

static void track_reset(Track *t) {
    memset(t, 0, sizeof *t);
    t->vol = 127, t->expr = 127, t->pan = 64, t->bend_range = 2, t->prio = 64, t->note_wait = 1;
    t->att = t->dec = t->sus = t->rel = -1;
    t->porta_key = 60;
    t->mod_speed = 16, t->mod_range = 1;
    t->voice = -1;
}

static int sustain_level(int s) {
    if (s >= 127) return 0;
    if (s <= 0) return ENV_MIN;
    int l = (int)(128.0f * 400.0f * log10f(s / 127.0f)); /* the squared curve in 0.1 dB, << 7 */
    return l < ENV_MIN ? ENV_MIN : l;
}
static int attack_coef(int a) {
    static const int hi[19] = {0, 1, 5, 14, 26, 38, 51, 63, 73, 84, 92, 100, 109, 116, 123, 127, 132, 137, 143};
    return a < 109 ? 255 - a : hi[126 - a < 0 ? 0 : (a - 109 > 18 ? 18 : 18 - (a - 109)) ];
}
static int fall_rate(int x) {
    if (x >= 127) return 0xFFFF;
    if (x == 126) return 0x3C00;
    if (x < 50) return x * 2 + 1;
    return 0x1E00 / (126 - x);
}

/* A voice for a new note, as the DS's driver hands out channels (checked against Cog's SSEQPlayer,
 * Player.cpp 96-127 ChannelAlloc, Channel.cpp 172-187): in the DS's channel order, the one of lowest
 * priority, a free one counting 0 and a releasing one 1, and among equals the quietest; none when even
 * that one outranks the new note. */
static u32 locked; /* channels the game locked for its own use (command 0x1A): no note takes them */
static int master_vol = 127; /* command 0x17: the DS scales its whole output by it / 128 */
static int capture_on;       /* the game's capture output effect is set up (command 0x0C) */
static int surround_decay;   /* command 0x16 (the game sends 0x3000 with SURROUND, 0 otherwise) */
static int voice_prio(const Voice *c) { return c->on != 1 ? 0 : c->phase == 3 ? 1 : c->prio; }
static int voice_vol(const Voice *c) { return c->on != 1 ? 0 : c->vol_now; }
static int alloc_voice(int prio) {
    static const u8 order[NCH] = {4, 5, 6, 7, 2, 0, 3, 1, 8, 9, 10, 11, 14, 12, 15, 13};
    int best = -1;
    for (int j = 0; j < NCH; j++) {
        int i = order[j];
        if (locked >> i & 1) continue;
        if (best >= 0) {
            int pi = voice_prio(&v[i]), pb = voice_prio(&v[best]);
            if (pi > pb || (pi == pb && voice_vol(&v[best]) <= voice_vol(&v[i]))) continue;
        }
        best = i;
    }
    if (best < 0 || prio < voice_prio(&v[best])) return -1;
    snd_n_steal += v[best].on == 1 && v[best].phase != 3;
    return best;
}

/* The wave cache: each sample decoded to PCM once, so a voice costs a read per output sample however
 * high its pitch (the karts' engines play their short loops several times faster than recorded).
 * The DS restarts ADPCM at a loop with the decoder's state from the loop start, so the decoded
 * samples are the same on every pass. A sample is decoded a slice each sound tick, on the sound's own
 * clock (WAVE_FILL samples a tick; a voice plays the same from the cache or streaming, so the pace
 * changes no sample), one sample at a time; until it is
 * whole, its notes play from the streaming decoder. So a burst of new samples (the race's first
 * effects, a course loading) never makes one output block late. When the pool is full, the samples no
 * voice plays are dropped and the rest moved down (voices follow); entries go when their data is
 * invalidated. */
#define POOL (g_low_mem ? 384 << 10 : 1 << 20) /* samples */
#define NWAVE 512
#define WAVE_FILL 1024 /* a 32 ms block holds at most 7 sound ticks: at most 7168 samples decoded in one (was 28672 at 4096) */
static s16 *pool; /* allocated at the first note: a build with sound off keeps the 2 MB */
static u32 pool_used;
static struct { u32 data, total; u32 at, done; } wave[NWAVE];
static int nwave;
static int filling = -1; /* the entry being decoded, and its decoder */
static Voice fill_dec;
static void wave_compact(void) {
    u32 at = 0;
    int k = 0;
    for (int i = 0; i < nwave; i++) {
        const s16 *w0 = pool + wave[i].at, *w1 = w0 + wave[i].total;
        int live = 0;
        for (int j = 0; j < NCH; j++) live |= v[j].on && v[j].kind == 3 && v[j].pcm >= w0 && v[j].pcm < w1;
        if (!live) continue;
        if (wave[i].at != at) {
            memmove(pool + at, w0, wave[i].total * sizeof *pool);
            for (int j = 0; j < NCH; j++)
                if (v[j].on && v[j].kind == 3 && v[j].pcm >= w0 && v[j].pcm < w1) v[j].pcm = pool + at + (v[j].pcm - w0);
        }
        wave[k] = wave[i], wave[k].at = at, at += wave[i].total, k++;
    }
    nwave = k, pool_used = at;
    if (snd_log) plat_log("snd: f%u wave cache full: %d samples kept, %u KB\n", g_frame, k, at * 2 / 1024);
}
static const s16 *wave_pcm(Voice *c) {
    static int no_pool;
#ifndef __PSP__
    static int no_cache = -1; /* MKDS_SND_NOCACHE: every voice streams (cached and streaming must sound the same) */
    if (no_cache < 0) no_cache = getenv("MKDS_SND_NOCACHE") != 0;
    if (no_cache) return 0;
#endif
    if (!pool && !no_pool && !(pool = malloc(POOL * sizeof *pool))) no_pool = 1, plat_log("snd: no memory for the wave cache\n");
    if (!pool) return 0;
    for (int i = 0; i < nwave; i++)
        if (wave[i].data == c->data && wave[i].total == c->total) return wave[i].done == wave[i].total ? pool + wave[i].at : 0;
    /* only short samples (the karts' loops, effects): a long one stays on the streaming decoder */
    if (c->total > 65536 || filling >= 0) return 0;
    if (pool_used + c->total > POOL || nwave == NWAVE) wave_compact(); /* not while filling: its entry is the last */
    if (pool_used + c->total > POOL || nwave == NWAVE) return 0;
    fill_dec = *c;
    fill_dec.loop = 0, fill_dec.dpos = 0, fill_dec.on = 1;
    if (c->fmt == 2) fill_dec.ad_pred = (s16)r16(c->data), fill_dec.ad_idx = (r16(c->data + 2) & 0x7F) > 88 ? 88 : r16(c->data + 2) & 0x7F;
    wave[nwave].data = c->data, wave[nwave].total = c->total, wave[nwave].at = pool_used, wave[nwave].done = 0;
    filling = nwave++, pool_used += c->total;
    return 0;
}
/* each sound tick: the next slice of the sample being decoded */
static void wave_fill(void) {
    if (filling < 0) return;
    s16 *d = pool + wave[filling].at;
    u32 i = wave[filling].done, e = i + WAVE_FILL < wave[filling].total ? i + WAVE_FILL : wave[filling].total;
    if (fill_dec.fmt == 2) { /* IMA-ADPCM in a tight loop: decode_next's steps, the decoder in registers */
        const u8 *m = fill_dec.mem + 4;
        int pred = fill_dec.ad_pred, idx = fill_dec.ad_idx;
        for (; i < e; i++) {
            int nb = (m[i >> 1] >> ((i & 1) * 4)) & 15;
            int stp = ima_step[idx], df = stp >> 3;
            if (nb & 1) df += stp >> 2;
            if (nb & 2) df += stp >> 1;
            if (nb & 4) df += stp;
            pred += (nb & 8) ? -df : df;
            pred = pred > 32767 ? 32767 : pred < -32767 ? -32767 : pred;
            idx += ima_idx[nb & 7];
            idx = idx < 0 ? 0 : idx > 88 ? 88 : idx;
            d[i] = (s16)pred;
        }
        fill_dec.ad_pred = pred, fill_dec.ad_idx = idx, fill_dec.dpos = e;
    } else
        for (; i < e; i++) d[i] = (s16)decode_next(&fill_dec);
    wave[filling].done = e;
    if (e == wave[filling].total) filling = -1;
}
static void wave_forget(u32 a0, u32 a1) {
    int k = 0;
    for (int i = 0; i < nwave; i++) {
        if (wave[i].data >= a0 && wave[i].data < a1) {
            if (i == filling) filling = -1;
            continue;
        }
        if (i == filling) filling = k;
        wave[k++] = wave[i];
    }
    nwave = k;
}

/* the instrument for note key of program prog in bank: fills the voice's sound; 0 when none */
static int setup_instrument(Voice *c, u32 bank, int prog, int key) {
    if (!bank || r32(bank) != 0x4B4E4253u) return 0; /* "SBNK" */
    u32 n = r32(bank + 0x38);
    if ((u32)prog >= n) return 0;
    u32 rec = r32(bank + 0x3C + (u32)prog * 4);
    int type = rec & 0xFF;
    u32 p = bank + ((rec >> 8) & 0xFFFF);
    if (type == 16) { /* drum set: one entry per key */
        int lo = r8(p), hi = r8(p + 1);
        if (key < lo || key > hi) return 0;
        p += 2 + (u32)(key - lo) * 12;
        type = r8(p), p += 2;
    } else if (type == 17) { /* key split: up to 8 regions */
        int r = 0;
        while (r < 8 && r8(p + (u32)r) && key > r8(p + (u32)r)) r++;
        if (r == 8 || !r8(p + (u32)r)) return 0;
        p += 8 + (u32)r * 12;
        type = r8(p), p += 2;
    }
    if (type < 1 || type > 3) return 0;
    u32 swav = r16(p), swar = r16(p + 2);
    c->base_key = r8(p + 4);
    c->att = r8(p + 5), c->dec = r8(p + 6), c->sus = r8(p + 7), c->rel = r8(p + 8);
    c->pan = r8(p + 9);
    c->ipos = 0, c->frac = 0;
    if (type == 2) { c->kind = 1, c->duty = (int)swav; c->rate = 8 * 440.0; c->base_key = 69; return 1; }
    if (type == 3) { c->kind = 2, c->lfsr = 0x7FFF; c->rate = 32768; return 1; }
    if (swar > 3) return 0;
    u32 arc = r32(bank + 0x18 + swar * 8);
    if (arc >> 24 != 2 || r32(arc) != 0x52415753u) return 0; /* "SWAR" */
    if (swav >= r32(arc + 0x38)) return 0;
    u32 off = r32(arc + 0x3C + swav * 4);
    u32 w = off >> 24 == 2 ? off : arc + off;
    c->kind = 0;
    c->fmt = r8(w), c->loop = r8(w + 1);
    c->rate = r16(w + 2);
    u32 ls = r16(w + 6), ll = r32(w + 8);
    c->data = w + 12;
    if (c->fmt == 2) {
        c->loop_start = ls ? (ls * 4 - 4) * 2 : 0;
        c->total = ((ls + ll) * 4 - 4) * 2;
        c->ad_pred = (s16)r16(c->data), c->ad_idx = r16(c->data + 2) & 0x7F; /* 7 bits (melonDS) */
        if (c->ad_idx > 88) c->ad_idx = 88;
        c->ad_loop_saved = 0;
    } else {
        int per = c->fmt == 1 ? 2 : 4;
        c->loop_start = ls * (u32)per;
        c->total = (ls + ll) * (u32)per;
    }
    if (!c->total || c->fmt > 2) return 0;
    /* the data read straight from guest RAM, never past its end */
    u32 moff = c->data & 0x3FFFFF, room = 0x400000 - moff;
    u32 bytes = c->fmt == 2 ? 4 + (c->total + 1) / 2 : c->fmt == 1 ? c->total * 2 : c->total;
    if (bytes > room) {
        u32 fit = c->fmt == 2 ? (room - 4) * 2 : c->fmt == 1 ? room / 2 : room;
        c->total = fit;
        if (c->loop_start >= fit) c->loop = 0;
    }
    c->mem = g_main + moff;
    c->dpos = 0;
    /* a channel starts with three timer periods of silence, an ADPCM one with eight more for its header
     * (melonDS SPU.cpp: Start's Pos = -3, NextSample_ADPCM's Pos < 8) */
    c->ipos = c->fmt == 2 ? -11 : -3, c->frac = 0;
    if ((c->pcm = wave_pcm(c)) != 0) { /* kind 3: from the cache */
        c->kind = 3;
        return 1;
    }
    c->cur = 0;
    return 1;
}

/* the LFO's output for a voice, in semitones (pitch) or as a fraction (volume, pan): a sine whose
 * size is depth / 128 of range, about speed * 3/8 Hz, after a delay in sequence ticks */
/* exp2f of the tick's discrete inputs (pitch in 1/64 semitone, gain in 1/1280 dB), remembered in small
 * direct-mapped tables: the same exp2f call, so the same bits, but the envelope's steps and the karts'
 * pitches repeat across voices and notes, and a hit is a compare instead of a software exp2f */
#define EXPC 256 /* 256 already keeps every value that comes back (host GP: 1024 or 4096 hit no more); 2 KB each */
#define EXP_NONE ((int)0x80000000) /* no tick input comes near it */
typedef struct { int key; float val; } ExpSlot;
static ExpSlot exp_pitch[EXPC], exp_gain[EXPC];
static u32 exp_hits, exp_calls;
static void exp_init(void) {
    static int done;
    if (!done) {
        for (int i = 0; i < EXPC; i++) exp_pitch[i].key = exp_gain[i].key = EXP_NONE;
        done = 1;
    }
}
static ExpSlot *exp_slot(ExpSlot *t, int key) { return &t[((u32)key * 2654435761u) >> 24]; } /* EXPC = 256 */
/* exactly the expressions the tick used before */
static float exp_pitch_of(int cents64) {
    ExpSlot *e = exp_slot(exp_pitch, cents64);
    exp_calls++;
    if (e->key == cents64) return exp_hits++, e->val;
    e->key = cents64, e->val = exp2f(cents64 / (64.0f * 12.0f));
    return e->val;
}
static float exp_gain_of(int db) {
    ExpSlot *e = exp_slot(exp_gain, db);
    exp_calls++;
    if (e->key == db) return exp_hits++, e->val;
    e->key = db, e->val = exp2f(db * (0.16609640f / 1280.0f));
    return e->val;
}

/* The LFO (vibrato, tremolo, auto-pan) as the DS's driver runs it each sound tick, checked against the
 * open re-implementation in Cog's SSEQPlayer (Channel.cpp 520-562, the sine in common.h Cnv_Sine): after
 * the mod delay, in sound ticks, the sine of the phase times range times depth, scaled to 1/64
 * semitone for pitch (x 60 >> 14) or to 0.1 dB and pan steps (>> 8); the phase moves speed << 6 a tick,
 * 128 steps a cycle. It restarts at each note, a tie's included. */
static const s8 lfo_sine_quarter[33] = {0, 6, 12, 19, 25, 31, 37, 43, 49, 54, 60, 65, 71, 76, 81, 85, 90, 94,
                                        98, 102, 106, 109, 112, 115, 117, 120, 122, 123, 125, 126, 126, 127, 127};
static int lfo_sine(int i) { /* i: 0..127, a whole cycle */
    return i < 32 ? lfo_sine_quarter[i] : i < 64 ? lfo_sine_quarter[64 - i] : i < 96 ? -lfo_sine_quarter[i - 64] : -lfo_sine_quarter[128 - i];
}
static void lfo_tick(Voice *c, Track *t) {
    c->lfo = 0;
    if (!t->mod_depth) return;
    if (c->lfo_delay < t->mod_delay) { c->lfo_delay++; return; }
    int m = lfo_sine((int)(c->lfo_counter >> 8)) * t->mod_range * t->mod_depth;
    c->lfo = t->mod_type == 0 ? (int)(((long long)m * 60) >> 14) : m >> 8;
    u32 sum = c->lfo_counter + ((u32)(t->mod_speed << 6) & 0xFFFF), phase = sum >> 8;
    while (phase >= 0x80) phase -= 0x80;
    c->lfo_counter = (sum & 0xFF) | phase << 8;
}

static void voice_pitch(Voice *c, Player *p, Track *t) {
    int cents64 = (c->key - c->base_key) * 64 + t->bend * t->bend_range / 2 + t->x_pitch;
    if (t->mod_type == 0) cents64 += c->lfo;
    if (c->sweep && c->sweep_n < c->sweep_len) cents64 += c->sweep * (c->sweep_len - c->sweep_n) / c->sweep_len;
    if (cents64 == c->last_cents) return; /* same pitch: same step */
    c->last_cents = cents64;
    float st = c->rate * exp_pitch_of(cents64) / RATE;
    c->step = st > 64.0f ? 64u << 16 : (u32)(st * 65536.0f);
    (void)p;
}

static float db_vol(int x) { /* 0..127, the DS's squared curve */
    float f = x / 127.0f;
    return f * f;
}

static void voice_volume(Voice *c, Player *p, Track *t) {
    float a = db_vol(c->vel) * db_vol(t->vol) * db_vol(t->expr) * db_vol(p->vol) * pct_gain(p->music ? music_pct : sfx_pct);
    /* the game's faders (1/10 dB) and the envelope (1/128 dB) in one: 10^(dB/20) = 2^(dB * 0.1661) */
    int db = (t->x_vol + p->x_vol + (t->mod_type == 1 ? c->lfo : 0)) * 128 + c->env; /* 1/1280 dB (faders and tremolo in 0.1 dB): an exact key for the cached gain */
    if (db != c->last_db) c->last_db = db, c->last_lin = exp_gain_of(db);
    a *= c->last_lin;
    c->vol_now = (int)(a * 65536.0f);
    int pan = c->pan + (t->pan - 64) + t->x_pan + (t->mod_type == 2 ? c->lfo : 0);
    if (pan < 0) pan = 0;
    if (pan > 127) pan = 127;
    /* Surround decay, as the DS's own sound driver (the ARM7 code in the game's image) applies it to a
     * channel's volume whenever volume or pan is set, while the decay is positive: a channel panned
     * beyond 24 or 104 is turned down, linearly in its pan, to (0x7FFF - decay) / 0x8000 at the
     * outermost point of each side's line (pan -40 and 168: at pan 0 with 0x3000, 0.86); in between
     * it is left alone. Channels 1 and 3 are left out there too (the capture playback). */
    if (surround_decay > 0 && (pan < 24 || pan > 104)) {
        int f = pan < 24 ? (pan + 40) * surround_decay + ((0x7FFF - surround_decay) << 6)
                         : (pan - 40) * -surround_decay + ((surround_decay + 0x7FFF) << 6);
        a *= f / 2097152.0f; /* the driver: volume * f >> 21 */
    }
    c->amp_l = a * (127 - pan) / 127.0f;
    c->amp_r = a * pan / 127.0f;
    if (t->mute) c->amp_l = c->amp_r = 0;
}

/* Portamento and sweep: a slide into the note, as the DS's driver sets it up at a note's start and at
 * each note of a tie (checked against the open re-implementation of its ARM7 sequencer in Cog's
 * SSEQPlayer, adapted from the FeOS Sound System: Channel.cpp UpdatePorta). Only while portamento is
 * on (C9, CE, CF or E3 turn it on): the sweep (E3) plus the distance from the portamento key, over the
 * portamento time, or without one over the note's length (none for a held note: a tie's notes jump). */
static void voice_slide(Voice *c, Track *t, int key, int length) {
    c->sweep = t->sweep, c->sweep_n = 0, c->sweep_len = 0;
    if (t->porta) {
        c->sweep += (t->porta_key - key) * 64;
        int as = c->sweep < 0 ? -c->sweep : c->sweep;
        c->sweep_len = t->porta_time ? (t->porta_time * t->porta_time * as) >> 11 : length > 0 ? length * 2 : 0; /* sequence ticks to sound ticks, about */
    }
    t->porta_key = key;
}

static void note_on(int pi, int ti, int key, int vel, int len) {
    Player *p = &pl[pi];
    Track *t = &p->t[ti];
    key += t->transpose;
    if (key < 0 || key > 127) return;
    if (t->tie && t->voice >= 0 && v[t->voice].on && v[t->voice].player == pi && v[t->voice].track == ti) {
        Voice *c = &v[t->voice];
        c->key = key, c->vel = vel, c->length = -1; /* held while the tie lasts, as the tie's first note */
        voice_slide(c, t, key, -1);
        c->lfo_delay = 0, c->lfo_counter = 0; /* the LFO restarts (Track.cpp NoteOnTie) */
        return;
    }
    t->voice = -1;
    int k = alloc_voice(p->prio + t->prio);
    if (k < 0) { snd_n_no_voice++; return; }
    Voice *c = &v[k];
    memset(c, 0, sizeof *c);
    if (!setup_instrument(c, p->bank, t->prog, key)) {
        static unsigned nf;
        if (snd_log && nf++ < 40) plat_log("snd: f%u no instrument: p%d bank %08X (%08X) prog %d key %d\n", g_frame, pi, p->bank, r32(p->bank), t->prog, key);
        return;
    }
    c->on = 1, c->player = pi, c->track = ti, c->prio = p->prio + t->prio;
    c->vol_now = 0x7FFFFFFF; /* a new note is the loudest until its first tick (Player.cpp 126) */
    c->key = key, c->vel = vel, c->length = t->tie ? -1 : len;
    if (t->att >= 0) c->att = t->att;
    if (t->dec >= 0) c->dec = t->dec;
    if (t->sus >= 0) c->sus = t->sus;
    if (t->rel >= 0) c->rel = t->rel;
    c->env = ENV_MIN, c->phase = 0;
    c->sus_level = sustain_level(c->sus);
    c->last_cents = c->last_db = c->last_pan = 0x7FFFFFFF;
    static int age;
    c->age = ++age;
    voice_slide(c, t, key, c->length);
    t->voice = k, t->voice_age = c->age;
    if (snd_log > 1) plat_log("snd: f%u note p%d t%d key %d vel %d len %d prog %d (kind %d loop %d total %u rate %.0f base %d)\n", g_frame, pi, ti, key, vel, len, t->prog, c->kind, c->loop, c->total, c->rate, c->base_key);
}

static void release_track_voices(int pi, int ti) {
    for (int i = 0; i < NCH; i++)
        if (v[i].on && v[i].player == pi && (ti < 0 || v[i].track == ti)) v[i].phase = 3;
}

static int tick_ops; /* sequence commands run this sound tick: capped, so a runaway sequence costs little */
static int track_step(int pi, int ti) {
    Player *p = &pl[pi];
    Track *t = &p->t[ti];
    if (t->finish_wait) {
        Voice *c = &v[t->voice];
        if (c->on == 1 && c->player == pi && c->track == ti && c->age == t->voice_age) return t->on;
        t->finish_wait = 0;
    }
    for (int guard = 0; guard < 1000 && tick_ops < 4000 && t->wait == 0 && !t->finish_wait && t->on; guard++, tick_ops++) {
        u32 pc = t->pc;
        int c = r8(pc++);
        if (snd_log > 3) plat_log("snd: p%d t%d %08X %02X %02X %02X %02X\n", pi, ti, pc - 1, c, r8(pc), r8(pc + 1), r8(pc + 2));
        int pre = 0; /* 1 random, 2 variable */
        int ifskip = 0;
        if (c == 0xA2) { ifskip = !t->cond; c = r8(pc++); }
        if (c == 0xA0) { pre = 1, c = r8(pc++); }
        else if (c == 0xA1) { pre = 2, c = r8(pc++); }
        /* the last argument of a prefixed command: random (min, max) or a variable */
#define LAST_ARG(normal) (pre == 1 ? ({ s16 lo_ = (s16)r16(pc), hi_ = (s16)r16(pc + 2); pc += 4; lo_ + (hi_ > lo_ ? rand() % (hi_ - lo_ + 1) : 0); }) \
                        : pre == 2 ? ({ int vi_ = r8(pc++); int vv_ = var_get(pi, vi_); if (snd_log > 1 && p->music) plat_log("snd: f%u music p%d t%d reads variable %d = %d (command %02X)\n", g_frame, pi, ti, vi_, vv_, c); vv_; }) : (normal))
        if (c < 0x80) {
            int vel = r8(pc++);
            int len = LAST_ARG((int)read_var(&pc));
            t->pc = pc;
            if (!ifskip) {
                note_on(pi, ti, c, vel, len);
                if (t->note_wait) t->wait = len;
                if (t->note_wait && len == 0 && t->voice >= 0) t->finish_wait = 1; /* as the DS: until the note ends */
            }
            continue;
        }
        switch (c) {
        case 0x80: { int w = LAST_ARG((int)read_var(&pc)); if (!ifskip) t->wait = w; break; }
        case 0x81: { int pr = LAST_ARG((int)read_var(&pc)); if (!ifskip) t->prog = pr; break; }
        case 0x93: { int tn = r8(pc++); u32 off = rd24(pc); pc += 3;
            if (!ifskip && tn < NTRACK) { Track *o = &p->t[tn]; track_reset(o); o->on = 1; o->pc = p->base + off; } break; }
        case 0x94: { u32 off = rd24(pc); pc += 3; if (!ifskip) { pc = p->base + off; } break; }
        case 0x95: { u32 off = rd24(pc); pc += 3; if (!ifskip && t->sp < 3) { t->stack[t->sp++] = pc; pc = p->base + off; } break; }
        case 0xFD: if (!ifskip && t->sp > 0) pc = t->stack[--t->sp]; break;
        case 0xD4: { int n = LAST_ARG(r8(pc++)); if (!ifskip && t->sp < 3) { t->loops[t->sp] = n; t->stack[t->sp++] = pc; } break; }
        case 0xFC: if (!ifskip && t->sp > 0) { int s = t->sp - 1; if (t->loops[s] == 0 || --t->loops[s] > 0) pc = t->stack[s]; else t->sp--; } break;
        case 0xFE: pc += 2; break;
        case 0xFF: if (!ifskip) { if (snd_log > 1) plat_log("snd: f%u p%d t%d end\n", g_frame, pi, ti); t->on = 0; t->pc = pc; release_track_voices(pi, ti); return 0; } break;
        case 0xC0: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->pan = x; break; }
        case 0xC1: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->vol = x; break; }
        case 0xC2: { int x = LAST_ARG(r8(pc++)); if (!ifskip) p->vol = x; break; }
        case 0xC3: { int x = LAST_ARG((s8)r8(pc++)); if (!ifskip) t->transpose = x; pc += 0; break; }
        case 0xC4: { int x = LAST_ARG((s8)r8(pc++)); if (!ifskip) t->bend = x; break; }
        case 0xC5: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->bend_range = x; break; }
        case 0xC6: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->prio = x; break; }
        case 0xC7: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->note_wait = x; break; }
        case 0xC8: { int x = LAST_ARG(r8(pc++)); if (!ifskip) { t->tie = x; if (!x) release_track_voices(pi, ti); } break; }
        case 0xC9: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->porta_key = x + t->transpose, t->porta = 1; break; } /* Track.cpp: the key, and portamento on */
        case 0xCA: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->mod_depth = x; break; }
        case 0xCB: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->mod_speed = x; break; }
        case 0xCC: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->mod_type = x; break; }
        case 0xCD: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->mod_range = x; break; }
        case 0xCE: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->porta = x; break; }
        case 0xCF: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->porta_time = x, t->porta = 1; break; }
        case 0xD6:
            (void)LAST_ARG(r8(pc++)); break; /* modulation and portamento: not yet */
        case 0xD0: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->att = x; break; }
        case 0xD1: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->dec = x; break; }
        case 0xD2: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->sus = x; break; }
        case 0xD3: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->rel = x; break; }
        case 0xD5: { int x = LAST_ARG(r8(pc++)); if (!ifskip) t->expr = x; break; }
        case 0xE0: { int x = pre ? LAST_ARG(0) : (int)r16(pc); if (!pre) pc += 2; if (!ifskip) t->mod_delay = x; break; }
        case 0xE1: { int x = pre ? LAST_ARG(0) : r16(pc); if (!pre) pc += 2;
            if (!ifskip) { if (snd_log && p->music && x != p->tempo) plat_log("snd: f%u music p%d tempo %d -> %d%s\n", g_frame, pi, p->tempo, x, pre ? " (from a variable or random)" : ""); p->tempo = x; } break; }
        case 0xE3: { int x = pre ? LAST_ARG(0) : (s16)r16(pc); if (!pre) pc += 2; if (!ifskip) t->sweep = x, t->porta = 1; break; }
        default:
            if (c >= 0xB0 && c <= 0xBD) {
                int vi = r8(pc++);
                int val = pre ? LAST_ARG(0) : (s16)r16(pc);
                if (!pre) pc += 2;
                if (ifskip) break;
                int x = var_get(pi, vi), set = 1;
                if (snd_log > 1 && p->music) plat_log("snd: f%u music p%d t%d variable op %02X var %d (= %d) with %d\n", g_frame, pi, ti, c, vi, x, val);
                switch (c) {
                case 0xB0: x = val; break;
                case 0xB1: x += val; break;
                case 0xB2: x -= val; break;
                case 0xB3: x *= val; break;
                case 0xB4: if (val) x /= val; break;
                case 0xB5: x = val >= 0 ? x << val : x >> -val; break;
                case 0xB6: x = val > 0 ? rand() % (val + 1) : -(rand() % (-val + 1)); break;
                default: set = 0; break;
                }
                switch (c) {
                case 0xB8: t->cond = x == val; break;
                case 0xB9: t->cond = x >= val; break;
                case 0xBA: t->cond = x > val; break;
                case 0xBB: t->cond = x <= val; break;
                case 0xBC: t->cond = x < val; break;
                case 0xBD: t->cond = x != val; break;
                }
                if (set) var_set(pi, vi, (s16)x);
                break;
            }
            { /* once per command, always: the census of the game's sequences found none, so any is news */
                static u8 told[256];
                if (!told[c]++) plat_log("snd: unimplemented sequence command %02X at %08X (its track stops)\n", c, pc - 1);
            }
            t->on = 0;
            release_track_voices(pi, ti); /* as at the track's end: a tied voice would otherwise hold for ever */
            return 0;
        }
#undef LAST_ARG
        t->pc = pc;
    }
    if (t->wait > 0) t->wait--;
    return t->on;
}

static void player_stop(int pi) {
    release_track_voices(pi, -1);
    pl[pi].playing = pl[pi].prepared = 0;
    for (int i = 0; i < NTRACK; i++) pl[pi].t[i].on = 0;
}

/* --- the tick: sequences, envelopes, volumes ---------------------------------------------------- */

int snd_voices_on(void) { int n = 0; for (int i = 0; i < NCH; i++) n += v[i].on != 0; return n; }
int snd_music_on(void) { int n = 0; for (int i = 0; i < NPLAYER; i++) n += pl[i].playing && pl[i].music; return n; }
/* the driver's state for the ARM9 in the shared work: players and channels that sound */
static void write_status(void) {
    if (!shared) return;
    u32 ps = 0, cs = 0;
    for (int pi = 0; pi < NPLAYER; pi++) if (pl[pi].playing) ps |= 1u << pi;
    for (int i = 0; i < NCH; i++) if (v[i].on) cs |= 1u << i;
    wr32(shared + 4, ps);
    wr16(shared + 8, (u16)cs);
}

static void sound_tick(void) {
    exp_init();
    tick_ops = 0;
#ifdef __PSP__
    u32 tf = sceKernelGetSystemTimeLow();
    wave_fill();
    snd_blk_fill += sceKernelGetSystemTimeLow() - tf;
#else
    wave_fill();
#endif
    for (int pi = 0; pi < NPLAYER; pi++) {
        Player *p = &pl[pi];
        if (!p->playing) continue;
        p->tempo_count += (p->tempo * p->tempo_ratio) >> 8; /* as Cog's SSEQPlayer Player.cpp 157 */
        int alive = 0;
        while (p->tempo_count >= 240) {
            p->tempo_count -= 240;
            alive = 0;
            for (int ti = 0; ti < NTRACK; ti++)
                if (p->t[ti].on) alive |= track_step(pi, ti);
            /* the voices' note lengths count in sequence ticks */
            for (int i = 0; i < NCH; i++)
                if (v[i].on && v[i].player == pi && v[i].phase != 3 && v[i].length > 0 && --v[i].length == 0) v[i].phase = 3;
        }
        int any = 0;
        for (int ti = 0; ti < NTRACK; ti++) any |= p->t[ti].on;
        if (!any) {
            int sounding = 0;
            for (int i = 0; i < NCH; i++) sounding |= v[i].on && v[i].player == pi;
            if (!sounding) { p->playing = 0; if (snd_log > 1) plat_log("snd: f%u player %d ended\n", g_frame, pi); }
        }
        (void)alive;
    }
    write_status();
    for (int i = 0; i < NCH; i++) {
        Voice *c = &v[i];
        if (!c->on) continue;
        if (c->on == 2) { c->on = 0; continue; }
        switch (c->phase) {
        case 0: {
            int k = attack_coef(c->att);
            c->env = (int)(((long long)c->env * k) >> 8);
            if (c->env >= -64 || k == 0) c->env = 0, c->phase = 1;
            break;
        }
        case 1: {
            int sl = c->sus_level;
            c->env -= fall_rate(c->dec);
            if (c->env <= sl) c->env = sl, c->phase = 2;
            break;
        }
        case 2: break;
        case 3:
            c->env -= fall_rate(c->rel);
            if (c->env <= ENV_MIN) { c->on = 0; continue; } /* -72.3 dB: the DS stops the channel there */
            break;
        }
        Player *p = &pl[c->player];
        Track *t = &p->t[c->track];
        if (c->sweep_n < c->sweep_len) c->sweep_n++;
        lfo_tick(c, t);
        voice_pitch(c, p, t);
        voice_volume(c, p, t);
    }
}

/* --- the stress test ---------------------------------------------------------------------------
 * Proof on the Go, without ears, that heavy frames no longer starve the sound: "ms/N" (the PSP's
 * switch file mkds_snd_stress, MKDS_SND_STRESS on the host) stalls the game thread for ms every N
 * frames, busy (a sleep would hand the CPU to the sound), and empties the wave cache at each load so
 * the race's first effects decode as on a cold start. Off unless set. audio.c logs the late blocks
 * every 10 s and the worst gap after each load (snd_loads, snd_load_frame). */
static int stress_ms, stress_every;
volatile u32 snd_loads, snd_load_frame; /* loads seen (wave data replaced), the frame of the last */
void snd_stress(const char *spec) {
    int ms = 0, every = 1;
    if (!spec || sscanf(spec, "%d/%d", &ms, &every) < 1) return;
    stress_ms = ms > 0 ? (ms > 1000 ? 1000 : ms) : 0, stress_every = every > 0 ? every : 1;
    plat_log("snd: stress test: the game thread stalls %d ms every %d frames; the wave cache emptied at each load\n", stress_ms, stress_every);
}
static void stress_frame(void) {
    if (!stress_ms || g_frame % (u32)stress_every) return;
#ifdef __PSP__
    u32 t0 = sceKernelGetSystemTimeLow();
    while (sceKernelGetSystemTimeLow() - t0 < (u32)stress_ms * 1000u) {}
#else
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    do clock_gettime(CLOCK_MONOTONIC, &b); while ((b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec) < stress_ms * 1000000LL);
#endif
}

/* --- commands from the ARM9 --------------------------------------------------------------------- */

/* With an audio thread (the PSP), the game thread still runs each command at once, as the list is sent,
 * under a lock the sound thread takes for its tick (the mixing itself goes without it). The ARM9 counts
 * a list as done when the shared work's first word has moved past it, and only then trusts the player
 * status beside it: a player started but not yet marked as playing reads as one that has finished, and
 * the game gives its handle up. And the ARM9 sometimes waits for that counter, spinning, so the list must
 * be done on the game thread: a lower-priority sound thread would never get to it. */
int snd_threaded;
/* sound is playing: the platform's output started and mixes the game's sound (the PSP's audio thread,
 * psp_audio_enable: not with the switch file mkds_no_sound, nor when the channel could not start).
 * ui.c's SOUND page says SOUND IS OFF IN THIS BUILD otherwise. */
int snd_running(void) { return snd_threaded; }
#ifdef __PSP__
static SceUID lock_sema = -1;
void snd_lock_init(void) { if (lock_sema < 0) lock_sema = sceKernelCreateSema("snd", 0, 1, 1, 0); }
static void lock(void) { if (lock_sema >= 0) sceKernelWaitSema(lock_sema, 1, 0); }
static void unlock(void) { if (lock_sema >= 0) sceKernelSignalSema(lock_sema, 1); }
#else
static void lock(void) {}
static void unlock(void) {}
#endif
static void command_now(u32 id, u32 a0, u32 a1, u32 a2, u32 a3);
#ifdef __PSP__
static u32 list_t0;
#endif
void snd_list_begin(void) {
#ifdef __PSP__
    list_t0 = sceKernelGetSystemTimeLow();
#endif
    lock();
}
void snd_command(u32 id, u32 a0, u32 a1, u32 a2, u32 a3) { command_now(id, a0, a1, a2, a3); }
/* the list has run: the status it changed, then the counter (never the count before the state it covers) */
void snd_list_done(u32 counter) {
    write_status();
    if (counter) {
        __sync_synchronize();
        wr32(counter, rd32(counter) + 1);
    }
    unlock();
#ifdef __PSP__
    snd_us_cmd += sceKernelGetSystemTimeLow() - list_t0;
#endif
}
static void command_now(u32 id, u32 a0, u32 a1, u32 a2, u32 a3) {
    static int init;
    if (!init) {
        init = 1;
        const char *e = getenv("MKDS_SNDLOG");
        snd_log = e ? atoi(e) : 0;
    }
    switch (id) {
    case 0x00: case 0x02: { /* start / prepare a sequence: (player, data base, offset, bank) */
        if (a0 >= NPLAYER) break;
        if (pl[a0].music && pl[a0].playing) {
            snd_n_music_cut++;
            if (snd_log) plat_log("snd: f%u music on player %u (%08X) replaced\n", g_frame, a0, pl[a0].base);
        }
        player_stop((int)a0);
        Player *p = &pl[a0];
        p->base = a1, p->bank = a3;
        p->music = r32(a1 - 0x1C) == 0x51455353u; /* "SSEQ" just before the data: a whole sequence file */
        p->tempo = 120, p->tempo_count = 240, p->vol = 127, p->x_vol = 0;
        p->prio = 64, p->tempo_ratio = 256; /* the game sends the archive's channel priority with every start (field 4) */
        for (int i = 0; i < NTRACK; i++) track_reset(&p->t[i]);
        p->t[0].on = 1, p->t[0].pc = a1 + a2;
        p->prepared = 1;
        if (id == 0x00) p->playing = 1;
        snd_n_starts++, snd_n_music_starts += p->music;
        if (snd_log) plat_log("snd: f%u prepare player %u at %08X+%X bank %08X%s\n", g_frame, a0, a1, a2, a3, p->music ? " (music)" : "");
        break;
    }
    case 0x1D: /* the shared work */
        if (a0 - 0x02000000u < 0x400000u - 0x300u) shared = a0;
        break;
    case 0x03: /* start the prepared sequence */
        if (a0 < NPLAYER && pl[a0].prepared) pl[a0].playing = 1;
        break;
    case 0x01: /* stop */
        if (snd_log && a0 < NPLAYER && pl[a0].music && pl[a0].playing) plat_log("snd: f%u music on player %u (%08X) stopped\n", g_frame, a0, pl[a0].base);
        if (a0 < NPLAYER) player_stop((int)a0);
        break;
    case 0x06: { /* player parameter: (player, field, value, size) */
        if (a0 >= NPLAYER) break;
        /* the fields by their offset in the DS driver's player: 4 the channel priority (u8), 6 the fader
         * (s16, 0.1 dB: the game's volume and the archive's sequence volume), 0x1A the tempo ratio (u16, 256
         * as written). Field 4 was taken for the volume: the values it carries are the archive's channel
         * priorities, 64 for every song and 96 for effects (the engine's SSAR 0/167: volume 127, priority
         * 96, field 4 = 96), so songs played 12 dB and effects 5 dB too quiet and all at one priority;
         * 0x1A (300 at each final lap: the music 17% faster) was dropped. */
        if (a1 == 4) pl[a0].prio = (int)(a2 & 0xFF);
        else if (a1 == 6) pl[a0].x_vol = (s16)a2;
        else if (a1 == 0x1A) pl[a0].tempo_ratio = (int)(a2 & 0xFFFF);
        else {
            static u8 told[64];
            if (a1 < 64 && !told[a1]++) plat_log("snd: player parameter field %X (value %X, size %u) not played\n", a1, a2, a3);
        }
        break;
    }
    case 0x07: { /* track parameter: (size << 24 | player, track mask, field, value) */
        u32 pi = a0 & 0xFFFFFF;
        if (pi >= NPLAYER) break;
        for (int ti = 0; ti < NTRACK; ti++) {
            if (!(a1 & (1u << ti))) continue;
            Track *t = &pl[pi].t[ti];
            if (a2 == 9) t->x_pan = (s8)a3;
            else if (a2 == 0xA) t->x_vol = (s16)a3;
            else if (a2 == 0xC) t->x_pitch = (s16)a3;
        }
        break;
    }
    case 0x0A: /* a player's sequence variable: (player, variable, value) */
        if (a0 < NPLAYER && a1 < 16) var_set((int)a0, (int)a1, (s16)a2);
        break;
    case 0x0B: /* a global sequence variable (as seen in no list yet; arguments to confirm) */
        if (snd_log) plat_log("snd: f%u command 0B (%X, %X, %X, %X)\n", g_frame, a0, a1, a2, a3);
        break;
    case 0x1A: /* lock channels (mask): the game keeps them (it plays its capture buffers on 1 and 3) */
        locked |= a0 & 0xFFFF;
        for (int i = 0; i < NCH; i++)
            if (a0 >> i & 1) v[i].on = 0;
        break;
    case 0x1B: /* unlock channels (mask) */
        locked &= ~(a0 & 0xFFFF);
        break;
    case 0x0C: /* start timers: (channel mask, capture mask, alarm mask, ...): with both captures and channels
                * 1 and 3, the game's output effect runs (see out_effect) */
        if ((a1 & 3) == 3 && (a0 & 0xA) == 0xA) capture_on = 1;
        break;
    case 0x0D: /* stop timers */
        if (a1 & 3) capture_on = 0;
        break;
    case 0x16: /* surround decay */
        surround_decay = (int)a0;
        break;
    case 0x17: /* master volume, 0-127 */
        master_vol = (int)(a0 & 0x7F);
        break;
    case 0x08: /* mute tracks: (player, mask, on) */
        if (a0 < NPLAYER)
            for (int ti = 0; ti < NTRACK; ti++)
                if (a1 & (1u << ti)) pl[a0].t[ti].mute = (int)a2;
        break;
    case 0x1E: case 0x1F: /* data in [a0, a1) is about to go: sequences, banks */
        for (int pi = 0; pi < NPLAYER; pi++) {
            u32 x = id == 0x1E ? pl[pi].base : pl[pi].bank;
            if ((pl[pi].prepared || pl[pi].playing) && x >= a0 && x < a1) {
                for (int i = 0; i < NCH; i++) if (v[i].on && v[i].player == pi) v[i].on = 0;
                player_stop(pi);
            }
        }
        break;
    case 0x20: /* wave data in [a0, a1): new samples coming, a course or menu loading */
        for (int i = 0; i < NCH; i++)
            if (v[i].on && (v[i].kind == 0 || v[i].kind == 3) && v[i].data >= a0 && v[i].data < a1) v[i].on = 0;
        wave_forget(a0, a1);
        if (snd_load_frame != g_frame || !snd_loads) {
            snd_loads++, snd_load_frame = g_frame;
            if (stress_ms) { /* the stress test: every sample decoded anew after a load, as at the very first race */
                filling = -1;
                wave_compact();
                plat_log("snd: stress: wave cache emptied at the load at frame %u (%d samples still playing kept)\n", g_frame, nwave);
            }
        }
        break;
    default:
        if (snd_log > 2) plat_log("snd: command %02X (%X, %X, %X, %X)\n", id, a0, a1, a2, a3);
        break;
    }
}

/* --- output ------------------------------------------------------------------------------------- */

static double tick_left;
static int acc[2 * 1024]; /* left and right interleaved, as the output: one pointer walks both */
/* The game's capture output effect (the SOUND setting of its options: SURROUND, STEREO, HEADPHONES).
 * On the DS the mix is captured into two buffers, the ARM9 processes each 512-sample half as its alarm
 * fires, and channels 1 and 3 play the result as the output. Here the same processing runs on our mix,
 * as the game's own functions compute it (read from its code, re-implemented): the type is the one the
 * game set (0x0216EA84, from its table at 0212F720): 0 none (STEREO, 0212F59C), 1 SURROUND (0212F3F8: the
 * left-minus-right of two samples back added to the left, taken from the right), 2 HEADPHONES (0212F1F8:
 * each side adds a quarter of the other side's sum 24 samples back, the slot restarting with each half),
 * 3 MONO (0212F1AC: (L + R + 1) / 2 on both). Values are the captured ones: the mix clamped to 16 bits. */
static int fx_pos;              /* the position in the current 512-sample half */
static int fx_diff[2];          /* SURROUND: the last two left-minus-right */
static int fx_hp[24][2];        /* HEADPHONES: each slot's next additions to left and right */
static int clamp16(int x) { return x > 32767 ? 32767 : x < -32768 ? -32768 : x; }
static void out_effect(int n) {
    u32 t = rd32(0x0216EA84u);
#ifndef __PSP__
    static int force = -2; /* MKDS_SND_FX=0-3: that type whatever the game set (host tests of each mode) */
    if (force == -2) force = getenv("MKDS_SND_FX") ? atoi(getenv("MKDS_SND_FX")) : -1;
    if (force >= 0) t = (u32)force;
#endif
    if (rd32(0x0216EA88u) >> 24 != 2 || t > 3 || t == 0) { fx_pos = (fx_pos + n) & 511; return; } /* the halves go on */
    for (int k = 0; k < n; k++, fx_pos = (fx_pos + 1) & 511) {
        int l = clamp16(acc[2 * k] >> 12), r = clamp16(acc[2 * k + 1] >> 12);
        if (t == 1) {
            /* 0212F3F8: the two differences carried into the next half are clamped, the others not */
            int d = fx_pos < 2 ? clamp16(fx_diff[0]) : fx_diff[0];
            fx_diff[0] = fx_diff[1], fx_diff[1] = l - r;
            l = clamp16(l + d), r = clamp16(r - d);
        } else if (t == 2) {
            int j = fx_pos % 24, sl = l + fx_hp[j][0], sr = r + fx_hp[j][1];
            fx_hp[j][0] = (sr + 1) >> 2, fx_hp[j][1] = (sl + 1) >> 2;
            l = clamp16(sl), r = clamp16(sr);
        } else
            l = r = (l + r + 1) >> 1;
        acc[2 * k] = l << 12, acc[2 * k + 1] = r << 12;
    }
}

static void render(s16 *out, int n) {
    memset(acc, 0, (size_t)n * 8);
    for (int i = 0; i < NCH; i++) { /* voice by voice, in integers (amplitudes in 1/4096) */
        Voice *c = &v[i];
        if (c->on != 1) continue;
        int al = (int)(c->amp_l * 4096.0f), ar = (int)(c->amp_r * 4096.0f); /* full gain, hard-panned: the sample at full scale, as the DS (melonDS SPU.cpp Run, PanOutput, Mix: sample << 4 x 128 x 128 >> 10 >> 8) */
        /* at most full gain: 16 voices of +-32768 x 4096 just fit an int, more would wrap into a click */
        if (al > 4096) al = 4096;
        if (ar > 4096) ar = 4096;
        /* The DS's channels don't interpolate (melonDS SPU.cpp SPUChannel::Run: "interpolation (emulation
         * improvement, not a hardware feature)"): the channel timer runs, each overflow fetches the next
         * sample, and the channel outputs the one it holds. So each output sample moves the timer a step,
         * then takes the held sample; past the end a looping sample goes back to its loop start, another one
         * stops (silent from then: melonDS NextSample_*). Cached and streaming voices give the same. */
        if (c->kind == 3) { /* from the cache: one read per output sample */
            const s16 *pc = c->pcm;
            int pos = c->ipos, tot = (int)c->total, ls = (int)c->loop_start;
            u32 fr = c->frac, st = c->step;
            int lp = c->loop && ls < tot;
            if (!al && !ar) { /* silent (faded to nothing, or panned off): only the position moves */
                unsigned long long f = (unsigned long long)fr + (unsigned long long)st * (u32)n;
                pos += (int)(f >> 16), fr = (u32)(f & 0xFFFF);
                if (pos >= tot) {
                    if (!lp) c->on = 2;
                    else pos = ls + (pos - tot) % (tot - ls);
                }
                c->ipos = pos, c->frac = fr;
                continue;
            }
            for (int k = 0; k < n;) {
                /* a run of steps that stays on the sample: no checks inside */
                int run = 0;
                if (pos >= 0 && pos < tot) {
                    run = n - k;
                    if (st) {
                        unsigned long long fit = (((unsigned long long)(tot - pos) << 16) - fr - 1) / st; /* pos + (fr + j st) >> 16 < tot */
                        if (fit < (unsigned long long)run) run = (int)fit;
                    }
                }
                { /* the hot loop: a pointer into the sample, one into the mix, everything in registers */
                    const s16 *q = pc + pos;
                    int *ac = acc + 2 * k;
                    for (int *ae = ac + 2 * run; ac < ae; ac += 2) {
                        fr += st;
                        q += fr >> 16, fr &= 0xFFFF;
                        int sm = *q;
                        ac[0] += sm * al, ac[1] += sm * ar;
                    }
                    if (run) pos = (int)(q - pc);
                    k += run;
                }
                if (k < n) { /* one step the long way: the start delay, or the end */
                    fr += st;
                    pos += (int)(fr >> 16), fr &= 0xFFFF;
                    if (pos >= tot) {
                        if (!lp) { c->on = 2; break; }
                        pos = ls + (pos - tot) % (tot - ls);
                    }
                    if (pos >= 0) {
                        int sm = pc[pos];
                        acc[2 * k] += sm * al, acc[2 * k + 1] += sm * ar;
                    }
                    k++;
                }
            }
            c->ipos = pos, c->frac = fr;
            continue;
        }
        if (c->kind == 0) { /* streaming: each timer overflow decodes the next sample */
            int cur = c->cur, ip = c->ipos, done = 0;
            u32 fr = c->frac, st = c->step;
            u32 tot = c->total;
            int lp = c->loop && c->loop_start < tot;
            if (c->fmt == 2) { /* IMA-ADPCM: decode_next's steps inline, the decoder in registers */
                const u8 *m = c->mem + 4;
                int pred = c->ad_pred, idx = c->ad_idx;
                u32 dp = c->dpos, ls = c->loop_start;
                for (int *ac = acc, *ae = acc + 2 * n; ac < ae; ac += 2) {
                    fr += st;
                    for (u32 w = fr >> 16; w; w--) {
                        if (++ip < 0) continue; /* the start delay */
                        if (dp >= tot) { done = 1; break; } /* the last sample has had its time */
                        if (c->loop && dp == ls && !c->ad_loop_saved) c->ad_loop_pred = pred, c->ad_loop_idx = idx, c->ad_loop_saved = 1;
                        int nb = (m[dp >> 1] >> ((dp & 1) * 4)) & 15;
                        int stp = ima_step[idx], df = stp >> 3;
                        if (nb & 1) df += stp >> 2;
                        if (nb & 2) df += stp >> 1;
                        if (nb & 4) df += stp;
                        pred += (nb & 8) ? -df : df;
                        pred = pred > 32767 ? 32767 : pred < -32767 ? -32767 : pred;
                        idx += ima_idx[nb & 7];
                        idx = idx < 0 ? 0 : idx > 88 ? 88 : idx;
                        cur = pred;
                        if (++dp >= tot && lp) {
                            dp = ls;
                            if (c->ad_loop_saved) pred = c->ad_loop_pred, idx = c->ad_loop_idx;
                        }
                    }
                    if (done) break;
                    fr &= 0xFFFF;
                    if (ip >= 0) ac[0] += cur * al, ac[1] += cur * ar;
                }
                c->ad_pred = pred, c->ad_idx = idx, c->dpos = dp;
            } else {
                for (int *ac = acc, *ae = acc + 2 * n; ac < ae; ac += 2) {
                    fr += st;
                    for (u32 w = fr >> 16; w; w--) {
                        if (++ip < 0) continue;
                        if (c->dpos >= tot) { done = 1; break; }
                        cur = decode_next(c); /* wraps a looping sample itself */
                        c->on = 1;           /* its end is the next overflow's, above */
                    }
                    if (done) break;
                    fr &= 0xFFFF;
                    if (ip >= 0) ac[0] += cur * al, ac[1] += cur * ar;
                }
            }
            if (done) c->on = 2;
            c->cur = cur, c->frac = fr, c->ipos = ip;
            continue;
        }
        for (int k = 0; k < n && c->on == 1; k++) {
            int sm = voice_sample(c);
            acc[2 * k] += sm * al, acc[2 * k + 1] += sm * ar;
            voice_advance(c);
        }
    }
    if (capture_on) out_effect(n);
    for (int k = 0; k < 2 * n; k++) {
        int x = (int)(((long long)acc[k] * master_vol) >> 7) >> 12; /* melonDS SPU::Mix: output * MasterVolume >> 7 */
        out[k] = (s16)(x > 32767 ? 32767 : x < -32768 ? -32768 : x);
    }
}

/* n stereo samples of what plays, the sequencer ticking as the DS's would */
#ifndef __PSP__
#include <time.h>
static double mix_s;
static void mix_report(void) { if (snd_log) plat_log("snd: mixing took %.2f s of CPU; exp2f remembered %u of %u; %u notes took a sounding voice, %u found none\n", mix_s, exp_hits, exp_calls, snd_n_steal, snd_n_no_voice); }
#endif
void snd_mix(s16 *out, int n) {
#ifdef __PSP__
    snd_blk_tick = snd_blk_fill = snd_blk_mix = 0;
#else
    static int rep;
    if (!rep) rep = 1, atexit(mix_report);
    clock_t c0 = clock();
#endif
    while (n > 0) {
        if (tick_left < 1) {
#ifdef __PSP__
            u32 t1 = sceKernelGetSystemTimeLow();
            lock();
            sound_tick();
            unlock();
            u32 dt = sceKernelGetSystemTimeLow() - t1;
            snd_us_tick += dt, snd_blk_tick += dt;
#else
            sound_tick();
#endif
            tick_left += TICK_SAMPLES;
        }
        int m = (int)tick_left;
        if (m > n) m = n;
#ifdef __PSP__
        u32 t3 = sceKernelGetSystemTimeLow();
        render(out, m);
        u32 dm = sceKernelGetSystemTimeLow() - t3;
        snd_us_mix += dm, snd_blk_mix += dm;
#else
        render(out, m);
#endif
        out += 2 * m, n -= m, tick_left -= m;
    }
#ifndef __PSP__
    mix_s += (double)(clock() - c0) / CLOCKS_PER_SEC;
#endif
}

#ifndef __PSP__
static FILE *wav;
static u32 wav_samples;
static void wav_close(void) {
    if (!wav) return;
    u32 bytes = wav_samples * 4;
    u8 h[44];
    memcpy(h, "RIFF", 4), *(u32 *)(h + 4) = 36 + bytes, memcpy(h + 8, "WAVEfmt ", 8);
    *(u32 *)(h + 16) = 16, *(u16 *)(h + 20) = 1, *(u16 *)(h + 22) = 2, *(u32 *)(h + 24) = RATE;
    *(u32 *)(h + 28) = RATE * 4, *(u16 *)(h + 32) = 4, *(u16 *)(h + 34) = 16;
    memcpy(h + 36, "data", 4), *(u32 *)(h + 40) = bytes;
    fseek(wav, 0, SEEK_SET);
    fwrite(h, 1, 44, wav);
    fclose(wav);
    wav = 0;
}
#endif

/* once a DS frame: the host writes the frame's sound to MKDS_WAV */
void snd_vblank(void) {
    stress_frame();
#ifndef __PSP__
    static int init;
    static double carry;
    if (!init) {
        init = 1;
        const char *p = getenv("MKDS_WAV");
        const char *mv = getenv("MKDS_SND_MUSIC"), *sv = getenv("MKDS_SND_SFX"); /* the settings, for tests */
        if (mv || sv) snd_set_volume(mv ? atoi(mv) : 100, sv ? atoi(sv) : 100);
        snd_stress(getenv("MKDS_SND_STRESS"));
        if (p && (wav = fopen(p, "wb"))) {
            static u8 zero[44];
            fwrite(zero, 1, 44, wav);
            atexit(wav_close);
        }
    }
    if (!wav) return;
    if (snd_log && g_frame % 600 == 0) {
        plat_log("snd: f%u voices:", g_frame);
        for (int i = 0; i < NCH; i++)
            if (v[i].on) plat_log(" [p%d t%d ph%d env%d len%d a%.3f k%d]", v[i].player, v[i].track, v[i].phase, v[i].env / 128, v[i].length, v[i].amp_l + v[i].amp_r, v[i].kind);
        plat_log(" | playing");
        for (int pi = 0; pi < NPLAYER; pi++) if (pl[pi].playing) plat_log(" %d(v%d x%d T%d)", pi, pl[pi].vol, pl[pi].x_vol, pl[pi].tempo);
        plat_log("\n");
    }
    /* MKDS_SND_PSP=k: as the PSP plays it, the commands queued for a sound thread that mixes 1024-sample
     * blocks, and the game k times slower than the sound (the Go's race) */
    static int psp = -1;
    if (psp < 0) psp = getenv("MKDS_SND_PSP") ? atoi(getenv("MKDS_SND_PSP")) : 0, snd_threaded = psp > 0;
    carry += FRAME_SAMPLES * (psp > 0 ? psp : 1);
    int blk = psp > 0 ? 1024 : (int)carry;
    static s16 buf[2 * 1024];
    while (carry >= blk && blk > 0) {
        carry -= blk;
        snd_mix(buf, blk);
        fwrite(buf, 4, (size_t)blk, wav);
        wav_samples += (u32)blk;
    }
#endif
}
