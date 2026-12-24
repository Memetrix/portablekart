/* Native sound driver (runtime/src/snd.c) */
#pragma once
#include "recomp.h"
void snd_list_begin(void);                                 /* an ARM9 list: its commands, then snd_list_done */
void snd_command(u32 id, u32 a0, u32 a1, u32 a2, u32 a3); /* one command of an ARM9 list */
void snd_list_done(u32 counter); /* the list has run: the finished-command counter (0: none yet) moves */
void snd_mix(s16 *out, int n);                             /* n stereo samples, 32768 Hz */
void snd_vblank(void);                                     /* once a DS frame */
void snd_set_rate(int hz);                                 /* before the first snd_mix */
int psp_audio_boot(void);   /* PSP (runtime/psp/audio.c): the audio channel from boot, silent */
int psp_audio_enable(void); /* PSP: native sound into that channel */
void snd_lock_init(void);   /* PSP: the lock between the game thread's commands and the sound thread's tick */
void snd_stress(const char *spec); /* the stress test "ms/N" (switch file mkds_snd_stress): see snd.c */
void psp_snd_stress_file(const char *path); /* PSP: snd_stress with that file's text */
void snd_set_volume(int music_pct, int sfx_pct);             /* the settings' sliders, 0-100 each (100: full) */
