/* Crash catch, a small kernel module loaded by every build. The game logs to memory and writes the
 * log at exit, so a CPU exception on the console (an unaligned load, a bad pointer: faults PPSSPP
 * lets through) used to leave nothing. This module registers the default exception handler
 * (crash_exc.S): a fault in one of the game's user-mode threads copies the registers into the game's
 * buffer and resumes that thread in user mode at the game's crash function on its own stack, which
 * logs the fault, writes the log and waits for HOME. Faults elsewhere (kernel, interrupts) go to the
 * handler that was there before. */
#include <pspkernel.h>
#include <pspsdk.h>
#include <pspexception.h>

PSP_MODULE_INFO("MkdsCrash", 0x1006, 1, 0);
PSP_NO_CREATE_MAIN_THREAD();

/* read by crash_exc.S */
u32 *crash_regs; /* the game's 40 words: 0 busy, 1-31 GPRs, 32 lo, 33 hi, 34 EPC, 35 cause, 36 BadVAddr, 37 status */
u32 crash_pc, crash_sp, crash_prev;
void crash_exc(void);
int sceKernelGetActiveDefaultExceptionHandler(void);

/* regs: the game's buffer; pc: its crash function; sp: the top of the stack it runs on */
int crash_catch(u32 *regs, void *pc, void *sp) {
    u32 k1 = pspSdkSetK1(0);
    /* the handler before ours, for everything that is not a fault of the game (a kernel code
     * address; an error code from an unresolved import is not one) */
    u32 prev = (u32)sceKernelGetActiveDefaultExceptionHandler();
    crash_prev = (prev & 0xE0000003u) == 0x80000000u ? prev : 0;
    crash_regs = regs, crash_pc = (u32)pc, crash_sp = (u32)sp;
    int r = sceKernelRegisterDefaultExceptionHandler((void *)((u32)crash_exc | 0x80000000u));
    pspSdkSetK1(k1);
    return r;
}

int module_start(SceSize args, void *argp) { return 0; }
int module_stop(SceSize args, void *argp) { return 0; }
