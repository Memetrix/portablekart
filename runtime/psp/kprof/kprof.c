/* A small kernel module for the profiler build: the Allegrex's hardware event counters (cycles,
 * instruction and data cache misses, stall cycles) live at 0xBC400000, kernel memory, so the game
 * (a user-mode EBOOT) reads them through these two syscall exports. Loaded only when the switch file
 * mkds_kprof sits next to the EBOOT (PPSSPP has no such hardware). */
#include <pspkernel.h>
#include <pspsdk.h>

PSP_MODULE_INFO("MkdsKprof", 0x1006, 1, 0);
PSP_NO_CREATE_MAIN_THREAD();

#define REGS ((volatile u32 *)0xBC400000)
#define NREGS 21

int kprof_enable(int on) {
    u32 k1 = pspSdkSetK1(0);
    REGS[0] = on ? 1 : 0;
    __asm__ volatile("sync");
    pspSdkSetK1(k1);
    return NREGS;
}

/* the 21 registers (enable, then the counters in the order of PspDebugProfilerRegs) into out */
int kprof_read(u32 *out) {
    u32 k1 = pspSdkSetK1(0);
    u32 v[NREGS];
    for (int i = 0; i < NREGS; i++) v[i] = REGS[i];
    pspSdkSetK1(k1);
    for (int i = 0; i < NREGS; i++) out[i] = v[i];
    return NREGS;
}

int module_start(SceSize args, void *argp) { return 0; }
int module_stop(SceSize args, void *argp) { return 0; }
