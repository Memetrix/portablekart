/* Time, interrupts, timers and DMA.
 *
 * There is no cycle counting: guest time advances when the game waits (BIOS IntrWait/Halt) and a
 * little on each status-register poll. A wait with nothing pending jumps to the next event, which
 * is normally the next VBlank: one guest frame per VBlank wait, as on the DS when the game keeps up.
 */
#include <string.h>
#include "rt.h"
#include "gx.h"

#define CYCLES_PER_LINE 2130u        /* 33.514 MHz bus clock, 355 dots * 6 */
#define LINES 263u
#define CYCLES_PER_FRAME (CYCLES_PER_LINE * LINES)

u32 g_frame;
u64 g_time_2d, g_time_3d;  /* time spent in the 2D compositor / 3D rasterizer (us), for the frame stats */
u32 g_vcount;
int g_frame_open = 1;               /* in the drawing period of the current frame (vcount < 192) */
volatile u32 g_irq_pending;
static u64 g_cycles;                /* time of the start of the current line */
static u32 g_poll_cycles;           /* time spent polling inside the current line */

u64 time_cycles(void) { return g_cycles + g_poll_cycles; }

/* Testing every course with the one menu script (Grand Prix, Mushroom Cup): the first entry of the
 * game's cup table (8 cups x 4 course ids, 0x02154128 in AMCE) becomes g_course, so the Grand Prix
 * starts on that course instead of Figure-8 Circuit (20). Ids as in the MKDS research headers'
 * CourseId, e.g. 33 Waluigi Pinball, 29 Rainbow Road. */
u32 g_course;
int g_native_ab, g_native_off;
u32 g_nat_calls[2];
int g_hud_ab, g_hud_alt;

/* 16:9 race: the race cameras (pointers at 0x0217AC74 and 0x0217AC9C, set while a race scene is
 * loaded) hold their aspect ratio at +0x6C and the frustum built from it at +0x78 (top, bottom,
 * left, right); the projection, and so the game's own culling, comes from that frustum. A 4:3
 * frustum (right = top * 4/3) is widened to 480:272, and the aspect with it for when the game
 * rebuilds the frustum (a field-of-view change). */
int g_wide;
#define ASPECT_4_3 0x1555
#define ASPECT_WIDE 0x1C3C /* 480 / 272 in 20.12 */

static void game_patches(void) {
    if (g_course) wr32(0x02154128, g_course);
    if (g_wide) {
        static const u32 cams[2] = {0x0217AC74, 0x0217AC9C};
        for (int i = 0; i < 2; i++) {
            u32 cam = rd32(cams[i]);
            if ((cam >> 22) != (0x02000000u >> 22)) continue;
            if (rd32(cam + 0x6C) == ASPECT_4_3) wr32(cam + 0x6C, ASPECT_WIDE);
            s32 top = (s32)rd32(cam + 0x78), right = (s32)rd32(cam + 0x84);
            s32 r43 = (s32)(((s64)top * ASPECT_4_3) >> 12);
            if (top > 0 && right - r43 >= -2 && right - r43 <= 2) {
                s32 rw = (s32)(((s64)top * ASPECT_WIDE) >> 12);
                wr32(cam + 0x84, (u32)rw);
                wr32(cam + 0x80, (u32)-rw);
            }
        }
    }
}

void irq_raise(u32 bits) {
    IO32(0x214) |= bits;
    g_irq_pending = 1;
}

/* --- interrupt delivery ----------------------------------------------------------------------- */

#define IRQ_CHECK_FLAGS 0x027E3FF8u   /* DTCM: BIOS IntrWait flags, set by the SDK's handlers */
#define IRQ_HANDLER_PTR 0x027E3FFCu
#define IRQ_RET_MAGIC 0xFFFF0018u     /* BIOS IRQ return address */

u32 g_bank_sp[32], g_bank_lr[32], g_bank_spsr[32];

static int in_irq;

static void deliver(Cpu *c) {
    Cpu ic;
    memset(&ic, 0, sizeof ic);
    ic.cpsr = MODE_IRQ | 0x80 | (c->cpsr & 0x40);
    /* BIOS pushes r0-r3, r12, lr on the IRQ stack before calling the handler */
    ic.r[13] = g_bank_sp[MODE_IRQ & 31] - 24;
    ic.r[14] = IRQ_RET_MAGIC;
    cpu_set_stk(&ic);
    /* a handler that switches to system mode gets the interrupted thread's stack */
    u32 mode = c->cpsr & 31;
    int bank = mode == MODE_USR ? MODE_SYS : (int)mode;
    g_bank_sp[bank] = c->r[13];
    g_bank_lr[bank] = c->r[14];
    in_irq = 1;
    call_guest(&ic, rd32(IRQ_HANDLER_PTR));
    in_irq = 0;
}

/* level-triggered sources: the geometry FIFO is always empty here, so its IRQ condition holds
 * whenever an IRQ mode is selected in GXSTAT */
static void irq_levels(void) {
    u32 m = IO32(0x600) >> 30;
    if (m == 1 || m == 2) IO32(0x214) |= IRQ_GXFIFO;
}

void irq_poll(Cpu *c) {
    g_irq_pending = 0;
    if (in_irq) return;
    int any = 0;
    irq_levels();
    while ((IO32(0x208) & 1) && (IO32(0x210) & IO32(0x214)) && !(c->cpsr & 0x80)) {
        irq_levels();
        deliver(c);
        any = 1;
        irq_levels();
    }
    if (any) thread_irq_exit(c);
}

/* --- timers ------------------------------------------------------------------------------------ */

static u64 timer_start[4];   /* cycle at which the counter had value reload */
static u16 timer_reload[4];
static const u32 prescale_shift[4] = {0, 6, 8, 10};

static u32 timer_count(int t, u64 now) {
    u16 cnt = IO16(0x102 + 4 * t);
    if (!(cnt & 0x80)) return IO16(0x100 + 4 * t);
    if (cnt & 4 && t > 0) return IO16(0x100 + 4 * t); /* cascade: counted at overflows */
    u64 ticks = (now - timer_start[t]) >> prescale_shift[cnt & 3];
    u32 period = 0x10000u - timer_reload[t];
    return timer_reload[t] + (u32)(ticks % period);
}

static void timers_advance(u64 from, u64 to);
u32 timer_read(int t) {
    u64 now = time_cycles();
    g_poll_cycles += 64;
    timers_advance(now, now + 64); /* a timer passing its overflow during the read flags its IRQ then, as on the DS */
    return timer_count(t, time_cycles()) & 0xFFFF;
}

void timer_write_reload(int t, u32 v) { timer_reload[t] = (u16)v; }

void timer_write_cnt(int t, u32 v) {
    static u16 old[4];
    if ((v & 0x80) && !(old[t] & 0x80)) {
        timer_start[t] = time_cycles();
        IO16(0x100 + 4 * t) = timer_reload[t];
    }
    if (!(v & 0x80) && (old[t] & 0x80)) IO16(0x100 + 4 * t) = (u16)timer_count(t, time_cycles());
    old[t] = (u16)v;
}

/* overflow interrupts between two points in time */
static void timers_advance(u64 from, u64 to) {
    u32 overflows[4] = {0};
    for (int t = 0; t < 4; t++) {
        u16 cnt = IO16(0x102 + 4 * t);
        if (!(cnt & 0x80)) continue;
        if (cnt & 4 && t > 0) {
            if (!overflows[t - 1]) continue;
            u32 v = IO16(0x100 + 4 * t) + overflows[t - 1];
            overflows[t] = v >> 16;
            IO16(0x100 + 4 * t) = (u16)v;
        } else {
            u32 period = (0x10000u - timer_reload[t]) << prescale_shift[cnt & 3];
            u64 a = (from - timer_start[t]) / period, b = (to - timer_start[t]) / period;
            overflows[t] = (u32)(b - a);
        }
        if (overflows[t] && (cnt & 0x40)) irq_raise(IRQ_TIMER0 << t);
    }
}

/* A wait with nothing pending runs to the next timer interrupt when one comes before the next VBlank:
 * the SDK's alarms (OS_Sleep: the loader thread sleeps 2 ms between jobs) end on time, within the
 * frame, as on the DS. Waking only at VBlanks left the menus' loader queue busy for frames, and the
 * driver screen's model job was refused (CHANGE DRIVER: the select scene drawn with models never read).
 * Races keep the old timing (scene 2 below). */
u32 g_timer_which, g_timer_wake_by[4];
u32 g_timer_wakes; /* (waits ended by a timer before the VBlank, for the stats) */
static int advance_to_timer(void) {
    /* (not in a race: its alarm fires about 8 times a frame for a thread polling every 2 ms, which
     * the race does not need; there the alarms keep ending at the VBlank, at no cost) */
    if ((s16)rd16(0x021653BAu) == 2) return 0;
    u64 now = time_cycles(), next_vb = (u64)g_frame * CYCLES_PER_FRAME + 192u * CYCLES_PER_LINE, best = ~(u64)0;
    for (int t = 0; t < 4; t++) {
        u16 cnt = IO16(0x102 + 4 * t);
        if (!(cnt & 0x80) || !(cnt & 0x40) || (t > 0 && (cnt & 4))) continue;
        if (!(IO32(0x210) & (IRQ_TIMER0 << t))) continue;
        u64 period = (u64)(0x10000u - timer_reload[t]) << prescale_shift[cnt & 3];
        u64 ev = timer_start[t] + ((now - timer_start[t]) / period + 1) * period;
        if (ev < best) best = ev, g_timer_which = t;
    }
    if (best >= next_vb || best <= now) return 0;
    g_timer_wakes++, g_timer_wake_by[g_timer_which]++;
    timers_advance(now, best);
    g_poll_cycles += (u32)(best - now);
    return 1;
}

/* --- DMA --------------------------------------------------------------------------------------- */

static void dma_run(int ch) {
    u32 base = 0xB0 + 12 * ch;
    u32 cnt = IO32(base + 8);
    u32 src = IO32(base), dst = IO32(base + 4);
    u32 n = cnt & 0x1FFFFF;
    if (n == 0) n = 0x200000;
    int word = (cnt >> 26) & 1;
    u32 step = word ? 4 : 2;
    int dctl = (cnt >> 21) & 3, sctl = (cnt >> 23) & 3;
    int mode = (cnt >> 27) & 7;
    s32 ds = dctl == 0 || dctl == 3 ? (s32)step : dctl == 1 ? -(s32)step : 0;
    s32 ss = sctl == 0 ? (s32)step : sctl == 1 ? -(s32)step : 0;
    if (mode == 7) {
        /* geometry FIFO: the whole block goes to the GX command decoder, page by page */
        if (ss == 4 && src >= 0x02000000u && src + 4 * n <= 0x027E0000u) {
            /* the whole list in main RAM (contiguous on the host): one block, cacheable */
            gx_fifo_dl(src, (const u32 *)&g_main[src & 0x3FFFFC], n);
            src += 4 * n;
        } else if (ss == 4) {
            u32 left = n;
            while (left) {
                u8 *p = g_pages[src >> PAGE_SHIFT];
                u32 in_page = (0x4000u - (src & PAGE_MASK)) >> 2;
                u32 k = left < in_page ? left : in_page;
                if (p) gx_fifo_block((const u32 *)(p + (src & (PAGE_MASK & ~3u))), k);
                else for (u32 i = 0; i < k; i++) gx_fifo_write(rd32(src + 4 * i));
                src += 4 * k;
                left -= k;
            }
        } else {
            for (u32 i = 0; i < n; i++, src += ss) gx_fifo_write(rd32(src));
        }
    } else if (word && ss == 4 && ds == 4) {
        /* plain copy: memcpy between mapped pages, the slow path for I/O */
        u32 left = n * 4;
        while (left) {
            u8 *ps = g_pages[src >> PAGE_SHIFT], *pd = g_pages[dst >> PAGE_SHIFT];
            u32 cs = 0x4000u - (src & PAGE_MASK), cd = 0x4000u - (dst & PAGE_MASK);
            u32 k = left < cs ? left : cs;
            if (cd < k) k = cd;
            if (ps && pd) memmove(pd + (dst & PAGE_MASK), ps + (src & PAGE_MASK), k);
            else for (u32 i = 0; i < k; i += 4) wr32(dst + i, rd32(src + i));
            src += k;
            dst += k;
            left -= k;
        }
    } else if (word && ss == 0 && ds == 4 && src - 0x040000E0u < 0x10u && !(dst & 3) && (dst >> 24) == 2 &&
               n <= (0x03000000u - dst) >> 2) {
        /* a fill from a DMA fill register (MI_DmaFill32, 0214CC04 -> 01FFFE2C; the race frame clears two
         * buffers this way, 394 words, more than half of the frame's generic I/O accesses): reading the
         * register has no effect and the stores do not reach it, so its value is read once and stored page
         * by page instead of an I/O read through the register-saving stub and a page lookup per word */
        const u32 v = IO32(src);
        u32 left = n * 4;
        while (left) {
            u8 *pd = g_pages[dst >> PAGE_SHIFT];
            u32 k = 0x4000u - (dst & PAGE_MASK);
            if (left < k) k = left;
            if (pd) {
                u32 *q = (u32 *)(pd + (dst & PAGE_MASK));
                for (u32 i = 0; i < k; i += 4) *q++ = v;
            } else {
                for (u32 i = 0; i < k; i += 4) wr32(dst + i, v);
            }
            dst += k;
            left -= k;
        }
    } else if (word) {
        for (u32 i = 0; i < n; i++, src += ss, dst += ds) wr32(dst, rd32(src));
    } else {
        for (u32 i = 0; i < n; i++, src += ss, dst += ds) wr16(dst, rd16(src));
    }
    IO32(base) = src;
    if (dctl != 3) IO32(base + 4) = dst;
    if (!(cnt & (1u << 25)) || mode == 0 || mode == 7) IO32(base + 8) = cnt & ~0x80000000u;
    if (cnt & (1u << 30)) irq_raise(IRQ_DMA0 << ch);
}

void dma_write_cnt(int ch) {
    u32 cnt = IO32(0xB0 + 12 * ch + 8);
    if (!(cnt & 0x80000000u)) return;
    int mode = (cnt >> 27) & 7;
    if (mode == 0 || mode == 7) dma_run(ch);
    else if (mode == 5) card_dma_armed(ch);
    else if (mode != 1 && mode != 2) plat_log("dma%d: start mode %d not handled (cnt %08X)\n", ch, mode, cnt);
}

/* Runs the channels waiting for an event (1 = VBlank, 2 = HBlank, 5 = card). */
void dma_event(int mode) {
    for (int ch = 0; ch < 4; ch++) {
        u32 cnt = IO32(0xB0 + 12 * ch + 8);
        if ((cnt & 0x80000000u) && ((cnt >> 27) & 7) == (u32)mode) dma_run(ch);
    }
}

/* --- frames ------------------------------------------------------------------------------------ */

static void line_event(u32 line) {
    u16 stat = IO16(0x004);
    u32 match = ((stat >> 8) & 0xFF) | ((stat & 0x80) << 1);
    if ((stat & 0x20) && line == match) irq_raise(IRQ_VCOUNT);
}

/* Advances to the next VBlank (or, inside VBlank already, to the next frame's VBlank). */
static void advance_to_vblank(void) {
    u64 from = time_cycles();
    if (!g_frame_open) {
        /* finish the blanking period and start a new frame */
        for (u32 l = g_vcount + 1; l < LINES; l++) line_event(l);
        g_vcount = 0;
        g_frame_open = 1;
        line_event(0);
    }
    for (u32 l = g_vcount + 1; l <= 192; l++) line_event(l);
    g_cycles = (u64)g_frame * CYCLES_PER_FRAME + 192u * CYCLES_PER_LINE;
    g_poll_cycles = 0;
    g_vcount = 192;
    g_frame_open = 0;
    timers_advance(from, time_cycles());
    game_patches();
    gx_flush(); /* the frame's 3D work, if no SWAP_BUFFERS through the command port ran it already */
    if (IO16(0x004) & 8) irq_raise(IRQ_VBLANK);
    dma_event(1);
    arm7_vblank();
    /* this frame's picture: 2D state as of now, 3D from the list swapped at the previous VBlank;
     * then the list swapped this frame is rendered for the next one (the DS renders a frame late) */
    plat_vblank();
    u64 t0 = plat_time_us();
    u32 prof_prev = 0;
#ifdef RT_PROFILE
    prof_prev = g_prof_fn;
    g_prof_fn = PROF_2D;
#endif
    gpu2d_render();
#ifdef RT_PROFILE
    g_prof_fn = PROF_PRESENT;
#endif
    u64 t1 = plat_time_us();
    g_time_2d += t1 - t0;
    plat_frame();
    u64 t2 = plat_time_us();
    gx_vblank();
    gx_tick(); /* (caches let go at scene changes, 3D frames or not) */
    g_time_3d += plat_time_us() - t2;
#ifdef RT_PROFILE
    g_prof_fn = prof_prev;
#endif
    (void)prof_prev;
    g_frame++;
}

/* BIOS IntrWait: returns once one of `mask` was flagged by an interrupt handler. */
void frame_wait(Cpu *c, u32 mask) {
    PROF_SCOPE(PROF_WAIT);
    u32 saved_cpsr = c->cpsr;
    c->cpsr &= ~0x80u; /* the BIOS waits with interrupts enabled */
    for (;;) {
        irq_poll(c);
        u32 f = rd32(IRQ_CHECK_FLAGS);
        if (f & mask) {
            wr32(IRQ_CHECK_FLAGS, f & ~mask);
            break;
        }
        if (!(IO32(0x210) & IO32(0x214)) || !(IO32(0x208) & 1))
            if (!advance_to_timer()) advance_to_vblank();
    }
    c->cpsr = saved_cpsr;
    PROF_END();
}

/* BIOS Halt: returns after the next interrupt. */
void frame_halt(Cpu *c) {
    if (!(IO32(0x210) & IO32(0x214)) && !advance_to_timer()) advance_to_vblank();
    u32 saved = c->cpsr;
    c->cpsr &= ~0x80u;
    irq_poll(c);
    c->cpsr = saved;
}
