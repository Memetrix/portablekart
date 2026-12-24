/* me.prx: the Media Engine probe (the "PortableKart ME probe" build, switch file mkds_me). A kernel
 * module, as kprof.prx: it copies a tiny loop to the ME's reset vector and releases the ME from reset,
 * through the system registers directly (the 6.6x firmware's sysreg exports are not in our SDK). The
 * loop counts in a word of main RAM; the game checks that it moves (runtime/psp/audio.c). Registers
 * after the community's documentation (psdevwiki "Hardware Registers"): 0xBC10004C bit 2 holds the
 * ME in reset while set; 0xBC100050 bit 0 is the ME's bus clock. Nothing here is checked in PPSSPP,
 * which does not run the ME. */
#include <pspkernel.h>
#include <pspsdk.h>
#include <string.h>

PSP_MODULE_INFO("MkdsMe", 0x1006, 1, 0);
PSP_NO_CREATE_MAIN_THREAD();

extern char me_stub[], me_stub_end[];

#define RESET (*(volatile u32 *)0xBC10004C)
#define BUSCLK (*(volatile u32 *)0xBC100050)
#define ME_VEC ((volatile u32 *)0xBFC00000)

#include <pspsysreg.h>
/* counter: a 64-byte aligned word of the EBOOT's (user address); returns 0, or <0 when refused.
 * mode 1: the registers directly (bus clock, a reset pulse); mode 2: the SDK's own order through the
 * kernel's sysreg functions (reset held, bus clock, reset released, the VME's reset released), as the
 * SDK's ME sample does. One launch tries 1, then 2 if the counter does not move (runtime/psp/audio.c). */
int me_probe_start(u32 counter, int mode) {
    u32 k1 = pspSdkSetK1(0);
    if ((counter & 63) || counter < 0x08800000 || counter >= 0x0A000000) {
        pspSdkSetK1(k1);
        return -1;
    }
    u32 n = (u32)(me_stub_end - me_stub);
    memcpy((void *)ME_VEC, me_stub, n);
    memcpy((void *)(ME_VEC + 0x10), me_stub, n);
    ME_VEC[0x20] = 0xA0000000u | (counter & 0x1FFFFFFF); /* the counter, uncached, as the ME sees main RAM */
    sceKernelDcacheWritebackInvalidateAll();
    __asm__ volatile("sync");
    if (mode == 2) {
        sceSysregMeResetEnable();
        sceSysregMeBusClockEnable();
        sceSysregMeResetDisable();
        sceSysregVmeResetDisable();
    } else {
        BUSCLK |= 1;
        RESET |= 4;
        __asm__ volatile("sync");
        for (volatile int i = 0; i < 1000; i++) {}
        RESET &= ~4u;
    }
    __asm__ volatile("sync");
    pspSdkSetK1(k1);
    return 0;
}

int module_start(SceSize args, void *argp) { return 0; }
int module_stop(SceSize args, void *argp) { return 0; }
