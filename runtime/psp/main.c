/* PSP platform: entry point, files, input, coroutines on kernel threads, frame presentation and
 * timing. The game folder holds the player's own image as mkds.nds next to the EBOOT; the log
 * (mkds.log) and the save (mkds.sav) are written there too. */
#include <pspkernel.h>
#include <pspaudio.h>
#include <pspsdk.h>
#include <psppower.h>
#include <pspctrl.h>
#include <pspdisplay.h>
#include <pspge.h>
#include <pspgu.h>
#include <psprtc.h>
#include <psputils.h>
#include <pspdebug.h>
#include <pspintrman.h>
#include <setjmp.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "rt.h"
#include "snd.h"
#include "r3d_ge.h"
#include "obj_ge.h"
#include "radar.h"
#include "bg_ge.h"
#include "gpu2d.h"
#include "gx.h"
#include "ui.h"

PSP_MODULE_INFO("MKDS", PSP_MODULE_USER, 1, 0);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU);
PSP_MAIN_THREAD_STACK_SIZE_KB(384);
/* texture and display-list caches live on the heap; thread stacks come from what is left
 * (with MEMSIZE=1 the later models give the program all of their 64 MB) */
/* The heap: the C library's own _sbrk takes a fixed size or all but a fixed rest; this one looks at what there
 * is. On a PSP-1000 (some 9 MB left beside the program) the system keeps 2 MB; the later models have 36 and more,
 * and there it keeps 12: threads, the network's modules and the system's dialogs live outside the heap.
 * (Called first by the C library before main: it cannot wait for a constructor.) */
static u32 heap_kb;
extern SceUID __psp_heap_blockid; /* (the C library gives it back at exit) */
void *_sbrk(ptrdiff_t n) {
    static char *base, *top, *at;
    if (!base) {
        u32 room = sceKernelMaxFreeMemSize();
        room -= room > (24u << 20) ? 12u << 20 : 2u << 20;
        SceUID id = sceKernelAllocPartitionMemory(PSP_MEMORY_PARTITION_USER, "heap", PSP_SMEM_Low, room, 0);
        if (id < 0) return (void *)-1;
        __psp_heap_blockid = id;
        base = at = sceKernelGetBlockHeadAddr(id), top = base + room, heap_kb = room >> 10;
    }
    if (n > top - at || n < base - at) return (void *)-1;
    char *was = at;
    at += n;
    return was;
}
static void heap_size(void) {
    free(malloc(1024)); /* (the heap is there from here on) */
    g_low_mem = heap_kb < 14 * 1024;
}

static char game_dir[256] = "ms0:/PSP/GAME/MKDS";
const char *plat_game_dir(void) { return game_dir; }
static int game_file(const char *name); /* is it in the game folder (listed once at boot) */
#ifdef RT_PROFILE
static void eftest(const char *stage); /* the internal storage's read test, stage by stage (profile build, mkds_eftest) */
#elif defined(BOOT_STAGES)
/* make psp PSP_EXTRA='-DRT_TRUST_SITES -DBOOT_STAGES', for a console that stops while loading: each step of the
 * boot named on the screen as it begins, so the last line says where (a log would need the storage) */
static void eftest(const char *stage) {
    static int row = 20;
    if (stage[0] < '4') return; /* (no screen yet) */
    pspDebugScreenSetXY(3, row++);
    pspDebugScreenPrintf("%s", stage);
}
#else
#define eftest(stage) ((void)0)
#endif
static char log_path[300];
static int log_fresh = 1;
static SceUID rom_fd = -1;
/* sleep closes every Memory Stick handle: the power callback counts completed resumes and a handle
 * opened before the last one is reopened */
static volatile int resumes;
static int rom_resumes;
static volatile int boot_spin_on = 1, boot_spin_running; /* the boot screen's spinner */
static volatile int stall_dots_off; /* a stop or crash screen owns the display: no loading dots */
static volatile int rom_reading; /* an image read is in progress (the watchdog knows the slow ones) */
static SceUID main_thid;
static volatile u32 wd_frames; /* frames shown (plat_frame), for the watchdog */

/* --- log: kept in memory and written to mkds.log once, at exit or on a fatal error. On the PSP Go a
 * write to the internal memory sometimes takes ~30 s, and every other file access (the image's reads
 * while loading) queues behind it: runs 8 and 9 froze for 20-30 s several times, from the log's
 * per-second writes, synchronous or in a thread. What it keeps: LOG_HEAD and LOG_TAIL below. ---- */

/* The session's first LOG_HEAD bytes stay (boot, the image, the first menus: what a crash report
 * needs most), the rest is a ring of the latest LOG_TAIL bytes; the file gets the head, a note of what
 * fell out between, then the tail from its first whole line. (Trial 1's 40-minute session lost its
 * first 1.4 MB.) */
#define LOG_HEAD (48 * 1024)
#define LOG_TAIL (80 * 1024)
static char log_hbuf[LOG_HEAD], log_ring[LOG_TAIL];
static u32 log_head, log_written; /* free-running byte counts: added / already in the file */

static void log_file_write(const char *buf, int n) {
    if (!log_path[0]) snprintf(log_path, sizeof log_path, "%s/mkds.log", game_dir);
    if (log_fresh) { /* the last two sessions' logs stay: mkds_1.log, mkds_2.log */
        char one[300], two[300];
        snprintf(one, sizeof one, "%s/mkds_1.log", game_dir), snprintf(two, sizeof two, "%s/mkds_2.log", game_dir);
        sceIoRemove(two), sceIoRename(one, two), sceIoRename(log_path, one);
    }
    SceUID fd = sceIoOpen(log_path, PSP_O_WRONLY | PSP_O_CREAT | (log_fresh ? PSP_O_TRUNC : PSP_O_APPEND), 0777);
    log_fresh = 0;
    if (fd >= 0) {
        sceIoWrite(fd, buf, n);
        sceIoClose(fd);
    }
}

/* everything not yet in the file, in one write (exit, HOME, fatal error) */
static void log_flush(void) {
    u32 h = log_head, t = log_written; /* (what comes while this writes waits for the next time) */
    if (t < h && t < LOG_HEAD) {
        u32 e = h < LOG_HEAD ? h : LOG_HEAD;
        log_file_write(log_hbuf + t, (int)(e - t));
        t = e;
    }
    if (t < h) {
        u32 a = h - t > LOG_TAIL ? h - LOG_TAIL : t; /* the oldest byte the ring still has */
        if (a > t) { /* fell out: from the tail's first whole line on */
            char note[128];
            while (a < h && log_ring[(a - LOG_HEAD) % LOG_TAIL] != '\n') a++;
            if (a < h) a++;
            log_file_write(note, snprintf(note, sizeof note, "\n(log: %u bytes between here and the next line did not fit in memory)\n", a - t));
        }
        while (a < h) {
            u32 o = (a - LOG_HEAD) % LOG_TAIL, n = h - a < LOG_TAIL - o ? h - a : LOG_TAIL - o;
            log_file_write(log_ring + o, (int)n);
            a += n;
        }
    }
    log_written = h;
}
void plat_log_flush(void) { log_flush(); } /* (audio.c: the ME probe writes its line before a step that may hang) */

static void log_put(const char *buf, int n) {
    unsigned intr = sceKernelCpuSuspendIntr();
    u32 h = log_head;
    for (int i = 0; i < n; i++, h++) {
        if (h < LOG_HEAD) log_hbuf[h] = buf[i];
        else log_ring[(h - LOG_HEAD) % LOG_TAIL] = buf[i];
    }
    log_head = h;
    sceKernelCpuResumeIntr(intr);
}

void plat_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
#ifdef UI_MONKEY /* a long walk's log: without the per-second reports */
    if (g_frame > 600 && (buf[0] == ' ' || !strncmp(buf, "frame", 5) || !strncmp(buf, "snd", 3) || !strncmp(buf, "game", 4) || !strncmp(buf, "image", 5) || !strncmp(buf, "scene", 5) || !strncmp(buf, "heap at", 7) || !strncmp(buf, "gx", 2) || !strncmp(buf, "ipc", 3))) return;
#endif
    if (n > (int)sizeof buf - 1) n = sizeof buf - 1;
    log_put(buf, n);
}

void plat_fatal(const char *msg) {
    stall_dots_off = 1;
    plat_log("FATAL at frame %u: %s\n", g_frame, msg);
    log_flush();
    pspDebugScreenInit();
    pspDebugScreenSetXY(2, 2);
    pspDebugScreenPrintf("PortableKart stopped\n\n  frame %u: %s\n\n  see mkds.log", g_frame, msg);
    for (;;) sceKernelSleepThread();
}

/* a problem the player can fix (the game image): a plain screen in their words, then HOME quits */
static void user_stop(const char *title, const char *l1, const char *l2, const char *l3) {
    plat_log("stopped: %s / %s %s %s\n", title, l1, l2 ? l2 : "", l3 ? l3 : "");
    boot_spin_on = 0, stall_dots_off = 1;
    while (boot_spin_running) sceKernelDelayThread(10 * 1000);
    log_flush();
    pspDebugScreenInit();
    pspDebugScreenSetBackColor(0xFF000000u);
    pspDebugScreenSetTextColor(0xFFFFFFFFu);
    pspDebugScreenClear();
    pspDebugScreenSetXY(3, 12);
    pspDebugScreenPrintf("%s\n\n", title);
    const char *ls[3] = {l1, l2, l3};
    for (int i = 0; i < 3; i++)
        if (ls[i]) pspDebugScreenPrintf("   %s\n", ls[i]);
    pspDebugScreenPrintf("\n   Press HOME to quit.");
    for (;;) sceKernelSleepThread();
}

/* --- crash catch: crash.prx (runtime/psp/crash, a kernel module in every build) sends a CPU fault in
 * one of our threads (an unaligned load, a bad pointer: what PPSSPP lets through) to crash_entry on
 * its own stack, with the registers at the fault in crash_regs. The log lives in memory until exit,
 * so without this a crash on the console leaves nothing: now the fault and everything before it
 * reach mkds.log, and the screen says so until HOME. ------------------------------------------- */

extern int crash_catch(u32 *regs, void *pc, void *sp);
/* 0 busy, 1-31 the GPRs, 32 lo, 33 hi, 34 EPC, 35 Cause, 36 BadVAddr, 37 Status (crash_exc.S) */
static u32 crash_regs[40] __attribute__((aligned(64)));
static u8 crash_stack[16 << 10] __attribute__((aligned(64)));
static jmp_buf crash_jb;
static volatile int crash_selftest;

static void crash_entry(void) {
    RAM_BIAS_INIT();
    if (crash_selftest) {
        crash_selftest = 0;
        longjmp(crash_jb, 1);
    }
    stall_dots_off = 1;
    static const char *const what[16] = {"interrupt", "TLB", "TLB", "TLB", "bad or unaligned load address",
                                         "bad or unaligned store address", "bus error on fetch", "bus error on data",
                                         "syscall", "break", "reserved instruction", "coprocessor unusable",
                                         "overflow", "trap", "?", "floating point"};
    static const char *const reg[32] = {"zr", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2",
                                        "t3", "t4", "t5", "t6", "t7", "s0", "s1", "s2", "s3", "s4", "s5",
                                        "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
    u32 r[40];
    memcpy(r, crash_regs, sizeof r);
    r[0] = 0; /* (the busy word) */
    u32 code = (r[35] >> 2) & 31;
    SceKernelThreadInfo th;
    memset(&th, 0, sizeof th);
    th.size = sizeof th;
    sceKernelReferThreadStatus(sceKernelGetThreadId(), &th);
    plat_log("CRASH at frame %u in thread %s: %s (exception %u) at pc %08X%s, address %08X, ra %08X, sp %08X\n",
             g_frame, th.name, code < 16 ? what[code] : "?", code, r[34], (r[35] & 0x80000000u) ? " (delay slot)" : "",
             r[36], r[31], r[29]);
    for (int i = 0; i < 32; i += 8)
        plat_log("   %s %08X %s %08X %s %08X %s %08X %s %08X %s %08X %s %08X %s %08X\n", reg[i], r[i], reg[i + 1],
                 r[i + 1], reg[i + 2], r[i + 2], reg[i + 3], r[i + 3], reg[i + 4], r[i + 4], reg[i + 5], r[i + 5],
                 reg[i + 6], r[i + 6], reg[i + 7], r[i + 7]);
#ifdef RT_PROFILE
    plat_log("   guest function %08X\n", g_prof_fn);
#endif
    log_flush();
    pspDebugScreenInit();
    pspDebugScreenSetXY(2, 2);
    pspDebugScreenPrintf("PortableKart stopped: %s at %08X (frame %u)\n\n  The log is in mkds.log.\n"
                         "  Press HOME to quit.", code < 16 ? what[code] : "?", r[34], g_frame);
    for (;;) sceKernelSleepThread();
}

static void crash_start(void) {
    if (!game_file("crash.prx")) return;
    char path[300];
    snprintf(path, sizeof path, "%s/crash.prx", game_dir);
    SceUID m = pspSdkLoadStartModule(path, PSP_MEMORY_PARTITION_KERNEL);
    if (m < 0) {
        plat_log("crash catch: loading %s: %08X\n", path, (u32)m);
        return;
    }
    int ret = crash_catch(crash_regs, (void *)crash_entry, crash_stack + sizeof crash_stack);
    plat_log("crash catch: %s (%08X)\n", ret >= 0 ? "on" : "not on", (u32)ret);
    if (ret < 0 || !game_file("mkds_crash_test")) return;
    /* mkds_crash_test: an unaligned word load at boot, caught and back here */
    crash_selftest = 1;
    if (!setjmp(crash_jb)) {
        volatile u32 *p = (volatile u32 *)(void *)(crash_stack + 1);
        u32 v = *p;
        crash_selftest = 0;
        plat_log("crash catch: test load did not fault (an emulator): %08X\n", v);
    } else {
        plat_log("crash catch: test passed, the fault at pc %08X (address %08X) came back to the game\n", crash_regs[34],
                 crash_regs[36]);
    }
    crash_regs[0] = 0; /* armed again */
}

/* --- files ----------------------------------------------------------------------------------------- */

static char rom_path[300]; /* the image file that opened */
static SceUID rom_open(void) {
    char path[300];
    SceUID fd = -1;
    /* a game run from the PSP Go's internal storage reads the image from the memory card when one is
     * there: some reads of ef0 wait exactly 30 s (a driver timeout; RC1 run, 4 such reads) */
    if (!strncmp(game_dir, "ef0:", 4)) {
        snprintf(path, sizeof path, "ms0:%s/mkds.nds", game_dir + 4);
        fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        static int told;
        if (!told++) plat_log("image: %s %s\n", path, fd >= 0 ? "(memory card)" : "not on the memory card");
    }
#ifdef RT_PROFILE
    if (fd < 0 && !strncmp(game_dir, "ef0:", 4)) { /* the profile build shares the main one's image: the card's copy first, for
                                                    * the same reason (Go run of 26.11: three 30 s reads of ef0's in one session) */
        fd = sceIoOpen("ms0:/PSP/GAME/MKDS/mkds.nds", PSP_O_RDONLY, 0);
        if (fd >= 0) strcpy(path, "ms0:/PSP/GAME/MKDS/mkds.nds");
        static int told2;
        if (!told2++) plat_log("image: ms0:/PSP/GAME/MKDS/mkds.nds %s\n", fd >= 0 ? "(memory card, the main icon's)" : "not on the memory card");
    }
#endif
    if (fd < 0) {
        snprintf(path, sizeof path, "%s/mkds.nds", game_dir);
        fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    }
#ifdef RT_PROFILE
    if (fd < 0) { /* the profile build next to the main one shares its image (the game itself never
                   * borrows another folder's: a renamed folder without one says so) */
        snprintf(path, sizeof path, "%s/../MKDS/mkds.nds", game_dir);
        fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    }
#endif
    if (fd >= 0) snprintf(rom_path, sizeof rom_path, "%s", path);
    return fd;
}

/* bytes read from the image at off (fewer at its end), -1 if the storage keeps failing; reopens the
 * image after the console slept (sleep closes every handle). A read that fails once the image has
 * been open is retried for 10 s: on waking, the game's thread can run before the power callback has
 * counted the resume, while the storage is still coming back. */
static int rom_opened;
static int rom_pread(u32 off, void *dst, u32 len) {
    {
        static int tested;
        if (!tested++) eftest("9 the game's thread, before its first read");
        else if (tested == 40) eftest("10 the game's thread, at its 40th read");
    }
#ifdef RT_PROFILE
    /* mkds_pairtest (profile build): every image read is made twice, by the game's way (A: the handle kept
     * open since boot, into the caller's memory; below) and by a fresh one (B: the file opened, its first
     * 64 KB read into a small buffer of our own, closed), in turn first. The Go run of 26.11: ten fresh
     * reads of this kind never waited, the game's own waited 30 s twice right after them. Which of the
     * two waits, and does it follow the way or the turn? */
    static int pair_on = -1, pair_n;
    static u32 pair_last_end, pair_pos; /* (pair_pos: where the kept handle stands, the end of its last read) */
    u32 pair_from = pair_pos;
    if (pair_on < 0) pair_on = game_file("mkds_pairtest");
    u32 pair_b = 0, pair_gap = sceKernelGetSystemTimeLow() - pair_last_end;
    int pair_first_b = pair_on && rom_path[0] && ((++pair_n >> 1) & 1); /* (reads 4 and 10, the two that waited: one each way) */
    for (int turn = 0; pair_on && rom_path[0] && turn < 1; turn++) {
        if (!pair_first_b) break; /* (B second: after the game's read, at the end of this function's first pass) */
        static u8 bounce[0x10000] __attribute__((aligned(64)));
        u32 b0 = sceKernelGetSystemTimeLow();
        SceUID f2 = sceIoOpen(rom_path, PSP_O_RDONLY, 0);
        if (f2 >= 0) {
            sceIoLseek32(f2, (int)off, PSP_SEEK_SET);
            sceIoRead(f2, bounce, len < sizeof bounce ? len : sizeof bounce);
            sceIoClose(f2);
        }
        pair_b = sceKernelGetSystemTimeLow() - b0;
    }
    u32 pair_a0 = sceKernelGetSystemTimeLow();
#endif
    for (int attempt = 0; attempt < 100; attempt++) {
        if (attempt) sceKernelDelayThread(100 * 1000);
        if (rom_fd >= 0 && rom_resumes != resumes) {
            sceIoClose(rom_fd);
            rom_fd = -1;
        }
        if (rom_fd < 0) {
            rom_resumes = resumes;
            if ((rom_fd = rom_open()) < 0) {
                if (!rom_opened) plat_fatal("mkds.nds not found next to the EBOOT (copy your Mario Kart DS (USA) image)");
                if (attempt % 10 == 0) plat_log("image: reopen failed (%08X) at frame %u, resumes %d; retrying\n", rom_fd, g_frame, resumes);
                continue;
            }
            if (rom_opened) plat_log("image: reopened at frame %u (resumes %d, attempt %d)\n", g_frame, resumes, attempt);
            rom_opened = 1;
        }
        int n = -1;
        u64 t0 = sceKernelGetSystemTimeWide();
        rom_reading = 1;
        int pos = sceIoLseek32(rom_fd, (int)off, PSP_SEEK_SET);
        u64 t1 = sceKernelGetSystemTimeWide();
        if (pos == (int)off) { /* in 64 KB pieces, each timed: which piece waits, and where */
            n = 0;
            while ((u32)n < len) {
                u32 k = len - (u32)n < 0x10000u ? len - (u32)n : 0x10000u;
                u64 c0 = sceKernelGetSystemTimeWide();
                int r = sceIoRead(rom_fd, (u8 *)dst + n, k);
                u64 c1 = sceKernelGetSystemTimeWide();
                if (c1 - c0 > 50000)
                    plat_log("image read at frame %u: offset %08X, %u bytes in %.1f ms (%d)\n", g_frame, off + (u32)n, k,
                             (c1 - c0) / 1000.0, r);
                if (r < 0) {
                    n = n ? n : r;
                    break;
                }
                n += r;
                if ((u32)r < k) break;
            }
        }
        rom_reading = 0;
        u64 t2 = sceKernelGetSystemTimeWide();
        if (t2 - t0 > 200000) /* (run 10: one read during the course load waited 30 s) */
            plat_log("slow image read at frame %u: offset %08X, %u bytes: seek %.1f ms, read %.1f ms (%d); "
                     "external power %d, charging %d\n", g_frame, off, len, (t1 - t0) / 1000.0, (t2 - t1) / 1000.0, n,
                     scePowerIsPowerOnline(), scePowerIsBatteryCharging());
#ifdef RT_PROFILE
        if (pair_on && rom_path[0] && n >= 0) {
            u32 pair_a = sceKernelGetSystemTimeLow() - pair_a0;
            if (!pair_first_b) {
                static u8 bounce2[0x10000] __attribute__((aligned(64)));
                u32 b0 = sceKernelGetSystemTimeLow();
                SceUID f2 = sceIoOpen(rom_path, PSP_O_RDONLY, 0);
                if (f2 >= 0) {
                    sceIoLseek32(f2, (int)off, PSP_SEEK_SET);
                    sceIoRead(f2, bounce2, len < sizeof bounce2 ? len : sizeof bounce2);
                    sceIoClose(f2);
                }
                pair_b = sceKernelGetSystemTimeLow() - b0;
            }
            pair_last_end = sceKernelGetSystemTimeLow();
            pair_pos = off + (u32)n;
            if (pair_a > 500000 || pair_b > 500000 || pair_n <= 12)
                plat_log("pairtest read %d at frame %u, offset %08X, %u bytes, %s first: A (kept handle, to %08X) %.1f ms, B (fresh handle, small buffer) %.1f ms; "
                         "%.0f ms since the last image read, the kept handle stood at %08X%s\n", pair_n, g_frame, off, len, pair_first_b ? "B" : "A", (u32)(uintptr_t)dst, pair_a / 1000.0,
                         pair_b / 1000.0, pair_gap / 1000.0, pair_from, pair_a > 500000 || pair_b > 500000 ? " WAITED" : "");
        }
#endif
        if (n >= 0) return n;
        plat_log("image: read failed (%08X, seek %08X) at frame %u, resumes %d\n", n, pos, g_frame, resumes);
        sceIoClose(rom_fd); /* the handle died (the console slept during the read): reopen, read again */
        rom_fd = -1;
    }
    return -1;
}

/* The game reads its files as DS card commands of 512 bytes: one Memory Stick access each made a course
 * load take ~30 s on the PSP Go. Reads go through a cache of 64 KB blocks of the image in RAM (up to
 * RC_MAX, least recently used replaced), filled 256 KB at a time: what a scene loads twice (the race
 * reloads the course and karts after the intro) comes from memory, not from the flash, the second
 * time. */
#define RC_BLK 0x10000u
#define RC_READ (4 * RC_BLK)
#define RC_MAX 48 /* 3 MB */
#define RC_LIMIT (g_low_mem ? 8 : RC_MAX)
typedef struct {
    u32 blk, len, used;
    u8 *data;
} RomBlock;
static RomBlock rc[RC_MAX];
static u32 rc_tick, rc_hits, rc_misses;
static u8 *rom_win;

static RomBlock *rc_slot(void) { /* a free slot (allocated on first use), or the least recently used */
    RomBlock *v = 0;
    for (int i = 0; i < RC_LIMIT; i++) {
        if (!rc[i].data) {
            rc[i].data = memalign(64, RC_BLK);
            if (rc[i].data) return &rc[i];
            break;
        }
        if (!v || rc[i].used < v->used) v = &rc[i];
    }
    return v;
}

static const RomBlock *rc_get(u32 blk) {
    for (int i = 0; i < RC_MAX; i++)
        if (rc[i].data && rc[i].blk == blk && rc[i].len != ~0u) {
            rc[i].used = ++rc_tick;
            rc_hits++;
            return &rc[i];
        }
    rc_misses++;
    if (!rom_win) rom_win = memalign(64, RC_READ);
    if (!rom_win) return 0;
    int n = rom_pread(blk * RC_BLK, rom_win, RC_READ);
    if (n < 0) return 0;
    const RomBlock *want = 0;
    for (u32 k = 0; k < RC_READ / RC_BLK; k++) {
        u32 b = blk + k, got = (u32)n > k * RC_BLK ? (u32)n - k * RC_BLK : 0;
        if (got > RC_BLK) got = RC_BLK;
        if (k && !got) break;
        RomBlock *e = 0;
        for (int i = 0; i < RC_MAX && !e; i++)
            if (rc[i].data && rc[i].blk == b) e = &rc[i];
        if (!e) e = rc_slot();
        if (!e) return 0;
        memcpy(e->data, rom_win + k * RC_BLK, got);
        e->blk = b, e->len = got, e->used = ++rc_tick;
        if (!k) want = e;
    }
    return want;
}

int plat_rom_read(u32 off, void *dst, u32 len) {
    if (len > RC_READ) return rom_pread(off, dst, len) == (int)len;
    u8 *d = dst;
    while (len) {
        const RomBlock *b = rc_get(off / RC_BLK);
        if (!b) return 0;
        u32 o = off % RC_BLK, n = RC_BLK - o < len ? RC_BLK - o : len;
        if (o + n > b->len) { /* past the end of a trimmed image */
            u32 have = b->len > o ? b->len - o : 0;
            memcpy(d, b->data + o, have);
            memset(d + have, 0xFF, len - have);
            return 0;
        }
        memcpy(d, b->data + o, n);
        d += n, off += n, len -= n;
    }
    return 1;
}

static void autoplay_load(void);
static int auto_n = -1;

/* --- the save: the game's backup memory (arm7.c g_save) lives in mkds.sav next to the EBOOT. It is
 * written by a thread of its own once the game has left it alone for a second, never during a race
 * (a write on the Go can take 30 s and the image's reads queue behind it), and at exit if a change
 * is still waiting. Runs that play a script (autoplay) neither load nor write it: they start from a
 * blank save every time, as the scripts expect. ------------------------------------------------- */

extern u8 g_save[256 << 10];
extern int g_save_dirty;
#define SNAP_BYTES (256 << 10)
static u8 *save_snap;
static SceUID save_sema = -1;
static volatile int save_busy;
static int save_quiet = -1; /* frames since the game's last change; -1: nothing waiting */
static int save_on;         /* a person plays (no script), or mkds_autoplay_saves (tests) */
static volatile int save_failed; /* the last write failed (the storage asleep or busy): written again later */
static int save_had_file;        /* a save file was read at boot */
static volatile int save_keep_bad; /* the game did not take it (plat_save_recovered): kept as mkds.sav.bad */
static int save_rotated;         /* this session's first write moved the boot file to mkds.sav.bak */
static int save_boot_format;     /* the game changed the save before a person could (it started the file afresh) */

/* Asked by the WELCOME card, which the game shows only for a save it starts afresh: 1 when there was a
 * save file at boot, which the game then could not read (damaged); that file is kept as mkds.sav.bad
 * (at the next write, before anything replaces it). */
int plat_save_recovered(void) {
    /* (a save that loaded but has no name meets the WELCOME card too, at the first menu entry that asks
     * for the name: the game left that file as it was at boot, and it is not a damaged one; audits of
     * 22.10 and 25.11) */
    int bad = save_had_file && save_boot_format;
    if (bad) save_keep_bad = 1;
    return bad;
}

void plat_save_load(u8 *buf, u32 size) {
    if (auto_n < 0) autoplay_load();
    save_on = auto_n <= 0 || game_file("mkds_autoplay_saves");
    if (!save_on) return;
    /* mkds.sav; or the whole new copy a write left when it stopped between removing the old file and
     * renaming the new one (the console slept or lost power) */
    const char *name = game_file("mkds.sav") ? "mkds.sav" : game_file("mkds.sav.new") ? "mkds.sav.new" : 0;
    if (!name) return;
    char path[300];
    snprintf(path, sizeof path, "%s/%s", game_dir, name);
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return;
    SceOff len = sceIoLseek(fd, 0, PSP_SEEK_END);
    sceIoLseek(fd, 0, PSP_SEEK_SET);
    int n = name[8] && len != (SceOff)SNAP_BYTES ? -1 : sceIoRead(fd, buf, size);
    sceIoClose(fd);
    save_had_file = n > 0;
    plat_log("save: %s loaded (%d bytes)\n", name, n);
}

static void save_file_write(const char *why) {
    char path[300], tmp[300];
    snprintf(path, sizeof path, "%s/mkds.sav", game_dir);
    snprintf(tmp, sizeof tmp, "%s/mkds.sav.new", game_dir);
    u64 t0 = sceKernelGetSystemTimeWide();
    SceUID fd = sceIoOpen(tmp, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    int n = fd >= 0 ? sceIoWrite(fd, save_snap, SNAP_BYTES) : -1;
    if (fd >= 0) sceIoClose(fd);
    int ok = n == (int)SNAP_BYTES;
    if (ok) { /* the new file replaces the old one whole; written in place if renaming fails */
        char keep[300];
        if (save_keep_bad) { /* the boot file the game could not read: kept once as mkds.sav.bad */
            snprintf(keep, sizeof keep, "%s/mkds.sav.bad", game_dir);
            sceIoRemove(keep);
            if (save_rotated) {
                char bak[300];
                snprintf(bak, sizeof bak, "%s/mkds.sav.bak", game_dir);
                sceIoRename(bak, keep);
            } else {
                sceIoRename(path, keep);
            }
            save_keep_bad = 0, save_had_file = 0, save_rotated = 1;
            plat_log("save: the save the game could not read is kept as mkds.sav.bad\n");
        } else if (save_had_file && !save_rotated) { /* the boot file stays as mkds.sav.bak */
            snprintf(keep, sizeof keep, "%s/mkds.sav.bak", game_dir);
            sceIoRemove(keep);
            sceIoRename(path, keep);
            save_rotated = 1;
        }
        sceIoRemove(path);
        if (sceIoRename(tmp, path) < 0) {
            fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
            ok = fd >= 0 && sceIoWrite(fd, save_snap, SNAP_BYTES) == (int)SNAP_BYTES;
            if (fd >= 0) sceIoClose(fd);
            sceIoRemove(tmp);
        }
    }
    plat_log("save: mkds.sav written (%s) at frame %u in %.0f ms%s\n", why, g_frame,
             (sceKernelGetSystemTimeWide() - t0) / 1000.0, ok ? "" : ": FAILED");
    save_failed = !ok;
}

static int save_thread(SceSize args, void *argp) {
    for (;;) {
        sceKernelWaitSema(save_sema, 1, 0);
        save_file_write("the game saved");
        save_busy = 0;
    }
    return 0;
}

/* each frame: a quiet second after the game's last change, outside the race, the copy goes out */
static void save_frame(void) {
    if (!save_on) return;
    /* nothing goes out (no write, no retry) while the radio is in use: group screens and wireless
     * races; the change waits and is written once the player leaves */
    int wm_session_active(void);
    if (wm_session_active()) return;
    if (g_save_dirty) {
        /* a change in the boot's first frames is the game's own: it could not read the file and starts
         * it afresh (a garbage file: changed around frame 126, written at 186; the first screen that
         * takes a press, the title, is up from frame 130, and the first thing a person can change, the
         * name on the WELCOME card, comes no sooner than frame 332) */
        if (g_frame < 300) save_boot_format = 1;
        g_save_dirty = 0;
        save_quiet = 0;
        return;
    }
    static int save_delay, save_retries;
    if (save_failed && !save_busy) { /* written again after five more quiet seconds (three times) */
        save_failed = 0;
        if (save_retries++ < 3) save_quiet = 0, save_delay = 240;
    }
    int ui_race_live(void); /* the race scene while it is driven (ui.c); after the finish the save goes out */
    if (save_quiet < 0 || ++save_quiet < 60 + save_delay || ui_race_live() || save_busy || save_sema < 0) return;
    if (!save_delay) save_retries = 0; /* a new change: its own three tries */
    save_delay = 0;
    if (save_snap != g_save) memcpy(save_snap, g_save, SNAP_BYTES);
    save_quiet = -1;
    save_busy = 1;
    sceKernelSignalSema(save_sema, 1);
}

/* at exit: a change still waiting is written now (after the thread's write, if one is running) */
static void save_at_exit(void) {
    if (!save_on || (save_quiet < 0 && !g_save_dirty)) return;
    for (int i = 0; i < 100 && save_busy; i++) sceKernelDelayThread(50 * 1000);
    if (save_snap != g_save) memcpy(save_snap, g_save, SNAP_BYTES);
    save_quiet = -1, g_save_dirty = 0;
    save_file_write("at exit");
}

void plat_clock(u32 *y, u32 *mo, u32 *d, u32 *dow, u32 *h, u32 *mi, u32 *s) {
    if (auto_n < 0) autoplay_load();
    if (auto_n > 0) { /* autoplay: the host runner's fixed clock, so the run plays out as on the host */
        *y = 2026, *mo = 10, *d = 11, *dow = 0, *h = 12, *mi = 0, *s = 0;
        return;
    }
    ScePspDateTime t;
    sceRtcGetCurrentClockLocalTime(&t);
    *y = t.year, *mo = t.month, *d = t.day, *h = t.hour, *mi = t.minute, *s = t.second;
    *dow = (u32)sceRtcGetDayOfWeek(t.year, t.month, t.day);
}

/* --- input ------------------------------------------------------------------------------------------ */

/* mkds_autoplay.txt next to the EBOOT: lines "FRAMES KEYMASK" (DS key bits) played from boot,
 * the same format as the host runner's inputs; real input takes over after the last line. A line
 * "U KEYMASK mm VALUE [MAXFRAMES]" (PSP scripts only) presses the keys (6 frames of every 30) until the
 * main menu's cursor is VALUE (0 single player, 1 multiplayer, 3 options, 4 records), the steps after it
 * starting from there: a path through the menus that holds with or without MULTIPLAYER selectable. */
static u32 *auto_frames, *auto_keys;
static s32 *auto_until; /* -1 a fixed step, else the main menu cursor value it waits for */

/* keys from 80000000 on: the PSP's own buttons (a script that presses ○, whatever it means there) */
u32 ui_map_buttons(u32 b, int lx, int ly);
static u32 auto_key(u32 k) { return k >> 31 ? ui_map_buttons(k & 0xFFFFFF, 128, 128) : k; }

static void autoplay_load(void) {
    auto_n = 0;
    char path[300];
    snprintf(path, sizeof path, "%s/mkds_autoplay.txt", game_dir);
    SceUID fd = game_file("mkds_autoplay.txt") ? sceIoOpen(path, PSP_O_RDONLY, 0) : -1;
    if (fd < 0) return;
    static char text[32768];
    int len = sceIoRead(fd, text, sizeof text - 1);
    sceIoClose(fd);
    if (len <= 0) return;
    text[len] = 0;
    auto_frames = malloc(sizeof(u32) * 1024);
    auto_keys = malloc(sizeof(u32) * 1024);
    auto_until = malloc(sizeof(s32) * 1024);
    char *p = text;
    while (*p && auto_n < 1024) {
        unsigned f, k;
        int v, mx = 600;
        if (sscanf(p, "U %x mm %d %d", &k, &v, &mx) >= 2) {
            auto_frames[auto_n] = (u32)mx, auto_until[auto_n] = v;
            auto_keys[auto_n++] = k;
        } else if (sscanf(p, "%u %x", &f, &k) == 2) {
            auto_frames[auto_n] = f, auto_until[auto_n] = -1;
            auto_keys[auto_n++] = k;
        }
        char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    plat_log("autoplay: %d steps\n", auto_n);
}

static u32 read_number_file(const char *name);
u32 wm_auto_keys(u32 k);

/* pad_merge (tools/psp/pad_latch_check.py builds it on the host): the controller's buffered samples
 * (n, in any order) into this game frame's keys: the newest sample (buttons, stick), its buttons in
 * *newest_only, plus every button pressed in a sample taken since the last frame's newest (*last_ts;
 * none before the first frame: *primed). A frame with no new sample keeps the newest one's keys. */
static void pad_merge(const SceCtrlData *s, int n, u32 *last_ts, int *primed, SceCtrlData *out, u32 *newest_only) {
    int nw = -1;
    for (int i = 0; i < n; i++)
        if (nw < 0 || (int)(s[i].TimeStamp - s[nw].TimeStamp) > 0) nw = i;
    if (nw < 0) return;
    u32 taps = 0;
    for (int i = 0; *primed && i < n; i++)
        if ((int)(s[i].TimeStamp - *last_ts) > 0) taps |= s[i].Buttons;
    *out = s[nw];
    *newest_only = out->Buttons;
    out->Buttons |= taps;
    *last_ts = s[nw].TimeStamp, *primed = 1;
}

u32 plat_keys(void) {
    if (auto_n < 0) autoplay_load();
    if (auto_n > 0) {
        /* the steps in turn (several reads a frame see the same step: it moves on frame changes only) */
        static int step;
        static u32 start, seen = ~0u;
        while (step < auto_n) {
            u32 el = g_frame - start;
            if (auto_until[step] >= 0) {
                u32 o = rd32(0x0217B320u);
                int cur = ui_scene() == 0 && (o >> 22) == 0x02000000u >> 22 ? (int)rd32(o + 0x54) : -1;
                if (g_frame != seen && (cur == auto_until[step] || el >= auto_frames[step])) {
                    if (cur != auto_until[step]) plat_log("autoplay: step %d gave up on cursor %d (at %d)\n", step, auto_until[step], cur);
                    start = g_frame, step++;
                    continue;
                }
                seen = g_frame;
                return wm_auto_keys(ui_filter_keys(el % 30 < 6 ? auto_key(auto_keys[step]) : 0));
            }
            if (el < auto_frames[step]) return wm_auto_keys(ui_filter_keys(auto_key(auto_keys[step])));
            start += auto_frames[step], step++;
        }
        /* mkds_autopilot: after the script the race drives itself (emulator runs of whole races) */
        static int ap = -1;
        if (ap < 0) ap = read_number_file("mkds_autopilot") != 0;
        extern int g_cpu_player;
        u32 autodrive_keys(void);
        if (g_cpu_player) return wm_auto_keys(autodrive_keys()); /* the game's CPU drives; A through results and menus */
        if (ap) return ui_autopilot_keys();
    }
#ifdef UI_MONKEY
    {
        static int mk = -1;
        u32 ui_monkey_keys(u32 seed);
        if (mk < 0) mk = (int)read_number_file("mkds_monkey");
        if (mk > 0) return wm_auto_keys(ui_filter_keys(ui_monkey_keys((u32)mk)));
    }
#endif
    static int init;
    if (!init) {
        sceCtrlSetSamplingCycle(0);
        sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
        init = 1;
    }
    /* the pad sampled once a frame: every read the game makes in a frame sees the same keys, as one
     * DS frame of input does (sampled live at each read, a press landing between two reads of one
     * frame ran the UI's edge filters twice: a held × lost on a card, a SELECT tap walking twice).
     * The frame's keys are the newest sample's with every button pressed in any sample since the last
     * frame added: a quick tap that came and went inside one long frame (on the Go a frame can last
     * several VBlanks) is held for that frame and released on the next, not lost */
    static SceCtrlData d, ring[64];
    static u32 d_frame = ~0u, last_ts;
    static int primed, slow = -1;
    if (d_frame != g_frame) {
        d_frame = g_frame;
        int n = sceCtrlPeekBufferPositive(ring, 64);
        u32 newest_only = d.Buttons;
        if (n > 0) pad_merge(ring, n, &last_ts, &primed, &d, &newest_only);
        if (slow < 0) slow = (int)read_number_file("mkds_slow_frame"); /* test runs: every frame this many ms longer */
        if (slow > 0) {
            if (d.Buttons != newest_only) plat_log("pad: frame %u: tap %x merged (newest sample %x)\n", g_frame, d.Buttons & ~newest_only, newest_only);
            sceKernelDelayThread((SceUInt)slow * 1000);
        }
    }
    u32 b = d.Buttons, k = 0;
    k = ui_map_buttons(b, d.Lx, d.Ly); /* the PSP's buttons as DS keys (ui.c: schemes, stick) */
    return wm_auto_keys(ui_filter_keys(k)); /* quick race: the group ritual done for the player (wm.c) */
}

/* --- coroutines: one kernel thread per guest thread, a semaphore each, one runs at a time ------- */

struct PlatCo {
    SceUID sema, th;
    void (*fn)(void *);
    void *arg;
};

static PlatCo main_co;

PlatCo *plat_co_self(void) {
    if (!main_co.sema) main_co.sema = sceKernelCreateSema("co_main", 0, 0, 1, 0);
    return &main_co;
}

static int co_thread(SceSize args, void *argp) {
    RAM_BIAS_INIT();
    PlatCo *co = *(PlatCo **)argp;
    pspSdkDisableFPUExceptions();
    sceKernelWaitSema(co->sema, 1, 0);
    co->fn(co->arg);
    sceKernelExitDeleteThread(0);
    return 0;
}

PlatCo *plat_co_create(void (*fn)(void *), void *arg) {
    PlatCo *co = calloc(1, sizeof *co);
    co->sema = sceKernelCreateSema("co", 0, 0, 1, 0);
    co->fn = fn;
    co->arg = arg;
    SceUID th = sceKernelCreateThread("guest", co_thread, 0x20, g_low_mem ? 96 * 1024 : 256 * 1024, PSP_THREAD_ATTR_USER | PSP_THREAD_ATTR_VFPU, 0);
    if (th < 0) {
        plat_log("sceKernelCreateThread: %08X\n", th);
        plat_fatal("cannot create a guest thread");
    }
    co->th = th;
    sceKernelStartThread(th, sizeof co, &co);
    return co;
}

void plat_co_destroy(PlatCo *co) {
    sceKernelTerminateDeleteThread(co->th); /* (it waits on its semaphore) */
    sceKernelDeleteSema(co->sema);
    free(co);
}

void plat_co_switch(PlatCo *from, PlatCo *to) {
    sceKernelSignalSema(to->sema, 1);
    sceKernelWaitSema(from->sema, 1, 0);
}

/* --- display ------------------------------------------------------------------------------------ */

#define BUF_W 512
static unsigned int *gelist[2]; /* CPU-path vertices live in the list */
#define GELIST_BYTES (g_low_mem ? 256 << 10 : 1 << 20)
static int list_peak;
static int gelist_i;
/* three frame buffers (VRAM 0, 0x44000, 0xCC000; the depth buffer at 0x88000): the one shown, the one
 * the GE draws, and a third so a finished picture can be queued for the next VBlank while the GE starts
 * the next one (pacing modes 1 and 2, ge_present). Textures take VRAM from 0x110000 (render3d_ge.c). */
static void *fb_draw = (void *)0, *fb_disp = (void *)(BUF_W * 272 * 2), *fb_free = (void *)(BUF_W * 272 * 6);

static void ge_finish_cb(int arg);

static void ge_init(void) {
    sceGuInit();
    sceGuStart(GU_DIRECT, gelist[0]);
    sceGuDrawBuffer(GU_PSM_5650, fb_draw, BUF_W);
    sceGuDispBuffer(480, 272, fb_disp, BUF_W);
    sceGuDepthBuffer((void *)(BUF_W * 272 * 4), BUF_W);
    sceGuOffset(2048 - 240, 2048 - 136);
    sceGuViewport(2048, 2048, 480, 272);
    sceGuScissor(0, 0, 480, 272);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuEnable(GU_CLIP_PLANES);
    sceGuClearColor(0xFF000000);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    sceGuSetCallback(GU_CALLBACK_FINISH, ge_finish_cb);
}

typedef struct {
    float u, v;
    float x, y, z;
} TV;

typedef struct {
    u32 c;
    float x, y, z;
} CV;

static u64 t_frame_start, t_total, t_build, t_ge, t_wait, t_worst;
static u32 win_slow1, win_slow2;
static int g_imm_ab, g_icinv_ab, g_icinv_n_set, g_geclip_ab; /* frames in the window that missed one VBlank, and more */
static u64 t_main, t_boot; /* when main started, when the game's boot began: the first frame logs both */
/* the setup's phases (main -> the game's boot), logged with the first frame */
static const char *boot_phase[12];
static u64 boot_phase_t[12];
static int boot_phases;
#define BOOT_MARK(name)                                                                               \
    do {                                                                                              \
        if (boot_phases < 12) boot_phase[boot_phases] = (name), boot_phase_t[boot_phases++] = sceKernelGetSystemTimeWide(); \
    } while (0)

/* --- hardware counters (profiler build, mkds_kprof next to the EBOOT): kprof.prx reads the CPU's
 * event counters (cycles, cache misses, stall cycles) at 0xBC400000 for us. Each frame is split into
 * the game (guest code and the GX front end), the GE list build and the waits; the stats print the
 * per-frame averages of the first two. ---------------------------------------------------------- */

enum { KP_GAME, KP_BUILD, KP_WAIT };
#ifdef RT_PROFILE
extern int kprof_enable(int on);
extern int kprof_read(u32 *out);
#define KP_N 21
static int kp_ok, kp_seg;
static u32 kp_prev[KP_N];
static u64 kp_sum[3][KP_N];

static u32 kp_imiss(void) { /* register 13: instruction-cache misses */
    u32 v[KP_N];
    kprof_read(v);
    return v[13];
}

static void kprof_start(void) {
    char path[300];
    snprintf(path, sizeof path, "%s/mkds_kprof", game_dir);
    SceUID fd = game_file("mkds_kprof") ? sceIoOpen(path, PSP_O_RDONLY, 0) : -1;
    if (fd < 0) return;
    sceIoClose(fd);
    snprintf(path, sizeof path, "%s/kprof.prx", game_dir);
    SceUID m = pspSdkLoadStartModule(path, PSP_MEMORY_PARTITION_KERNEL);
    plat_log("kprof: loading %s: %08X\n", path, (u32)m);
    log_flush(); /* (on the card before the first counter read, in case the module misbehaves) */
    if (m < 0) return;
    kprof_enable(1);
    kprof_read(kp_prev);
    kp_ok = 1;
    extern u32 (*g_prof_imiss)(void);
    g_prof_imiss = kp_imiss; /* (the sampler charges i-misses to functions) */
}

/* the counts since the last mark go to the segment that was running; returns it */
static int kp_mark(int seg) {
    int was = kp_seg;
    if (!kp_ok) return was;
    u32 v[KP_N];
    kprof_read(v);
    for (int i = 1; i < KP_N; i++) kp_sum[was][i] += v[i] - kp_prev[i];
    memcpy(kp_prev, v, sizeof v);
    kp_seg = seg;
    return was;
}

static void kp_report(void) {
    if (!kp_ok) return;
    static const char *const seg[2] = {"game", "build"};
    for (int k = 0; k < 2; k++) {
        const u64 *c = kp_sum[k];
        /* registers: 2 cpuck, 3 internal, 4 memory, 5 copz, 6 vfpu, 7 sleep, 8 bus access, 9/10 uncached
         * load/store, 11/12 cached load/store, 13 i-miss, 14 d-miss, 15 d-writeback, 17 fpu, 18 vfpu insns */
        plat_log("   cpu counters, %s per frame: %.0f cycles, stalls internal %.0f memory %.0f vfpu %.0f copz %.0f | "
                 "i-miss %.0f d-miss %.0f writeback %.0f | loads %.0f stores %.0f uncached %.0f/%.0f | bus %.0f fpu %.0f vfpu %.0f\n",
                 seg[k], c[2] / 60.0, c[3] / 60.0, c[4] / 60.0, c[6] / 60.0, c[5] / 60.0, c[13] / 60.0, c[14] / 60.0,
                 c[15] / 60.0, c[11] / 60.0, c[12] / 60.0, c[9] / 60.0, c[10] / 60.0, c[8] / 60.0, c[17] / 60.0, c[18] / 60.0);
    }
    memset(kp_sum, 0, sizeof kp_sum);
}
#else
static void kprof_start(void) {}
static int kp_mark(int seg) { return seg; }
static void kp_report(void) {}
#endif

/* the GE's own time per list: from sending it to its FINISH interrupt */
static volatile u32 ge_done_us;
static u32 ge_sent_us;
static u64 t_gpu;
static void ge_finish_cb(int arg) {
    (void)arg;
    ge_done_us = sceKernelGetSystemTimeLow();
}
/* mkds_ge_exp N: 60-frame windows rotate through the first N of these list experiments (0 = as is) */
static const int ge_exps[] = {0, 1, 2, 4, 8};
static int ge_exp_n, ge_exp_cur;
static int hud_off;
static u64 t_dbg[4]; /* debug: race list build split: setup, 3D, sprites */
static u32 stat_frames, stat_tris, stat_batches;
static u32 shot_every; /* mkds_shot_every (a number) next to the EBOOT: dump the screen every N frames */
static u32 shot_from;  /* mkds_shot_from (a number): ... from that frame on, each with its scene in the log */
static u32 pause_at;   /* mkds_pause_at (a number): stop at that frame with the picture on screen */
static u32 exit_at;    /* mkds_exit_at (a number): back to the XMB after that frame (unattended runs) */
/* the scenes and menu screens a run went through (scene/screen@frame), printed whole when an unattended
 * run ends: the log keeps its first 128 KB and its last 384 KB, and the smoke's checkpoints need all of it */
static char trail[4096];
static int trail_n;
static void trail_note(void) {
    static int prev_sc = -1000, prev_scr = -1000;
    int sc = ui_scene(), scr = sc == 1 ? ui_menu_screen() : -1;
    if (sc == prev_sc && scr == prev_scr) return;
    prev_sc = sc, prev_scr = scr;
    if (trail_n < (int)sizeof trail - 32) trail_n += snprintf(trail + trail_n, sizeof trail - (size_t)trail_n, " %d/%d@%u", sc, scr, g_frame);
}

/* the heap's high-water mark (mallinfo every 30 frames) and what holds it: the converted textures (RAM
 * copies, CLUTs), the display-list cache, the image's block cache; printed at each scene change, when a
 * run ends and at HOME exit (the smoke compares them across builds; the heap is heap_kb) */
static u32 heap_peak, heap_peak_frame, heap_last;
static int heap_peak_scene = -1;
static char heap_peak_parts[96];
static void heap_parts(char *out, size_t n) {
    u32 th, te, tf, tfh, dn, db, rb = 0;
    r3d_ge_tex_heap(&th, &te, &tf, &tfh);
    gx_dl_stats(&dn, &db);
    for (int i = 0; i < RC_MAX; i++) rb += rc[i].data ? RC_BLK : 0;
    snprintf(out, n, "textures %u KB (%u), lists %u KB (%u), image cache %u KB", th >> 10, te, db >> 10, dn, rb >> 10);
}
static void heap_note(void) {
    static int scene = -100, pending;
    static u32 changed;
    int sc = ui_scene();
    if (sc != scene) scene = sc, changed = g_frame, pending = 1;
    if (pending && g_frame - changed >= 2) { /* (two frames in: the load's first allocations and the caches' release) */
        pending = 0;
        struct mallinfo mi = mallinfo();
        char parts[96];
        heap_parts(parts, sizeof parts);
        plat_log("heap at scene %d (frame %u): %u KB used; %s\n", sc, g_frame, (u32)mi.uordblks >> 10, parts);
    }
    if (g_frame % 30) return;
    struct mallinfo mi = mallinfo();
    heap_last = (u32)mi.uordblks;
    if (heap_last > heap_peak) {
        heap_peak = heap_last, heap_peak_frame = g_frame, heap_peak_scene = sc;
        heap_parts(heap_peak_parts, sizeof heap_peak_parts);
    }
}
static void heap_report(void) {
    plat_log("heap peak %u KB used (frame %u, scene %d; %s) of a %u KB heap, %u KB at the end\n", heap_peak >> 10, heap_peak_frame,
             heap_peak_scene, heap_peak_parts, heap_kb, heap_last >> 10);
    extern int g_gx_peak[5];
    big_report();
    extern u32 g_obj_peak;
    plat_log("sprite textures: %u KB a frame at most\n", g_obj_peak >> 10);
    plat_log("peaks: GE list %d KB of %d; a frame's polygons %d, CPU vertices %d, batches %d, lit vertices %d, indices %d; %u KB free outside the heap\n",
             list_peak >> 10, GELIST_BYTES >> 10, g_gx_peak[0], g_gx_peak[1], g_gx_peak[2], g_gx_peak[3], g_gx_peak[4], (u32)sceKernelTotalFreeMemSize() >> 10);
}

/* The game folder is listed once at boot: a switch file that is not there costs no file access (on the
 * Go each failed open of a missing file takes time; ~20 switches are checked at boot). */
#define DIR_NAMES 96
static char dir_name[DIR_NAMES][40];
static int dir_n = -1;

static void game_dir_list(void) {
    dir_n = 0;
    SceUID d = sceIoDopen(game_dir);
    if (d < 0) return;
    SceIoDirent de;
    for (memset(&de, 0, sizeof de); sceIoDread(d, &de) > 0 && dir_n < DIR_NAMES; memset(&de, 0, sizeof de))
        if (de.d_name[0] != '.' && strlen(de.d_name) < sizeof dir_name[0]) strcpy(dir_name[dir_n++], de.d_name);
    sceIoDclose(d);
}

/* is the file name in the game folder (as listed at boot; any case, as FAT) */
static int game_file(const char *name) {
    if (dir_n < 0) game_dir_list();
    for (int i = 0; i < dir_n; i++)
        if (!strcasecmp(dir_name[i], name)) return 1;
    return 0;
}
int plat_game_file(const char *name) { return game_file(name); }

static u32 read_number_file(const char *name) {
    if (!game_file(name)) return 0;
    char path[300], t[16] = {0};
    snprintf(path, sizeof path, "%s/%s", game_dir, name);
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return 0;
    sceIoRead(fd, t, 15);
    sceIoClose(fd);
    return (u32)atoi(t);
}

/* three dots, the lit one moving, drawn by the CPU into the frame on screen (uncached VRAM; the GE
 * draws only into the other buffer, and the next frame shown replaces this one) */
static void stall_dots(int phase) {
    u16 *fb = (u16 *)(((u32)sceGeEdramGetAddr() + (u32)fb_disp) | 0x40000000u);
    for (int d = 0; d < 3; d++) { /* as the UI's footer dots: x 436-460, y 256, the lit one yellow */
        u16 core = d == phase % 3 ? 0xFFE0 : 0xFFFF; /* yellow, white (RGB565) */
        int cx = 436 + d * 12, cy = 256;
        for (int y = -2; y <= 2; y++)
            for (int x = -2; x <= 2; x++) {
                int edge = x == -2 || x == 2 || y == -2 || y == 2;
                if (edge && (x == y || x == -y)) continue; /* rounded corners */
                fb[(cy + y) * BUF_W + cx + x] = edge ? 0x0010 : core; /* a dark blue rim */
            }
    }
}

/* the frame just shown, as raw 480x272 RGB565 (tools/psp/raw2png.py converts) */
static void dump_screen(u32 frame) {
    char path[300];
    snprintf(path, sizeof path, "%s/shot_%05u.raw", game_dir, frame);
    SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0) return;
    u16 *fb = (u16 *)((u8 *)sceGeEdramGetAddr() + (u32)fb_disp);
    sceKernelDcacheWritebackInvalidateAll();
    static u16 line[480];
    for (int y = 0; y < 272; y++) {
        memcpy(line, (u16 *)((u32)fb | 0x40000000u) + y * BUF_W, sizeof line); /* uncached view */
        sceIoWrite(fd, line, sizeof line);
    }
    sceIoClose(fd);
}

u64 plat_time_us(void) { return sceKernelGetSystemTimeWide(); }

/* Where the DS screens go: the race shows the top screen alone, 4:3 in the middle (362x272); menus
 * show both screens side by side (240x180 each). */
static const Place race_place = {59, 0, 362.0f / 256.0f, 272.0f / 192.0f};
static const Place race_wide = {0, 0, 480.0f / 256.0f, 272.0f / 192.0f}; /* mkds_wide: 16:9 race */
static const Place menu_left = {0, 46, 240.0f / 256.0f, 180.0f / 192.0f};
static const Place menu_right = {240, 46, 240.0f / 256.0f, 180.0f / 192.0f};

static void scissor_place(const Place *p) {
    /* libgu's sceGuScissor takes the width and height (end = x + w - 1) */
    int x0 = (int)p->x, y0 = (int)p->y;
    sceGuScissor(x0, y0, (int)(p->x + 256 * p->sx + 0.5f) - x0, (int)(p->y + 192 * p->sy + 0.5f) - y0);
}

/* a 256x192 RGB555 picture (the 2D engines' output) as a texture; keyed: bit 15 is the alpha */
static void draw_picture(const u16 *pix, const Place *p, int keyed) {
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexMode(GU_PSM_5551, 0, 0, 0);
    sceGuTexImage(0, 256, 256, 256, pix);
    sceGuTexFunc(GU_TFX_REPLACE, keyed ? GU_TCC_RGBA : GU_TCC_RGB);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    if (keyed) {
        sceGuEnable(GU_ALPHA_TEST);
        sceGuAlphaFunc(GU_GREATER, 0, 0xFF);
    }
    TV *v = sceGuGetMemory(2 * sizeof(TV));
    v[0] = (TV){0, 0, p->x, p->y, 0};
    v[1] = (TV){256, 192, p->x + 256 * p->sx, p->y + 192 * p->sy, 0};
    sceGuDrawArray(GU_SPRITES, GU_TEXTURE_32BITF | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, v);
    if (keyed) sceGuDisable(GU_ALPHA_TEST);
}

/* a flat colour over a screen (ABGR; blended when the alpha is below 255) */
static void fill_place(const Place *p, u32 color) {
    int blend = (color >> 24) != 0xFF;
    sceGuDisable(GU_TEXTURE_2D);
    if (blend) {
        sceGuEnable(GU_BLEND);
        sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    }
    CV *b = sceGuGetMemory(2 * sizeof(CV));
    b[0] = (CV){color, p->x, p->y, 0};
    b[1] = (CV){color, p->x + 256 * p->sx, p->y + 192 * p->sy, 0};
    sceGuDrawArray(GU_SPRITES, GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D, 2, 0, b);
    if (blend) sceGuDisable(GU_BLEND);
}

static u32 c555_8888(u16 c) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (r << 3 | r >> 2) | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2) << 16 | 0xFF000000u;
}

/* MASTER_BRIGHT of an engine (io 0x000 main, 0x1000 sub) as a white or black veil over its screen,
 * 3D included (the software 2D path applies the sub engine's itself) */
static void master_bright(const Place *p, u32 io) {
    u16 mb = IO16(io + 0x6C);
    int mode = mb >> 14, f = mb & 31;
    if (f > 16) f = 16;
    if ((mode == 1 || mode == 2) && f) fill_place(p, (mode == 1 ? 0xFFFFFFu : 0) | (u32)(f * 255 / 16) << 24);
}

/* The GE draws a frame's list while the game computes the next frame; the list is waited for and
 * shown at the next VBlank, before the 2D engines overwrite the pictures it reads. mkds_ge_serial
 * waits right away instead (the GE's whole time then shows as "ge"). */
static int ge_serial, ge_busy;
static int ge_direct; /* mkds_ge_direct: the list in direct mode (the GE starts while it is built) */
static u32 list_frame; /* g_frame when the list now on the GE was built */

static int two_screens; /* mkds_43: the menus as both DS screens side by side */
static int hold_frame; /* the fly-over's bottom-screen frame: nothing new to show, the last picture stays */

/* the PSP's own dialogs (utility), drawn over the finished picture each frame: the nickname keyboard
 * (ui.c, ui_osk_frame) and the network connection dialog (net_psp.c, net_dialog_frame). One place for
 * all of them; each does nothing while its dialog is closed. A dialog draws with the GE into its
 * current frame buffer: while one is open that is set to the buffer about to be shown (the frame's
 * list may end on another target, and the dialog then showed every second frame), and its drawing is
 * waited for before the swap. */
extern int ui_osk_frame(void) __attribute__((weak));
extern int ui_osk_active(void) __attribute__((weak));
void net_dialog_frame(void);
int plat_net_dialog_up(void);
static void system_dialogs_frame(void) {
    int open = (ui_osk_active && ui_osk_active()) || plat_net_dialog_up();
    if (open) {
        static unsigned int __attribute__((aligned(64))) fbl[64];
        sceGuStart(GU_DIRECT, fbl);
        sceGuDrawBufferList(GU_PSM_5650, fb_draw, BUF_W);
        sceGuFinish();
        sceGuSync(0, 0);
    }
    int drew = ui_osk_frame && ui_osk_frame();
    net_dialog_frame();
    if (open || drew || (ui_osk_active && ui_osk_active()) || plat_net_dialog_up()) sceGuSync(0, 0);
}

/* Frame pacing (switch mkds_pace, 1 when there is none; mkds_pace_ab: the three modes by 60-frame window, for the profile):
 * 0 the old way: the finished picture is shown at the next VBlank and the game waits for it, so a frame
 *   over 16.7 ms costs two VBlanks (the game runs at half speed there, as the DS would);
 * 1 free-running: when a VBlank already passed since the last flip, the picture is queued for the next
 *   VBlank and the game goes on at once (a 17 ms frame then shows 58 pictures a second with the game at
 *   97% speed; no tearing: the GE draws the third buffer, never the one shown); a faster frame waits;
 * 2 the game at its own speed: the VBlank count is the clock, one guest frame per VBlank. A frame
 *   behind the clock is queued without waiting and the next frame's picture is skipped (its vertex
 *   work too, gx.c g_gx_skip_draw; plat_frame builds no list), a frame ahead of it waits. */
int g_pace, g_pace_ab;
static u32 flip_vc;                       /* the VBlank count when the last flip was queued */
static u32 pace_base_vc, pace_ticks;      /* mode 2: guest frame n is due at VBlank pace_base_vc + n */
static int pace_synced, skip_next_draw;
static u32 pace_shown, pace_skipped, pace_waited, pace_queued; /* per window */
static u64 t_prev_frame; /* when the last guest frame ended (built or skipped): the gaps between frames */

static void present_flip(int now) { /* the GE's finished buffer to the display: now (inside a VBlank) or at the next one */
    sceDisplaySetFrameBuf((void *)((u32)sceGeEdramGetAddr() + (u32)fb_draw), BUF_W, PSP_DISPLAY_PIXEL_FORMAT_565,
                          now ? PSP_DISPLAY_SETBUF_IMMEDIATE : PSP_DISPLAY_SETBUF_NEXTFRAME);
    flip_vc = sceDisplayGetVcount();
    void *done = fb_draw;
    fb_draw = fb_free; /* (free: its flip was seen through, ge_present) */
    fb_free = fb_disp;
    fb_disp = done;
    pace_shown++;
    if (!now) pace_queued++;
}

static void ge_present(void) {
    extern int wm_session_active(void);
    int pace = g_pace;
    if (pace == 1 && wm_session_active()) pace = 2; /* netplay is lockstep: a console at 54 frames a second would slow every peer */
    if (!ge_busy) {
        if (hold_frame) { /* keep the pace of a shown frame */
            hold_frame = 0;
            sceDisplayWaitVblankStart();
        }
        return;
    }
    u64 t0 = sceKernelGetSystemTimeWide();
    int kp_was = kp_mark(KP_WAIT);
    sceGuSync(0, 0);
    ge_busy = 0;
    system_dialogs_frame();
    if (ge_done_us) t_gpu += (u32)(ge_done_us - ge_sent_us);
    u64 t1 = sceKernelGetSystemTimeWide();
    if (pace == 0) {
        sceDisplayWaitVblankStart();
        present_flip(1);
    } else {
        u32 vc = sceDisplayGetVcount();
        int late = 0;
        if (pace == 2) {
            late = (s32)(vc - (pace_base_vc + pace_ticks));
            if (!pace_synced || late > 3 || late < -8) { /* (a load, a pause, a hitch of several VBlanks: the clock starts over) */
                pace_base_vc = vc - pace_ticks;
                pace_synced = 1;
                late = 0;
            }
        }
        /* the buffer the GE draws next was shown until the last flip went through, and a flip queued in this
         * VBlank period must go live before the next one is queued: a VBlank must have passed */
        if (vc == flip_vc || (pace == 2 && late < 0)) {
            sceDisplayWaitVblankStart();
            pace_waited++;
        }
        present_flip(0); /* (queued for the next VSYNC, so every picture is scanned out at least once) */
        extern int g_gx_skip_draw;
        if (pace == 2 && late >= 1 && !g_gx_skip_draw) skip_next_draw = 1; /* (never two skips in a row) */
    }
    {
        static int first = 1;
        if (first) {
            first = 0;
            u64 now = sceKernelGetSystemTimeWide();
            plat_log("first frame shown %.0f ms after main (setup %.0f ms, the game's boot %.0f ms); main began %.1f s after "
                     "the system started\n", (now - t_main) / 1000.0, (t_boot - t_main) / 1000.0, (now - t_boot) / 1000.0,
                     t_main / 1e6);
            u64 prev = t_main;
            plat_log("   setup:");
            for (int i = 0; i < boot_phases; i++) {
                plat_log(" %s %.0f ms", boot_phase[i], (boot_phase_t[i] - prev) / 1000.0);
                prev = boot_phase_t[i];
            }
            plat_log("\n");
        }
    }
    if (shot_every && list_frame >= shot_from && list_frame % shot_every == 0) {
        dump_screen(list_frame);
        if (shot_from) plat_log("shot %u: scene %d screen %d\n", list_frame, ui_scene(), ui_scene() == 1 ? ui_menu_screen() : -1);
    }
    if (pause_at && list_frame >= pause_at) {
        plat_log("paused at frame %u (mkds_pause_at)\n", list_frame);
        log_flush();
        for (;;) sceKernelDelayThread(1000000);
    }
    trail_note();
    heap_note();
    if (exit_at && list_frame >= exit_at) {
        plat_log("scene trail:%s\n", trail);
        heap_report();
        plat_log("run complete at frame %u (mkds_exit_at)\n", list_frame);
        log_flush();
        sceKernelExitGame();
    }
    u64 t2 = sceKernelGetSystemTimeWide();
    kp_mark(kp_was);
    t_ge += t1 - t0;
    t_wait += t2 - t1;
}

void plat_vblank(void) {
    pace_ticks++; /* one guest frame (pacing mode 2's clock), whether or not a picture is presented */
    if (!ge_serial) ge_present();
}

/* 16:9 race, the parts of the DS bottom screen that move to the main screen (design/SPEC.md):
 * the map as a radar at the bottom right, the column of places at the right edge and the race
 * time under the lap counter (the sub engine's sprites, drawn from its OAM). */
static u64 t_hud[4]; /* debug: radar, the other bottom-screen pieces, the game's sprites, the menu and cards over them */

static void race_hud_wide(void) {
    u64 t0 = sceKernelGetSystemTimeWide();
    if (ui_radar_mode() == 0) radar_draw(422, 222, 48);
    u64 t1 = sceKernelGetSystemTimeWide();
    t_hud[0] += t1 - t0;
    ui_race_hud(422, 222, 48); /* karts on the radar, places, time: from the game's state */
    t_hud[1] += sceKernelGetSystemTimeWide() - t1;
}

/* the 3D layer in a screen: the rear plane unless it is transparent, then the frame */
static void draw_3d_layer(const Place *p) {
    u32 cc = r3d_ge_clear_color();
    if (cc >> 24) fill_place(p, cc | 0xFF000000u);
    r3d_ge_draw(p->sx, p->sy, p->x, p->y);
}
/* the same across the 16:9 race screen whatever place the 2D around it has (the fly-over) */
static void draw_3d_wide(const Place *p) {
    (void)p;
    draw_3d_layer(&race_wide);
}

/* switch mkds_gamehash: every 60th frame, the crc32 of the eight karts and of the race results, as the
 * host's MKDS_GAMEHASH writes them (outdir/game.tsv): the PSP build's race against the host's */
static u32 crc32_buf(const u8 *p, u32 n) {
    static u32 t[256];
    if (!t[1])
        for (u32 i = 0; i < 256; i++) {
            u32 c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
    u32 c = ~0u;
    while (n--) c = t[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}
static void game_hash(void) {
    static int on = -1;
    if (on < 0) on = game_file("mkds_gamehash");
    if (!on || g_frame % 60) return;
    u32 ka = rd32(0x0217ACF8u), ra = rd32(0x021755FCu), kh = 0, rh = 0;
    if ((ka >> 22) == 8 && (ka & 0x3FFFFF) + 8 * 0x5A8 <= 0x400000u) kh = crc32_buf(g_main + (ka & 0x3FFFFF), 8 * 0x5A8);
    if ((ra >> 22) == 8 && (ra & 0x3FFFFF) + 0x4B0 <= 0x400000u) rh = crc32_buf(g_main + (ra & 0x3FFFFF), 0x4B0);
    plat_log("gamehash %u %08x %08x\n", g_frame, kh, rh);
}

void plat_frame(void) {
    u64 t0 = sceKernelGetSystemTimeWide();
    game_hash();
    wd_frames++;
    save_frame();
    if (!(wd_frames % 300)) {
        static u32 last;
        if (rc_misses != last) plat_log("image cache at frame %u: %u reads from memory, %u from the card\n", g_frame, rc_hits, rc_misses), last = rc_misses;
    }
    static int resumes_seen;
    if (resumes != resumes_seen) {
        resumes_seen = resumes;
        plat_log("power: frame %u shown after waking\n", g_frame);
    }
    ui_frame_begin();
    {
        /* the race scene's textures converted before they are first seen (render3d_ge.c precompile),
         * 2 ms a frame, once per texture generation that has held for half a second (the course and
         * karts loaded and bound): the race reloads the course after the intro and uploads its textures
         * again, which drops every converted one, so the pass runs again after the reload and the
         * Grand Prix's next course */
        static int in_race, no_pre = -1, pre_on;
        static u32 pre_gen, gen_seen, gen_still;
        int sc = ui_scene();
        if (no_pre < 0) no_pre = game_file("mkds_no_precompile");
        in_race = sc == 2 ? in_race + 1 : 0;
        extern void r3d_ge_precompile_start(void);
        extern int r3d_ge_precompile_step(u32 budget_us);
        u32 gen = r3d_ge_tex_generation();
        gen_still = gen == gen_seen ? gen_still + 1 : 0;
        gen_seen = gen;
        if (pre_on && gen != pre_gen) pre_on = 0; /* its textures are gone: start over once it settles */
        if (in_race >= 30 && gen_still >= 30 && gen != pre_gen && !no_pre) r3d_ge_precompile_start(), pre_on = 1, pre_gen = gen;
        if (pre_on) pre_on = in_race && r3d_ge_precompile_step(2000);
    }
    kp_mark(KP_BUILD);
    /* The start fly-over draws the 3D on the top and bottom screens in turn: POWCNT1 bit 15 flips
     * every frame and the other screen shows a capture. The PSP shows the top screen's view full
     * screen, with its 2D layers, and keeps it through the bottom screen's frames (design/SPEC.md,
     * screen 08). */
    static u16 pow_prev;
    static int flips;
    u16 pow = IO16(0x304);
    flips = ((pow ^ pow_prev) & 0x8000) ? (flips < 8 ? flips + 1 : 8) : 0;
    pow_prev = pow;
    int fly = flips >= 2 && (IO32(0) & 0x108) == 0x108 && g_2d_ge && g_2d_overlay == 1;
    {
        extern int g_gx_skip_draw;
        int skipped_prev = g_gx_skip_draw; /* the frame just run made no picture: nothing new to build */
        g_gx_skip_draw = skip_next_draw;   /* pacing mode 2: the coming frame's vertex work goes */
        skip_next_draw = 0;
        if (g_gx_skip_draw) pace_skipped++;
        if (skipped_prev) {
            u64 now = sceKernelGetSystemTimeWide();
            t_total += now - t_frame_start; /* (the window's time keeps every guest frame) */
            t_frame_start = now;
            t_prev_frame = now;
            kp_mark(KP_GAME);
            return;
        }
    }
    if (fly && !(pow & 0x8000)) {
        hold_frame = 1;
        t_frame_start = sceKernelGetSystemTimeWide();
        kp_mark(KP_GAME);
        return;
    }
    {
        extern void ui_places_prepare(void);
        ui_places_prepare(); /* the race HUD's places column, recorded as a sub-list when it changed (ui.c) */
    }
    /* the 2D pictures and the frame's 3D data were written through the data cache; the GE reads RAM
     * (PPSSPP hides this, a real PSP shows garbage) */
    sceKernelDcacheWritebackAll();
    gelist_i ^= 1;
    /* the list is built whole and queued at the end (GU_SEND): in direct mode every draw call
     * would move the GE's stall address, a kernel call each */
    if (ge_direct) {
        sceGuStart(GU_DIRECT, gelist[gelist_i]);
        sceGuDrawBufferList(GU_PSM_5650, fb_draw, BUF_W); /* (libgu's own draw buffer is not rotated any more) */
    } else {
        sceGuStart(GU_SEND, gelist[gelist_i]);
        sceGuDrawBufferList(GU_PSM_5650, fb_draw, BUF_W);
    }
    sceGuEnable(GU_SCISSOR_TEST); /* per libgu context: sceGuScissor sends nothing until this */
    sceGuScissor(0, 0, 480, 272);
    sceGuClearColor(0xFF000000);
    sceGuClearDepth(0);
    sceGuClear(GU_COLOR_BUFFER_BIT | GU_DEPTH_BUFFER_BIT | GU_FAST_CLEAR_BIT);
    {
        extern int g_r3d_log, g_gx_log;
        g_r3d_log = pause_at && g_frame + 1 == pause_at;
        if (pause_at && g_frame + 2 == pause_at) g_gx_log = 8; /* the next frame's polygons */
    }
    if (fly) {
        const Place *p = g_wide ? &race_wide : &race_place;
        bg_ge_begin();
        scissor_place(p);
        if (g_wide) { /* the 3D across the 16:9 screen, the engine's 2D (the course's name) at its own aspect, centred */
            const Place p2 = {240 - 128 * race_wide.sy, 0, race_wide.sy, race_wide.sy};
            bg_ge_draw(0, &p2, draw_3d_wide);
        } else {
            bg_ge_draw(0, p, draw_3d_layer);
        }
        master_bright(p, 0x000);
    } else if (g_2d_overlay == 1 && !g_2d_obj_only && g_2d_ge && !two_screens && ui_menu_draw(draw_3d_layer)) {
        /* menus on one screen, native layer (ui.c) */
    } else if (g_2d_overlay == 1 && !g_2d_obj_only && g_2d_ge) {
        /* menus on the GE: both screens, each engine's layers back to front with the 3D in its place */
        int main_top = IO16(0x304) & 0x8000;
        const Place *pm = main_top ? &menu_left : &menu_right, *ps = main_top ? &menu_right : &menu_left;
        bg_ge_begin();
        scissor_place(pm);
        bg_ge_draw(0, pm, draw_3d_layer);
        master_bright(pm, 0x000);
        scissor_place(ps);
        bg_ge_draw(1, ps, 0);
        master_bright(ps, 0x1000);
    } else if (g_2d_overlay == 1 && !g_2d_obj_only) {
        /* menus, software 2D (mkds_soft2d): the main engine's layers behind the 3D layer, the 3D, the
         * ones in front */
        int main_top = IO16(0x304) & 0x8000;
        const Place *pm = main_top ? &menu_left : &menu_right, *ps = main_top ? &menu_right : &menu_left;
        scissor_place(pm);
        if (g_2d_back_flat) fill_place(pm, c555_8888(g_screen_back[0][0]));
        else draw_picture(&g_screen_back[0][0], pm, 0);
        u32 dc = IO32(0);
        if ((dc & 8) && (dc & 0x100)) {
            u32 cc = r3d_ge_clear_color();
            if (cc >> 24) fill_place(pm, cc | 0xFF000000u); /* rear plane, unless it is transparent */
            r3d_ge_draw(pm->sx, pm->sy, pm->x, pm->y);
        }
        draw_picture(&g_screen[0][0][0], pm, 1);
        master_bright(pm, 0x000);
        scissor_place(ps);
        draw_picture(&g_screen[1][0][0], ps, 0);
    } else {
        /* race: the top screen alone, 3D and sprites on the GE */
        const Place *p = g_wide ? &race_wide : &race_place;
        scissor_place(p);
        fill_place(p, r3d_ge_clear_color() | 0xFF000000u); /* not sceGuClear: its strips pass the scissor */
        u64 ta = sceKernelGetSystemTimeWide();
        r3d_ge_draw(p->sx, p->sy, p->x, p->y);
        u64 tb = sceKernelGetSystemTimeWide();
        if (g_2d_obj_only && g_2d_overlay == 1 && !hud_off) {
            PROF_SCOPE(PROF_OBJ);
            if (g_wide && ui_scene() != 2) {
                /* 3D and sprites outside a race (the cup's ceremony, the ending): the sprites at their
                 * own aspect, centred, not pinned to the race HUD's corners */
                obj_ge_draw(p->sy, p->sy, 240 - 128 * p->sy);
            } else if (g_wide) {
                int ui_race_hide_objs(void);
                u64 h0 = sceKernelGetSystemTimeWide();
                if (!ui_race_hide_objs()) obj_ge_draw_hud(p->sy); /* not under our time trials finish panel (ui.c) */
                t_hud[2] += sceKernelGetSystemTimeWide() - h0;
                race_hud_wide();
                h0 = sceKernelGetSystemTimeWide();
                ui_race_post(draw_3d_layer); /* the game's menu after the finish (ui.c) */
                void ui_leave_card(void); /* online: START opens "LEAVE THE RACE?" (ui.c), over both */
                ui_leave_card();
                t_hud[3] += sceKernelGetSystemTimeWide() - h0;
            } else {
                obj_ge_draw(p->sx, p->sy, p->x);
            }
            PROF_END();
        }
        u64 tc = sceKernelGetSystemTimeWide();
        t_dbg[0] += ta - t0, t_dbg[1] += tb - ta, t_dbg[2] += tc - tb;
        master_bright(p, 0x000);
    }
    sceGuScissor(0, 0, 480, 272);
    int used = sceGuCheckList();
    if (used > list_peak) {
        list_peak = used;
        if (used > GELIST_BYTES * 3 / 4) plat_log("GE list: %d bytes used of %d\n", used, GELIST_BYTES);
    }
    sceGuFinish();
    static PspGeContext ge_ctx;
    ge_done_us = 0;
    ge_sent_us = sceKernelGetSystemTimeLow();
    if (!ge_direct) sceGuSendList(GU_TAIL, gelist[gelist_i], &ge_ctx);
    ge_busy = 1;
    list_frame = g_frame;
    t_build += sceKernelGetSystemTimeWide() - t0;
    kp_mark(KP_GAME);
    if (ge_serial) ge_present();
    stat_tris += g_r3d_tris;
    stat_batches += g_r3d_batches;
    t_total += sceKernelGetSystemTimeWide() - t_frame_start;
    {
        /* the longest gap between two frames in the window: the stutters an average hides */
        u64 now = sceKernelGetSystemTimeWide(), t_prev = t_prev_frame;
        if (t_prev && now - t_prev > t_worst) t_worst = now - t_prev;
        /* the frames behind the average: how many missed one VBlank (17.5-34 ms) or more (over 34 ms),
         * and in a race each frame over 40 ms with where the player's kart was (the player: the worst stretch
         * is where the snowballs roll, which window means hid) */
        if (t_prev) {
            u64 d = now - t_prev;
            if (d > 34000) win_slow2++;
            else if (d > 17500) win_slow1++;
            static u32 spikes;
            if (d > 40000 && spikes < 4000 && (s16)rd16(0x021653BAu) == 2) {
                u32 karts = rd32(0x0217ACF8u);
                if ((karts >> 22) == 8) spikes++, plat_log("spike f%u %.1f ms at x %d z %d\n", g_frame, d / 1000.0, (s32)rd32(karts + 0x80) >> 12, (s32)rd32(karts + 0x88) >> 12);
            }
        }
        t_prev_frame = now;
    }
#ifdef RT_PROFILE
    { /* the profile's zones on DK Pass (his drive, 21.10): 1 the valley where the snowballs roll (30 fps
       * there), 2 the straights he gets 60 on, 0 the rest; other courses count as 0 */
        extern volatile u32 g_prof_zone;
        u32 karts = rd32(0x0217ACF8u), z = 0;
        if (g_course == 30 && (karts >> 22) == 8 && (s16)rd16(0x021653BAu) == 2) {
            s32 x = (s32)rd32(karts + 0x80) >> 12, zz = (s32)rd32(karts + 0x88) >> 12;
            if (x >= -750 && x <= 600 && zz >= -3100 && zz <= -150) z = 1;
            else if ((x >= 1550 && x <= 2400 && zz >= -2400 && zz <= -1450) || (x >= 600 && x <= 1000 && zz >= -3400 && zz <= -2050) ||
                     (x >= -250 && x <= 150 && zz >= 1900 && zz <= 3300))
                z = 2;
        }
        g_prof_zone = z;
    }
#endif
    if (auto_n > 0 && g_frame % 30 == 0)
        scePowerTick(PSP_POWER_TICK_ALL); /* autoplay: no buttons, so keep the console from its idle states */
    if (++stat_frames == 60) {
        /* game: the guest code and the GX front end; 2d: the software 2D engines; build: this list
         * (texture conversion included); ge: waiting for the GE; vwait: waiting for VBlank */
        u64 parts = g_time_2d + g_time_3d + t_build + t_ge + t_wait;
        u64 g = t_total > parts ? t_total - parts : 0; /* (a wait outside the frame's own span) */
        extern u32 g_gx_cmds;
        plat_log("frame %u ms/frame (avg 60): game %.2f 2d %.2f | build %.2f ge %.2f vwait %.2f | %u tris %u batches"
                 " %u gxcmds %d polys | gpu %.2f exp %d | worst %.1f\n",
                 g_frame, g / 60000.0, g_time_2d / 60000.0, t_build / 60000.0, t_ge / 60000.0, t_wait / 60000.0,
                 stat_tris / 60, stat_batches / 60, g_gx_cmds / 60, r3d_ge_pending_polys(), t_gpu / 60000.0, ge_exp_cur,
                 t_worst / 1000.0);
        { /* the player's kart and race progress, so a profile shows where it drove (a run stuck on a
           * wall measures nothing of the course: the player) */
            u32 karts = rd32(0x0217ACF8u), res = rd32(0x021755FCu);
            if ((karts >> 22) == 8 && (s16)rd16(0x021653BAu) == 2)
                plat_log("   player at x %d z %d, place %u; frames at 60 %u, at 30 %u, slower %u\n", (s32)rd32(karts + 0x80) >> 12,
                         (s32)rd32(karts + 0x88) >> 12, (res >> 22) == 8 ? rd16(res + 0x50) & 15 : 0, 60 - win_slow1 - win_slow2, win_slow1, win_slow2);
        }
        win_slow1 = win_slow2 = 0;
        {
            static u64 t_win;
            static u32 ticks_win;
            u64 now = sceKernelGetSystemTimeWide();
            u32 ticks = pace_ticks - ticks_win; /* guest frames in the window (a skipped frame builds no list: the
                                                 * window counts built frames, so it holds more guest frames) */
            extern u32 g_r3d_vram_peak, g_r3d_vram_spill;
            static u32 pace_line;
            if (t_win && ticks && (g_pace_ab || auto_n > 0 || pace_line++ % 10 == 0)) /* (every tenth window in a player's session) */
                plat_log("   pacing mode %d: %u guest frames, %.2f ms each (game speed %u%%), pictures shown %u (queued %u), skipped %u, waited %u; "
                         "VRAM textures peak %u KB, spilled %u KB\n", g_pace, ticks, (now - t_win) / 1000.0 / ticks,
                         (u32)((u64)ticks * 16667 * 100 / (now - t_win)), pace_shown, pace_queued, pace_skipped, pace_waited,
                         g_r3d_vram_peak >> 10, g_r3d_vram_spill >> 10);
            t_win = now;
            ticks_win = pace_ticks;
            pace_shown = pace_queued = pace_skipped = pace_waited = 0;
            g_r3d_vram_spill = 0;
        }
        if (g_native_ab || g_hud_ab || g_imm_ab || g_icinv_ab || g_geclip_ab) { /* the window just logged ran as said; the next windows rotate
                                                   * through every combination of the switches in the A/B: a
                                                   * full factorial, each switch on in half the windows */
            extern int g_gx_imm_vfpu;
            extern int g_icinv_every;
            extern u32 g_icinv_n;
            extern int g_gx_ge_clip;
            extern u32 g_gx_geclip_stat[4], g_r3d_zclip_closer;
            plat_log("   A/B: natives (Terrain, KartTilt) %s (calls: %u native, %u game), HUD %s, immediate vertices %s, I-cache invalidations %u, "
                     "near-plane pieces %s (per frame: GE %u, culled %u, CPU %u, clusters split %u; frames closer %u) in this window\n",
                     g_native_off ? "OFF" : "ON", g_nat_calls[0], g_nat_calls[1], !g_hud_ab ? "as built" : g_hud_alt ? "ALT" : "BASE",
                     g_gx_imm_vfpu ? "VFPU" : "scalar", g_icinv_n, g_gx_ge_clip ? "GE" : "CPU", g_gx_geclip_stat[0] / 60,
                     g_gx_geclip_stat[1] / 60, g_gx_geclip_stat[2] / 60, g_gx_geclip_stat[3] / 60, g_r3d_zclip_closer);
            memset(g_gx_geclip_stat, 0, sizeof g_gx_geclip_stat);
            g_r3d_zclip_closer = 0;
            g_icinv_n = 0;
            g_nat_calls[0] = g_nat_calls[1] = 0;
        }
        t_worst = 0;
        t_gpu = 0;
        if (ge_exp_n) { /* the next window's experiment */
            extern int g_r3d_exp;
            ge_exp_cur = ge_exps[((g_frame + 1) / 60) % ge_exp_n];
            g_r3d_exp = ge_exp_cur & 7;
            hud_off = ge_exp_cur & 8;
        }
        g_gx_cmds = 0;
        /* the renderer's detail lines: each window in test runs (an input script), every tenth in a player's
         * session (a 40-minute session filled the log with them) */
        static u32 detail_window;
        int detail = auto_n > 0 || detail_window++ % 10 == 0;
        extern u32 g_gx_stat[6], g_gx_dl_stat[4];
        if (detail) plat_log("   display list clusters: GE %u, culled %u, CPU %u; lists not cacheable %u\n", g_gx_dl_stat[0] / 60,
                 g_gx_dl_stat[1] / 60, g_gx_dl_stat[2] / 60, g_gx_dl_stat[3] / 60);
        memset(g_gx_dl_stat, 0, sizeof g_gx_dl_stat);
        extern u32 g_gx_dl_why[10];
        if (detail) plat_log("   lists interpreted because: texgen/format %u, shadow %u, toon %u, depth-eq %u, texmtx %u, pos %u, skinned %u; "
                 "lit lists: CPU %u GE %u\n",
                 g_gx_dl_why[0] / 60, g_gx_dl_why[1] / 60, g_gx_dl_why[6] / 60, g_gx_dl_why[7] / 60, g_gx_dl_why[2] / 60,
                 g_gx_dl_why[3] / 60, g_gx_dl_why[8] / 60, g_gx_dl_why[4] / 60, g_gx_dl_why[5] / 60);
        memset(g_gx_dl_why, 0, sizeof g_gx_dl_why);
        if (detail) plat_log("   gx polys: full %u far %u clipped %u culled %u kept %u, vertices %u\n", g_gx_stat[0], g_gx_stat[1],
                 g_gx_stat[2], g_gx_stat[3], g_gx_stat[4], g_gx_stat[5]);
        {
            extern u32 g_gx_tri_why[4];
            if (detail) plat_log("   near the camera, per frame: %u triangles to the GE, clipped on the CPU %u (near plane %u, guard band %u)\n",
                     g_gx_tri_why[3] / 60, (g_gx_tri_why[0] + g_gx_tri_why[1] + g_gx_tri_why[2]) / 60, g_gx_tri_why[0] / 60,
                     g_gx_tri_why[2] / 60);
            memset(g_gx_tri_why, 0, sizeof g_gx_tri_why);
        }
        {
            u32 tn, tb, ta, cn, cus, cw;
            r3d_ge_tex_stats(&tn, &tb, &ta);
            r3d_ge_conv_stats(&cn, &cus, &cw);
            if (detail) plat_log("   textures: %u in the last frame (%u KB), cache %u KB; converted %u (%.1f ms, worst frame %.1f ms)\n",
                     tn, tb / 1024, ta / 1024, cn, cus / 1000.0, cw / 1000.0);
        }
        {
            u32 reused, decoded;
            obj_ge_stats(&reused, &decoded);
            extern void ui_places_stats(u32 *rec, u32 *rep);
            u32 prec, prep;
            ui_places_stats(&prec, &prep);
            u32 hrep, hrec;
            obj_ge_hud_stats(&hrep, &hrec);
            if (detail) plat_log("   sprites per frame: %u reused, %u decoded; build: setup %.2f 3d %.2f sprites %.2f (radar %.2f, "
                     "places and time %.2f, game sprites %.2f, menus %.2f), hud_fast %d; places column recorded %u, replayed %u; "
                     "game sprites recorded %u, replayed %u\n", reused / 60, decoded / 60, t_dbg[0] / 60000.0, t_dbg[1] / 60000.0,
                     t_dbg[2] / 60000.0, t_hud[0] / 60000.0, t_hud[1] / 60000.0, t_hud[2] / 60000.0, t_hud[3] / 60000.0, obj_ge_hud_fast(), prec, prep,
                     hrec, hrep);
            memset(t_dbg, 0, sizeof t_dbg);
            memset(t_hud, 0, sizeof t_hud);
        }
        if (g_native_ab || g_hud_ab || g_imm_ab || g_icinv_ab || g_geclip_ab) { /* the next window's A/B combination (after this window's detail lines,
                                                   * which describe the window just logged) */
            extern int g_gx_imm_vfpu;
            static u32 ab_w;
            ab_w++;
            int bit = 0;
            if (g_native_ab) g_native_off = (int)((ab_w >> bit++) & 1);
            if (g_hud_ab) g_hud_alt = (int)((ab_w >> bit++) & 1);
            if (g_imm_ab) g_gx_imm_vfpu = (int)((ab_w >> bit++) & 1);
            if (g_icinv_ab) {
                extern int g_icinv_every;
                g_icinv_every = ((ab_w >> bit++) & 1) ? g_icinv_n_set : 0;
            }
            if (g_geclip_ab) {
                extern int g_gx_ge_clip;
                g_gx_ge_clip = (int)((ab_w >> bit++) & 1);
            }
        }
        if (g_pace_ab) { /* the three pacing modes in turn, a window each (windows are 60 built frames) */
            static u32 win_no;
            int m = (int)(++win_no % 3);
            if (m != g_pace) pace_synced = 0; /* (mode 2's clock starts over: no debt from the other modes' VBlanks) */
            g_pace = m;
        }
        memset(g_gx_stat, 0, sizeof g_gx_stat);
        t_total = t_build = t_ge = t_wait = 0;
        g_time_2d = g_time_3d = 0;
        stat_frames = stat_tris = stat_batches = 0;
        static u32 prof_window; /* every 600 frames (the fly-over's held frames shift the 60-frame windows) */
        if (g_frame / 3600 != prof_window) prof_window = g_frame / 3600, prof_report(); /* (once a minute: the report
                                                                                      * itself takes ~50 ms, a hitch) */
        kp_report();
    }
    t_frame_start = sceKernelGetSystemTimeWide(); /* the stats above stay out of the frame times */
}

/* --- profiler: a high-priority thread samples the running guest function ---------------------- */

static int prof_thread(SceSize args, void *argp) {
    for (;;) {
        sceKernelDelayThread(500);
        prof_sample();
    }
    return 0;
}

/* --- entry -------------------------------------------------------------------------------------- */

static int exit_callback(int a, int b, void *c) {
    save_at_exit();
    heap_report();
    log_flush();
    sceKernelExitGame();
    return 0;
}

static int power_callback(int unknown, int flags, void *arg) {
    if (flags & PSP_POWER_CB_SUSPENDING) plat_log("power: going to sleep at frame %u\n", g_frame);
    if (flags & PSP_POWER_CB_RESUMING) plat_log("power: waking up at frame %u\n", g_frame);
    if (flags & PSP_POWER_CB_RESUME_COMPLETE) {
        resumes++;
        plat_log("power: awake at frame %u (resume %d)\n", g_frame, resumes);
    }
    return 0;
}

/* --- watchdog: a thread above the game's that notes when no frame has been shown for 8 s (a hang
 * after sleep, a GE list that never ends) with what the main thread waits on and the GE's state, and
 * writes the log then, unless an image read is what takes long (the Go's known 30 s read: a write
 * would queue behind it and add its own). The game goes on if it was only slow. ----------------- */

static int watchdog_thread(SceSize args, void *argp) {
    u32 last = wd_frames;
    int still = 0, resume_logged = 0, awake_s = 0;
    for (;;) {
        sceKernelDelayThread(1000 * 1000);
        u32 f = wd_frames;
        /* after waking, once frames have run for 3 s again (the storage is back): the log written
         * once, from this thread, so a crash later in the session still leaves the sleep and the wake
         * on the card (the log otherwise reaches it only at exit; the wake crash of run 18 left none) */
        if (resumes != resume_logged) {
            if (f == last) awake_s = 0;
            else if (++awake_s >= 3 && !rom_reading) { /* (not behind an image read: the next second) */
                resume_logged = resumes, awake_s = 0;
                plat_log("power: log written after waking (resume %d, frame %u)\n", resumes, g_frame);
                log_flush();
            }
        }
        if (f != last) {
            last = f, still = 0;
            continue;
        }
        if (++still != 8) continue;
        SceKernelThreadInfo th;
        memset(&th, 0, sizeof th);
        th.size = sizeof th;
        sceKernelReferThreadStatus(main_thid, &th);
        int reading = rom_reading;
        plat_log("watchdog: no new frame for 8 s at frame %u (resumes %d)%s: main thread status %u, wait type %u "
                 "on %08X; GE %d\n", g_frame, resumes, reading ? ", an image read in progress" : "", th.status,
                 th.waitType, (u32)th.waitId, sceGeDrawSync(1));
        if (!reading && g_frame) log_flush(); /* (never at boot: a write then queues behind the flash's first-access wait) */
    }
    return 0;
}

static int callback_thread(SceSize args, void *argp) {
    int cb = sceKernelCreateCallback("exit", exit_callback, 0);
    sceKernelRegisterExitCallback(cb);
    int pcb = sceKernelCreateCallback("power", power_callback, 0);
    if (scePowerRegisterCallback(-1, pcb) < 0) scePowerRegisterCallback(0, pcb);
    sceKernelSleepThreadCB();
    return 0;
}

/* the boot screen's spinner: turns while the boot's file reads block the main thread */
static void stall_dots(int phase);
static int boot_spin_thread(SceSize args, void *argp) {
    boot_spin_running = 1;
    static const char ch[4] = {'|', '/', '-', '\\'};
    for (int i = 0; boot_spin_on; i++) {
        pspDebugScreenSetXY(33, 17);
        pspDebugScreenPrintf("%c", ch[i & 3]);
        sceKernelDelayThread(150 * 1000);
    }
    boot_spin_running = 0;
    /* then for the whole game: loading dots in the corner of the frame on screen whenever no new
     * frame has come for 300 ms (course loads, long transitions: the main thread is busy, not us) */
    u32 last = wd_frames;
    for (int still = 0, phase = 0;;) {
        sceKernelDelayThread(100 * 1000);
        u32 f = wd_frames;
        if (f != last || stall_dots_off || !f) {
            last = f, still = 0;
            continue;
        }
        if (++still >= 3) stall_dots(phase++);
    }
    return 0;
}


/* the image is there and is the one the game code was translated from: Mario Kart DS (USA), game code
 * AMCE, version 0, its ARM9 program 947508 bytes */
static void check_image(void) {
    char where[300];
    snprintf(where, sizeof where, "%s/", game_dir);
    rom_reading = 1; /* (the first access to the flash can wait ~30 s: the watchdog must not write meanwhile) */
    SceUID fd = rom_open();
    if (fd < 0) rom_reading = 0, user_stop("GAME IMAGE NOT FOUND", "Put your Mario Kart DS (USA) image here as mkds.nds:", where, 0);
    u8 h[0x30];
    int n = sceIoRead(fd, h, sizeof h);
    sceIoClose(fd);
    rom_reading = 0;
    u32 arm9 = n == (int)sizeof h ? (u32)h[0x2C] | (u32)h[0x2D] << 8 | (u32)h[0x2E] << 16 | (u32)h[0x2F] << 24 : 0;
    if (n != (int)sizeof h || memcmp(h + 0x0C, "AMCE", 4))
        user_stop("THIS IS NOT MARIO KART DS (USA)", "PortableKart needs the USA version of Mario Kart DS,",
                  "named mkds.nds, in", where);
    if (h[0x1E] != 0 || arm9 != 947508)
        user_stop("UNSUPPORTED MARIO KART DS REVISION", "This Mario Kart DS (USA) image is a different revision.",
                  "PortableKart needs the original (version 0) release, in", where);
}

#ifdef RT_PROFILE
/* mkds_eftest in the profile icon's folder: at each stage of the boot the main icon's image on the Go's
 * internal storage is opened and read at the places the game's own reads waited 30 s (the Go run of 26.11:
 * the first 64 KB after a seek, at 0x160000 twice and at 0x1720000; the Mac reads the same file with no
 * wait, so the storage is sound and something of ours stands in its driver's way). A stage ends at its
 * first slow piece (one wait of 30 s at most); the log says at which stage the wait first comes. */
static void eftest(const char *stage) {
    static int on = -1;
    if (on < 0) {
        SceUID sw = sceIoOpen("ef0:/PSP/GAME/MKDSPROF/mkds_eftest", PSP_O_RDONLY, 0);
        on = sw >= 0;
        if (sw >= 0) sceIoClose(sw);
    }
    if (!on) return;
    static u8 buf[0x10000] __attribute__((aligned(64)));
    static const u32 at[] = {0x160000u, 0x1720000u, 0x400000u, 0x1000000u, 0x160000u};
    u64 t0 = sceKernelGetSystemTimeWide();
    SceUID fd = sceIoOpen("ef0:/PSP/GAME/MKDS/mkds.nds", PSP_O_RDONLY, 0);
    u64 topen = sceKernelGetSystemTimeWide() - t0;
    if (fd < 0) {
        plat_log("eftest %s: no image on ef0 (%08X)\n", stage, (u32)fd);
        return;
    }
    u32 worst = 0, worst_at = 0, pieces = 0;
    int slow = 0;
    for (u32 i = 0; i < sizeof at / sizeof at[0] && !slow; i++) {
        u64 s0 = sceKernelGetSystemTimeWide();
        sceIoLseek32(fd, (int)at[i], PSP_SEEK_SET);
        u32 seek = (u32)(sceKernelGetSystemTimeWide() - s0);
        for (int k = 0; k < 4 && !slow; k++) {
            u64 c0 = sceKernelGetSystemTimeWide();
            int r = sceIoRead(fd, buf, sizeof buf);
            u32 dt = (u32)(sceKernelGetSystemTimeWide() - c0);
            pieces++;
            if (dt > worst) worst = dt, worst_at = at[i] + (u32)k * 0x10000u;
            if (dt > 500000 || seek > 500000 || r != (int)sizeof buf) {
                slow = 1;
                plat_log("eftest %s: SLOW piece at %08X: seek %.1f ms, read %.1f ms (%d)\n", stage, at[i] + (u32)k * 0x10000u, seek / 1000.0, dt / 1000.0, r);
            }
        }
    }
    sceIoClose(fd);
    plat_log("eftest %s: %s; open %.1f ms, %u pieces, the longest %.1f ms at %08X (thread %08X, priority %d)\n", stage, slow ? "WAITED" : "clean",
             topen / 1000.0, pieces, worst / 1000.0, worst_at, (u32)sceKernelGetThreadId(), sceKernelGetThreadCurrentPriority());
}
#endif

int main(int argc, char **argv) {
    RAM_BIAS_INIT();
    t_main = sceKernelGetSystemTimeWide();
    main_thid = sceKernelGetThreadId();
    eftest("1 first thing in main");
    SceUID th = sceKernelCreateThread("exit_cb", callback_thread, 0x11, 0x4000, 0, 0);
    if (th >= 0) sceKernelStartThread(th, 0, 0);
    SceUID wd = sceKernelCreateThread("watchdog", watchdog_thread, 0x12, 0x4000, 0, 0);
    if (wd >= 0) sceKernelStartThread(wd, 0, 0);
    save_sema = sceKernelCreateSema("save", 0, 0, 1, 0);
    SceUID sv = sceKernelCreateThread("save", save_thread, 0x30, 0x4000, 0, 0);
    if (sv >= 0) sceKernelStartThread(sv, 0, 0);
    eftest("2 our threads started (exit, watchdog, save)");
    scePowerSetClockFrequency(333, 333, 166);
    BOOT_MARK("clock");
    eftest("3 clock set to 333/166");
    heap_size();
    pspSdkDisableFPUExceptions();
    if (argc > 0 && argv[0]) {
        const char *slash = strrchr(argv[0], '/');
        if (slash && slash - argv[0] < (int)sizeof game_dir - 1) {
            memcpy(game_dir, argv[0], slash - argv[0]);
            game_dir[slash - argv[0]] = 0;
        }
    }
    plat_log("mkds-psp: boot from %s (external power %d, charging %d)\n", game_dir, scePowerIsPowerOnline(),
             scePowerIsBatteryCharging());
    /* something on the screen at once: the first flash access can take ~30 s on a PSP Go (all of
     * video memory black first: the debug screen clears only its own buffer) */
    memset((void *)(0x44000000u), 0, 2u << 20);
    sceKernelDcacheWritebackAll();
    pspDebugScreenInit();
    pspDebugScreenSetBackColor(0xFF000000u);
    pspDebugScreenSetTextColor(0xFFFFFFFFu);
    pspDebugScreenClear();
    pspDebugScreenSetXY(24, 15);
    pspDebugScreenPrintf("PortableKart");
    pspDebugScreenSetXY(25, 17);
    pspDebugScreenSetTextColor(0xFFA0A0A0u);
    pspDebugScreenPrintf("LOADING");
    SceUID spin = sceKernelCreateThread("boot_spin", boot_spin_thread, 0x18, 0x1000, 0, 0);
    if (spin >= 0) sceKernelStartThread(spin, 0, 0);
    /* an audio channel for the whole game, sound or silence (audio.c). The Go runs: an image read now
     * and then waited exactly 30 s, never in the sound test build, whose sound thread kept the output
     * busy from boot: with every thread of ours asleep during a read and no sound going out, the
     * read's completion waited for a 30 s timeout */
    eftest("4 debug screen and boot spinner");
    psp_audio_boot();
    eftest("5 audio channel open");
    eftest("5a game folder read");
    crash_start();
    eftest("5b microphone thread");
    void psp_mic_start(int test);
    psp_mic_start(read_number_file("mkds_mic_test") != 0);
    BOOT_MARK("crash");
    eftest("5c game image");
    check_image();
    if (game_file("mkds_readtest")) { /* how fast the console reads a big file: the EBOOT itself */
        char path[300];
        snprintf(path, sizeof path, "%s/EBOOT.PBP", game_dir);
        SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        u8 *b = memalign(64, 256 << 10);
        if (fd >= 0 && b) {
            u64 t0 = sceKernelGetSystemTimeWide();
            u32 total = 0;
            int n;
            while ((n = sceIoRead(fd, b, 256 << 10)) > 0) total += (u32)n;
            u64 dt = sceKernelGetSystemTimeWide() - t0;
            plat_log("read test: EBOOT.PBP, %u bytes in %.0f ms (%.1f MB/s)\n", total, dt / 1000.0, total / (dt + 1.0));
        }
        if (fd >= 0) sceIoClose(fd);
        free(b);
        BOOT_MARK("readtest");
    }
    {
        eftest("5d VFPU test");
        extern void gx_vfpu_selftest(void);
        gx_vfpu_selftest();
    }
    BOOT_MARK("selftest");
    eftest("5e buffers");
    {
        extern void obj_ge_alloc(void), bg_ge_alloc(void), radar_alloc(void), hud_up_alloc(void);
        for (int i = 0; i < 2; i++) gelist[i] = big_alloc((u32)GELIST_BYTES);
        save_snap = g_low_mem ? g_save : big_alloc(SNAP_BYTES); /* (written after a second without changes: the copy only guards that) */
        obj_ge_alloc(), bg_ge_alloc(), radar_alloc(), hud_up_alloc();
        plat_log("memory: heap %u KB, %u KB outside it%s\n", heap_kb, (u32)sceKernelTotalFreeMemSize() >> 10, g_low_mem ? " (low memory)" : "");
    }
    eftest("5f graphics");
    boot_spin_on = 0; /* the GE takes the screen over */
    while (boot_spin_running) sceKernelDelayThread(10 * 1000);
    ge_init();
    BOOT_MARK("ge");
    eftest("6 GE started");
    {
        extern void r3d_pack_scan(void);
        r3d_pack_scan();
    }
    BOOT_MARK("pack");
    g_gx_hw_transform = 1;
    {
        extern int g_gx_no_dyn;
        g_gx_no_dyn = read_number_file("mkds_no_dyn") != 0;
        extern int g_gx_hw_light;
        g_gx_hw_light = read_number_file("mkds_cpu_light") == 0; /* mkds_cpu_light: lighting on the CPU only */
    }
    {
        char path[300];
        snprintf(path, sizeof path, "%s/mkds_no_hwtl", game_dir);
        SceUID fd = game_file("mkds_no_hwtl") ? sceIoOpen(path, PSP_O_RDONLY, 0) : -1;
        if (fd >= 0) {
            sceIoClose(fd);
            g_gx_hw_transform = 0; /* everything through the CPU vertex path (comparison switch) */
            plat_log("mkds_no_hwtl: display lists interpreted on the CPU\n");
        }
    }
    kprof_start();
    eftest("7 kernel profiler module");
#ifdef RT_PROFILE
    {
        SceUID pt = sceKernelCreateThread("prof", prof_thread, 0x10, 0x2000, 0, 0);
        if (pt >= 0) sceKernelStartThread(pt, 0, 0);
        plat_log("profiler on\n");
    }
#endif
    eftest("8 profiler thread running");
    g_2d_overlay = 1;
    pause_at = read_number_file("mkds_pause_at");
    ge_direct = read_number_file("mkds_ge_direct") != 0;
    {
        extern int g_gx_no_split, g_gx_skip_shadow;
        g_gx_no_split = read_number_file("mkds_no_split") != 0;
        if (read_number_file("mkds_shadow_work")) g_gx_skip_shadow = 0;
    }
    exit_at = read_number_file("mkds_exit_at");
    shot_from = read_number_file("mkds_shot_from");
    g_course = read_number_file("mkds_course");
    g_native_ab = (int)read_number_file("mkds_native_ab");
    g_hud_ab = (int)read_number_file("mkds_hud_ab");
    {
        extern int g_gx_imm_vfpu;
        g_imm_ab = (int)read_number_file("mkds_imm_ab"); /* profile A/B: immediate vertices through the VFPU by window */
        g_gx_imm_vfpu = (int)read_number_file("mkds_imm_vfpu"); /* (1: the whole run) */
        g_icinv_ab = (int)read_number_file("mkds_icinv_ab"); /* profile A/B: the I-cache invalidated every N GX commands (N, default 5) by window */
        g_icinv_n_set = g_icinv_ab > 1 ? g_icinv_ab : 5;
        extern int g_gx_ge_clip;
        g_geclip_ab = (int)read_number_file("mkds_geclip_ab"); /* profile A/B: pieces crossing the near plane clipped by the GE, by window */
        g_pace = game_file("mkds_pace") ? (int)read_number_file("mkds_pace") : 1; /* frame pacing mode (ge_present):
                                                                                      * 1, free-running, unless the file says (Go drive m78: 96% speed, 56 pictures a
                                                                                      * second on DK Pass against 62% and 35 with 0) */
        g_pace_ab = (int)read_number_file("mkds_pace_ab");     /* the three modes by window */
        g_gx_ge_clip = (int)read_number_file("mkds_geclip"); /* (1: the whole run) */
    } /* profile A/B: g_hud_alt (the HUD's alternative drawing) every other (pair of) window(s) */ /* profile A/B: Terrain and KartTilt natives off every other window */
    /* one screen, 16:9 (docs/design/SPEC.md); mkds_43: the race 4:3 between bars and the menus as
     * both DS screens side by side, for comparison */
    g_wide = read_number_file("mkds_43") == 0;
    two_screens = !g_wide;
    {
        extern int g_tex_32, g_tex_noswz, g_tex_ram, g_tex_nopal, g_tex_nomip, g_tex_lod;
        g_tex_lod = (int)read_number_file("mkds_tex_lod");
        g_tex_nopal = read_number_file("mkds_tex_nopal") != 0;
        g_tex_nomip = read_number_file("mkds_tex_nomip") != 0;
        g_tex_32 = read_number_file("mkds_tex_32") != 0;
        g_tex_noswz = read_number_file("mkds_tex_noswz") != 0;
        g_tex_ram = read_number_file("mkds_tex_ram") != 0;
    }
    g_g3d = read_number_file("mkds_game_g3d") == 0; /* models walked natively unless mkds_game_g3d */
    {
        extern int g_no_sub_ui;
        /* the bottom screen's race UI off (subui.c): nothing shows it on one screen; the 4:3
         * two-screen mode (mkds_43) needs it */
        g_no_sub_ui = read_number_file("mkds_43") == 0;
        extern int g_cpu_player;
        g_cpu_player = game_file("mkds_cpu_player");
        extern int g_no_sound_frame;
        g_no_sound_frame = !game_file("mkds_sound_frame"); /* no audio: the ARM9 sound update off (subui.c) */
        /* native sound (audio.c) is on unless the switch file mkds_no_sound is next to the EBOOT */
        if (!game_file("mkds_no_sound") && psp_audio_enable()) g_no_sound_frame = 0;
        if (game_file("mkds_snd_stress")) { /* the sound's stress test, "ms/N" (snd.c) */
            char p[300];
            snprintf(p, sizeof p, "%s/mkds_snd_stress", game_dir);
            psp_snd_stress_file(p);
        }
#ifdef MKDS_ME
        if (game_file("mkds_me")) {
            extern void psp_me_probe(const char *dir);
            log_flush(); /* (on the card first, in case the ME start hangs the console) */
            psp_me_probe(game_dir);
        }
#endif
        if (read_number_file("mkds_gx_now")) g_gx_defer = 0; /* GX commands run as they come (A/B switch) */
    }
    ge_exp_n = (int)read_number_file("mkds_ge_exp");
    if (ge_exp_n > 5) ge_exp_n = 5;
    {
        char path[300];
        snprintf(path, sizeof path, "%s/mkds_soft2d", game_dir);
        SceUID fd = game_file("mkds_soft2d") ? sceIoOpen(path, PSP_O_RDONLY, 0) : -1;
        g_2d_ge = fd < 0; /* menus' BG layers on the GE unless mkds_soft2d is there */
        if (fd >= 0) {
            sceIoClose(fd);
            plat_log("mkds_soft2d: menus through the software 2D engines\n");
        }
    }
    {
        char path[300];
        snprintf(path, sizeof path, "%s/mkds_ge_serial", game_dir);
        SceUID fd = game_file("mkds_ge_serial") ? sceIoOpen(path, PSP_O_RDONLY, 0) : -1;
        if (fd >= 0) {
            sceIoClose(fd);
            ge_serial = 1;
            plat_log("mkds_ge_serial: waiting for the GE every frame\n");
        }
    }
    {
        char path[300];
        snprintf(path, sizeof path, "%s/mkds_shot_every", game_dir);
        SceUID fd = game_file("mkds_shot_every") ? sceIoOpen(path, PSP_O_RDONLY, 0) : -1;
        if (fd >= 0) {
            char t[16] = {0};
            sceIoRead(fd, t, 15);
            sceIoClose(fd);
            shot_every = (u32)atoi(t);
            plat_log("screen dumps every %u frames\n", shot_every);
        }
    }
    {
        char path[300];
        snprintf(path, sizeof path, "%s/mkds_no2d", game_dir);
        SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
        if (fd >= 0) {
            sceIoClose(fd);
            g_2d_overlay = 2; /* skip the 2D compositor entirely (measurement switch) */
            plat_log("mkds_no2d: 2D layers off\n");
        }
    }
    BOOT_MARK("switches");
    t_frame_start = t_boot = sceKernelGetSystemTimeWide();
    boot_run();
    return 0;
}
