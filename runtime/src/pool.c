/* The big working buffers (the 3D frame's lists, the GE's lists, sprite and tile textures), taken once
 * at boot instead of lying in the program: first from the hole between main RAM and DTCM in the guest
 * window (cpu.h GuestWindow: 3.9 MB no guest address is mapped to), then from the heap. On a PSP-1000
 * (g_low_mem: 24 MB for everything) their owners ask for less. */
#ifdef __psp__
#include <malloc.h>
#endif
#include <stdlib.h>
#include <string.h>
#include "rt.h"

int g_low_mem;
static u32 used, spilled;

void *big_alloc(u32 size) {
    size = (size + 63) & ~63u;
    if (size <= sizeof g_win.gap - used) {
        void *p = g_win.gap + used;
        used += size;
        return p; /* (the program's memory starts zeroed) */
    }
    spilled += size;
#ifdef __psp__
    void *p = memalign(64, size);
#else
    void *p = 0;
    if (posix_memalign(&p, 64, size)) p = 0;
#endif
    if (!p) plat_fatal("no memory for the game's buffers");
    return memset(p, 0, size);
}

void big_report(void) { plat_log("buffers: %u KB in the window's hole, %u KB on the heap%s\n", used >> 10, spilled >> 10, g_low_mem ? "; low memory" : ""); }
