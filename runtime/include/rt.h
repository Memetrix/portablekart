/* Runtime internals shared by the host and PSP builds. */
#pragma once
#include "recomp.h"

#define VRAM_TOTAL 0xA4000

extern u8 g_itcm[32 << 10];
extern u8 g_wram[32 << 10];
extern u8 g_pal[16 << 10];
extern u8 g_oam[16 << 10];
extern u8 g_vram[VRAM_TOTAL];
extern const u32 g_vram_bank_off[9];
extern const u32 g_vram_bank_size[9];
extern u8 g_io[0x2000] __attribute__((aligned(16)));

#define IO16(a) (*(u16 *)&g_io[(a) & 0x1FFE])
#define IO32(a) (*(u32 *)&g_io[(a) & 0x1FFC])
#define MAIN32(a) (*(u32 *)&g_main[(a) & 0x3FFFFC])
#define MAIN16(a) (*(u16 *)&g_main[(a) & 0x3FFFFE])

void mem_init(void);
extern int g_low_mem;            /* a PSP-1000: 24 MB for everything (pool.c) */
void *big_alloc(u32 size);       /* a buffer kept for the whole run, 64-byte aligned, zeroed */
void big_report(void);
void mem_map_vram(void);

/* Interrupts (bits of IE/IF) */
enum {
    IRQ_VBLANK = 1 << 0, IRQ_HBLANK = 1 << 1, IRQ_VCOUNT = 1 << 2, IRQ_TIMER0 = 1 << 3,
    IRQ_DMA0 = 1 << 8, IRQ_KEYPAD = 1 << 12, IRQ_IPCSYNC = 1 << 16, IRQ_FIFO_SEND = 1 << 17,
    IRQ_FIFO_RECV = 1 << 18, IRQ_CARD = 1 << 19, IRQ_GXFIFO = 1 << 21,
};
void irq_raise(u32 bits);
void irq_poll(Cpu *c);                 /* delivers pending enabled IRQs if the CPU allows them */
extern volatile u32 g_irq_pending;     /* nonzero when IE & IF may have something to deliver */

/* Time: the frame clock advances only at waits (VBlank), see frame.c */
extern u32 g_frame;
extern u32 g_vcount;
void frame_wait(Cpu *c, u32 irq_mask);  /* run until one of irq_mask was delivered */
u64 time_cycles(void);                  /* ARM9 bus clock (33.5 MHz) ticks since boot */
extern u32 g_course;
extern int g_native_ab, g_native_off;
extern u32 g_nat_calls[2]; /* Terrain/KartTilt calls as natives, as the game's code (profile A/B) */
extern int g_hud_ab, g_hud_alt; /* profile A/B: mkds_hud_ab rotates g_hud_alt (the HUD's alternative, ui code) by stats window */ /* profile A/B: mkds_native_ab turns the newest natives off every other stats window */                    /* nonzero: the Grand Prix's first race is on this course */
extern int g_g3d;                       /* models: 0 the game's own walk, 1 native (g3d.c), 2 both compared */
void g3d_report(void);
extern int g_wide;                      /* race cameras at 16:9 (the PSP draws the race full screen) */

/* I/O blocks */
void dma_write_cnt(int ch);
void dma_event(int mode);
void ipc_write_sync(u32 v);
void ipc_write_fifocnt(u32 v);
void ipc_send(u32 v);
u32 ipc_recv(void);
void arm7_init(void);
void arm7_vblank(void);
void card_write_ctrl(u32 v);
u32 card_read_data(void);
void math_div(void);
void math_sqrt(void);
u32 timer_read(int t);
void timer_write_cnt(int t, u32 v);

/* 3D */
void gx_init(void);
void gx_fifo_write(u32 v);
void gx_fifo_block(const u32 *w, u32 n);
void gx_fifo_dl(u32 addr, const u32 *w, u32 n);
/* the 3D work recorded so far, run now (gx.c: deferred processing; g_gx_defer = 0 turns it off) */
void gx_flush(void);
extern int g_gx_defer;
/* a model's shape: owner (its NrModel) vouches for the words, checked once instead of at every draw */
void gx_fifo_dl_owned(u32 addr, const u32 *w, u32 n, const void *owner);
void gx_packed(u32 cmds, const u32 *p, u32 n);
void gx_cmd_write(u32 addr, u32 v);
u32 gx_read(u32 addr);
void gx_vblank(void);

/* Platform (host or PSP) */
void plat_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
u32 plat_keys(void);              /* DS KEYINPUT bits, 1 = pressed: A B Sel St R L U D R L X Y */
int plat_rom_read(u32 off, void *dst, u32 len);
/* optional: rewrite the firmware user settings (0x70 bytes, DS layout) from the console's own
 * profile; absent on the host, which keeps the reference emulator's profile for comparisons */
#ifdef __APPLE__
void plat_user_profile(u8 *settings) __attribute__((weak_import)); /* (Mach-O: an undefined weak reference) */
#else
void plat_user_profile(u8 *settings) __attribute__((weak));
#endif
void plat_frame(void);
void plat_vblank(void);          /* VBlank, before the 2D engines draw: the previous picture is done */
void plat_save_load(u8 *buf, u32 size);   /* fills buf from the save file if there is one */
void plat_clock(u32 *year, u32 *month, u32 *day, u32 *dow, u32 *hour, u32 *min, u32 *sec);            /* end of a guest frame: present, pace */
void plat_fatal(const char *msg) __attribute__((noreturn));

/* Boot */
extern Cpu g_cpu;
void boot_run(void);
extern u8 g_rom_header[0x200];

/* misc entry points between runtime files */
extern int g_frame_open;
u32 ipc_fifocnt_read(void);
u32 card_ctrl_read(void);
void card_write_data(u32 v);
void card_dma_armed(int ch);
void timer_write_reload(int t, u32 v);
void gx_reg_write(u32 addr, u32 v, u32 size);
void frame_halt(Cpu *c);
/* the function at guest address a (bit 0 of the result's addr: it has the native convention), or NULL */
const FuncEntry *lookup(u32 a);

/* Coroutines (one runs at a time), provided by the platform */
typedef struct PlatCo PlatCo;
PlatCo *plat_co_self(void);
PlatCo *plat_co_create(void (*fn)(void *), void *arg);
void plat_co_switch(PlatCo *from, PlatCo *to);
void plat_co_destroy(PlatCo *co);       /* a coroutine that is waiting and never runs again */
void thread_irq_exit(Cpu *c);
void mwatch_init(void);
void gpu2d_render(void);
extern u16 g_screen[2][192][256];
extern u16 g_screen_back[192][256];
extern int g_2d_back_flat;
u64 plat_time_us(void);
extern u64 g_time_2d, g_time_3d;
extern int g_2d_overlay;

/* profiler (RT_PROFILE builds) */
enum { PROF_GX = 0x10, PROF_DIV, PROF_WAIT, PROF_PRESENT, PROF_2D, PROF_IO, PROF_DISPATCH, PROF_GX_VTX, PROF_GX_POLY,
       PROF_GX_LIGHT, PROF_GX_MTX, PROF_GX_CLIP, PROF_R3D_BATCH, PROF_R3D_CPU, PROF_R3D_TEX, PROF_R3D, PROF_OBJ, PROF_G3D,
       PROF_GX_DL, PROF_GX_FIFO };
void prof_sample(void);
void prof_report(void);
#ifdef RT_PROFILE
#define PROF_SCOPE(id) const u32 prof_saved_ = g_prof_fn; g_prof_fn = (id)
#define PROF_END() (g_prof_fn = prof_saved_)
#else
#define PROF_SCOPE(id) ((void)0)
#define PROF_END() ((void)0)
#endif
extern int g_2d_obj_only;
