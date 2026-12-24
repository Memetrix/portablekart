/* Everything the generated code calls into. */
#pragma once
#include "cpu.h"
#include "hle_fx.h"

/* The generated code's slow paths: a return to somewhere other than the caller, interrupts coming on
 * with one pending, a mode change. Marked cold, the compiler treats the paths that lead to them (each a
 * sync of every register into the context and the call) as never run: compiled for size and moved to
 * the function's end, out of the lines of the code that runs. (-freorder-blocks-and-partition would move
 * them to .text.unlikely, but psp-gcc 15 emits 16-bit branches between the two sections: the link fails.) */
#if defined(__GNUC__) && !defined(RT_NO_COLD)
#define RT_SLOW_PATH __attribute__((cold))
#else
#define RT_SLOW_PATH
#endif

typedef void (*GuestFn)(Cpu *c);
/* a function with the native calling convention (recomp.py native_set): r0-r3 and sp in, r1:r0 out */
typedef u64 (*NativeFn)(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3);
typedef struct FuncEntry {
    u32 addr;  /* bit 0: fn is a NativeFn */
    GuestFn fn;
} FuncEntry;

/* Calls the guest function at addr (bit 0 = Thumb, ignored: each address has one mode). */
void call_indirect(Cpu *c, u32 addr);
/* Indirect jump out of a function (`bx rX` not to the caller, `ldr pc`, `pop {pc}` to elsewhere):
 * runs the target, then continues at the link register it was given, unless that is the caller. */
void jump_indirect(Cpu *c, u32 addr, u32 entry_lr) RT_SLOW_PATH;
/* Runtime calls into guest code: returns when the function returns to c->r[14]. */
void call_guest(Cpu *c, u32 addr);

void bios_swi(Cpu *c, u32 n);
u32 cp15_read(Cpu *c, u32 key);
void cp15_write(Cpu *c, u32 key, u32 v);
u32 cpu_read_psr(Cpu *c, int spsr);
/* MSR in place (enabling interrupts with one pending takes the full path into irq_poll) */
extern volatile u32 g_irq_pending;
void irq_poll(Cpu *c) RT_SLOW_PATH;
void cpu_write_psr(Cpu *c, int spsr, u32 mask, u32 v) RT_SLOW_PATH;
/* OS_RestoreInterrupts in place, shared (RECOMP_IRQ_CALL): the control byte set when the mode stays;
 * 1: interrupts came on with one pending (the caller syncs and polls), 2: a mode change (cpu_write_psr) */
u32 os_irq_restore(Cpu *c, u32 nv);
void cpu_exception_return(Cpu *c);
void cpu_fault(Cpu *c, u32 addr, const char *why) __attribute__((noreturn));

/* After a call the generated code trusts the ARM ABI: r4-r11 and sp come back as they were. Host
 * builds check it and report callees that break it (they would need the full reload). */
#ifdef RT_TRACE
void abi_violation(Cpu *c, u32 callee);
#define ABI_CHECK(a)                                                                                  \
    (UNLIKELY(c->r[4] != r4 || c->r[5] != r5 || c->r[6] != r6 || c->r[7] != r7 || c->r[8] != r8 ||  \
              c->r[9] != r9 || c->r[10] != r10 || c->r[11] != r11 || c->r[13] != sp)                  \
         ? abi_violation(c, a)                                                                        \
         : (void)0)
/* the same for the registers in mask m (bit n: rn) only: the others were never synced into the
 * context before the call (the callee did not need them), so the context's copy is stale */
#define ABI_CHECKM(a, m)                                                                              \
    (UNLIKELY((((m) & 0x10) && c->r[4] != r4) || (((m) & 0x20) && c->r[5] != r5) ||                   \
              (((m) & 0x40) && c->r[6] != r6) || (((m) & 0x80) && c->r[7] != r7) ||                   \
              (((m) & 0x100) && c->r[8] != r8) || (((m) & 0x200) && c->r[9] != r9) ||                 \
              (((m) & 0x400) && c->r[10] != r10) || (((m) & 0x800) && c->r[11] != r11) || c->r[13] != sp) \
         ? abi_violation(c, a)                                                                        \
         : (void)0)
#else
#define ABI_CHECK(a) ((void)0)
#define ABI_CHECKM(a, m) ((void)0)
#endif

/* functions the branch profile never saw run (recomp.py): compiled for size, placed apart */
#if defined(__GNUC__) && !defined(RT_NO_COLD)
#define COLD_FN __attribute__((cold))
#else
#define COLD_FN
#endif

/* Conditions of conditional instructions (recomp.py branch_cond): BRL/BRU where the branch profile
 * saw them go one way nearly always; host branch-profile builds (make hostbranch) count each. */
#ifdef RT_BRANCH
u32 br_note(u32 a, u32 c);
#define BR(a, c) br_note(a, (c) ? 1u : 0u)
#define BRL(a, c) br_note(a, (c) ? 1u : 0u)
#define BRU(a, c) br_note(a, (c) ? 1u : 0u)
#else
#define BR(a, c) (c)
#define BRL(a, c) LIKELY(c)
#define BRU(a, c) UNLIKELY(c)
#endif

/* Functions with the native calling convention (recomp.py native_set) take r0-r3 and sp as arguments
 * and return r1:r0; their r4-r12 start at zero, since only their own pushes read the values there.
 * Check builds (RT_NATIVE_CHECK) still pass r4-r11 through the context, so those pushes store what the
 * legacy build stores and guest memory can be compared byte for byte. */
#ifdef RT_NATIVE_CHECK
#define NATIVE_R(n) (c->r[n])
#define NATIVE_FLAG(f) (c->f) /* (dead on entry, but a context save may store them) */
#define NATIVE_SYNC(a, b, d, e, f, g, h, i)                                                           \
    (c->r[4] = (a), c->r[5] = (b), c->r[6] = (d), c->r[7] = (e), c->r[8] = (f), c->r[9] = (g),       \
     c->r[10] = (h), c->r[11] = (i))
#else
#define NATIVE_R(n) 0u
#define NATIVE_FLAG(f) 0u
#define NATIVE_SYNC(a, b, d, e, f, g, h, i) ((void)0)
#endif

/* PC-relative loads of literal pool words are folded to the word from the game's code; host builds
 * read memory as before and report a literal that differs at runtime. */
#ifdef RT_TRACE
u32 lit_check(u32 a, u32 v);
#define LIT(a, v) lit_check(a, v)
#else
#define LIT(a, v) (v)
#endif

#ifdef RT_COUNT
void rt_count(u32 a); /* host analysis build (make hostcount): calls per guest function */
#define TRACE(a) rt_count(a)
#elif defined(RT_TRACE)
extern u32 g_trace[256];
extern u32 g_trace_i;
extern u32 g_watch[4];
void trace_hit(Cpu *c, u32 a);
void trace_stack(u32 sp, int n);
#define TRACE(a) (g_trace[g_trace_i++ & 255] = (a), \
                  UNLIKELY((a) == g_watch[0] || (a) == g_watch[1] || (a) == g_watch[2] || (a) == g_watch[3]) ? trace_hit(c, a) : (void)0)
#else
#define TRACE(a) ((void)0)
#endif

/* guest instructions executed per function (make hosticount; needs RT_PROFILE's function tracking) */
#if defined(RT_ICOUNT) && defined(RT_PROFILE)
extern u32 g_icnt[1 << 20];
/* counter slot of a function: main RAM by address (code sits below 0x021F8000), ITCM in the top 16K slots */
#define IC_SLOT(a) ((a) >> 24 == 1 ? 0xFC000u | (((a) >> 1) & 0x3FFFu) : ((a) >> 1) & 0xFFFFFu)
void ic_cover(u32 fn, u32 a); /* the guest instructions each function runs (footprint report) */
/* the scenes each function ran in, a bit per scene (63: a frame that changed scene) (tools/recomp/race_only.sh) */
extern u64 g_scm[1 << 20], g_scbit;
extern u32 g_sclast[1 << 20], g_frame;
extern u32 g_iexec[1 << 20];
extern u32 *g_itrace, g_itrace_n, g_itrace_cap; /* executions per guest instruction in the MKDS_ICOUNT window (icexec.tsv) */
extern int g_ic_on;
#define IC(a) (g_icnt[IC_SLOT(g_prof_fn)]++, g_ic_total++, g_scm[IC_SLOT(g_prof_fn)] |= g_scbit, g_sclast[IC_SLOT(g_prof_fn)] = g_frame, \
               g_iexec[IC_SLOT(a)] += (u32)g_ic_on, g_itrace_n + 1 < g_itrace_cap ? (void)(g_itrace[g_itrace_n++] = g_prof_fn, g_itrace[g_itrace_n++] = (a)) : (void)0, \
               ic_cover(g_prof_fn, a))
extern u32 *g_itrace, g_itrace_n, g_itrace_cap; /* MKDS_ITRACE=from:to: every guest instruction run, in order, as (function, instruction) pairs (itrace.bin) */
#else
#define IC(a) ((void)0)
#endif

/* Sampling profiler (RT_PROFILE builds): the guest function running now, kept across calls. */
#ifdef RT_PROFILE
extern volatile u32 g_prof_fn, g_prof_sec;
/* sections counted with everything they call (prof.c): the race's 3D scene, NNS_G3dDraw, the shapes
 * the game draws one by one */
#define PROF_SEC(a) ((a) == 0x02062078u ? 1u : (a) == 0x01FF8CF0u ? 2u : (a) == 0x0201290Cu ? 4u : 0u)
#if defined(RT_ICOUNT)
/* instruction counts with everything a function calls: the total at entry, added up at its return */
extern u64 g_ic_total;
extern u32 g_incl[1 << 20];
#define PROF_IC0 const u64 prof_ic0 = g_ic_total;
void ic_edge(u32 parent, u32 fn, u32 n);
#define PROF_INCL (g_incl[IC_SLOT(g_prof_fn)] += (u32)(g_ic_total - prof_ic0), ic_edge(prof_saved, g_prof_fn, (u32)(g_ic_total - prof_ic0))),
#else
#define PROF_IC0
#define PROF_INCL
#endif
#define PROF_ENTER(a)                                                                                 \
    const u32 prof_saved = g_prof_fn, prof_sec_saved = g_prof_sec;                                   \
    PROF_IC0                                                                                          \
    g_prof_fn = (a);                                                                                  \
    if (PROF_SEC(a)) g_prof_sec = prof_sec_saved | PROF_SEC(a)
#define PROF_LEAVE (PROF_INCL g_prof_fn = prof_saved, g_prof_sec = prof_sec_saved)
#else
#define PROF_ENTER(a) ((void)0)
#define PROF_LEAVE ((void)0)
#endif

/* functions left to the interpreter (runtime/src/interp.c): funcs.h has an inline stub for each */
void interp_run(Cpu *c, u32 addr, int thumb);
u64 interp_native(Cpu *c, u32 sp, u32 r0, u32 r1, u32 r2, u32 r3, u32 addr, int thumb);
void interp_arm(Cpu *c);
void interp_thumb(Cpu *c);
int lookup_known(u32 addr); /* a function starts there */

#include "funcs.h"
