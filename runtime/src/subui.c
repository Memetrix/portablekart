/* The DS bottom screen's race UI, switched off when nothing shows it (g_no_sub_ui: switch file
 * mkds_no_sub_ui on the PSP, MKDS_NO_SUB_UI on the host). The one-screen HUD reads the race from the
 * game's own structures (results, karts, the map state), so the game's ranking list and minimap
 * markers only build sprites for a screen that is never drawn: ~9% of a race frame's guest code.
 * Kept running: the map's scroll and rotation (020B503C) and its state block (020B65F0), which the
 * radar uses, and the functions whose results their callers read (020BE9D4, 020C97C0, 020C8DBC).
 * Each replaced function falls back to the game's code when the switch is off. */
#include "rt.h"

int g_no_sub_ui;

#define SUB_UI(addr)                                                                                  \
    void HLE_SubUi_##addr(Cpu *c) {                                                                   \
        if (g_no_sub_ui) return;                                                                      \
        F_##addr(c);                                                                                  \
    }

SUB_UI(020BE2F4) /* ranking list: per-frame update and drawing (020BD7F8 below it) */
SUB_UI(020C7310) /* minimap markers, set 1 */
SUB_UI(020C7D8C) /* minimap markers */
SUB_UI(020C7FBC)
SUB_UI(020C80CC)
SUB_UI(020C82DC)
SUB_UI(020C8BDC)
SUB_UI(020CA074)

/* The ARM9 side of the sound system, per frame (0210823C: the sequence players, positioned emitters,
 * the BGM handle): nothing plays on the PSP yet (the ARM7's driver is answered, not run), so the
 * work produces nothing; off with g_no_sound_frame (PSP default, host MKDS_NO_SOUND_FRAME). ~10% of a
 * race frame's game code. It comes back with the native sound driver. */
int g_no_sound_frame;
void HLE_SoundFrame(Cpu *c) {
    if (g_no_sound_frame) return;
    F_0210823C(c);
}
