/* Native one-screen UI (docs/design/SPEC.md): the menus' "scene + panel" template and the game
 * state it reads (ui.c). */
#pragma once
#include "rt.h"
#include "bg_ge.h"

int ui_scene(void);        /* the game's current scene id (s16 at 0x021653BA): 1 menus, 2 race */
int ui_menu_screen(void);  /* the menus' current screen id, -1 outside the menus */
void ui_frame_begin(void); /* once per shown frame, before the list is built */
/* the menus on one screen; draw3d puts the DS 3D layer at a place. 0: not a menu, nothing drawn */
int ui_menu_draw(void (*draw3d)(const Place *));
/* 16:9 race: karts on the radar (after radar_draw), the column of places and the race time */
void ui_race_hud(float radar_cx, float radar_cy, float radar_r);
int ui_radar_mode(void);         /* 0 radar, 1 off (SELECT in the race) */
void ui_race_input(u32 buttons); /* the PSP buttons of this frame (SceCtrlData.Buttons) */
u32 ui_autopilot_keys(void);      /* mkds_autopilot: DS keys that drive a whole race (emulator runs) */
u32 ui_filter_keys(u32 ds_keys);   /* the DS keys of this frame, minus what the one-screen UI keeps from the game */
u32 ui_map_buttons(u32 buttons, int lx, int ly); /* the PSP buttons and stick as DS keys, per the player's settings */
void ui_race_post(void (*draw3d)(const Place *));
