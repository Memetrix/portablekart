/* NitroSDK threads on host coroutines.
 *
 * The SDK's own scheduler code runs recompiled (thread lists, priorities, sleeping, waking); only the
 * three places that touch machine state are replaced: OS_SaveContext, OS_LoadContext (setjmp/longjmp
 * on the thread context) and the IRQ handler with its thread switch at IRQ exit. Each guest thread is
 * a coroutine with its own Cpu and C stack, and exactly one runs at a time, so switches happen at the
 * same points as on the DS.
 *
 * OSContext (ARM9): +0 cpsr, +4 r0-r12, +0x38 sp, +0x3C lr, +0x40 pc+4, +0x44 svc sp,
 * +0x48 divider/sqrt state (the CP context).
 */
#include <stdlib.h>
#include <string.h>
#include "rt.h"

#define OS_THREAD_INFO 0x0216FF3Cu   /* OSThreadInfo: +0 need reschedule, +2 irq depth, +4 current, +8 list, +0xC switch callback */
#define OS_IRQ_TABLE 0x027E0008u
#define OS_IRQ_THREAD_QUEUE 0x027E0000u
#define T_STATE 0x64
#define T_LINK 0x68
#define T_QUEUE_NEXT 0x80

typedef struct GuestThread {
    u32 ctx;          /* guest OSThread / OSContext address */
    PlatCo *co;
    Cpu cpu;
    struct GuestThread *next;
} GuestThread;

static GuestThread *threads;
static GuestThread *current;
static int irq_resched;

/* A thread switched away from has 0 in its context's pc slot (+0x40; the game never reads it back).
 * OS_CreateThread writes a real pc there, so a context with a pc that is not the current thread's
 * was created again over a thread that is gone (the lobby's worker lives in a heap block that the
 * next NEARBY visit hands out again at the same address): its old coroutine is dropped, and the new
 * thread starts from its context. Resuming the old one ran the dead thread on, over a stack the
 * heap had reused (a popped return address of 0: "call to an address with no recompiled function"). */
#define CTX_PC 0x40

static void park(GuestThread *t) {
    if (t && t->ctx) wr32(t->ctx + CTX_PC, 0);
}

static void drop(GuestThread *t) {
    for (GuestThread **p = &threads; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            break;
        }
    plat_log("thread %08X created again: its old coroutine is dropped\n", t->ctx);
    plat_co_destroy(t->co);
    free(t);
}

static GuestThread *find(u32 ctx) {
    for (GuestThread *t = threads; t; t = t->next)
        if (t->ctx == ctx) return t;
    return 0;
}

static GuestThread *add(u32 ctx) {
    GuestThread *t = calloc(1, sizeof *t);
    t->ctx = ctx;
    t->next = threads;
    threads = t;
    return t;
}

/* divider/sqrt registers belong to the thread context */
static void cp_save(u32 cp) {
    for (int i = 0; i < 4; i++) wr32(cp + 4 * i, IO32(0x290 + 4 * i));
    wr16(cp + 0x18, IO16(0x280) & 3);
    wr32(cp + 0x10, IO32(0x2B8));
    wr32(cp + 0x14, IO32(0x2BC));
    wr16(cp + 0x1A, IO16(0x2B0) & 1);
}

static void cp_load(u32 cp) {
    for (int i = 0; i < 4; i++) IO32(0x290 + 4 * i) = rd32(cp + 4 * i);
    IO16(0x280) = (u16)rd16(cp + 0x18);
    IO32(0x2B8) = rd32(cp + 0x10);
    IO32(0x2BC) = rd32(cp + 0x14);
    IO16(0x2B0) = (u16)rd16(cp + 0x1A);
    math_div();
    math_sqrt();
}

static void thread_start(void *arg) {
    GuestThread *t = arg;
    Cpu *c = &t->cpu;
    u32 pc = c->r[15];
    u32 lr = c->r[14];
    plat_log("thread %08X starts at %08X (sp %08X)\n", t->ctx, pc, c->r[13]);
    call_guest(c, pc);
    /* returned to lr: OS_ExitThread, which never comes back */
    c->r[14] = 0;
    call_guest(c, lr);
    plat_fatal("guest thread exit returned");
}

/* Makes `to` (a guest context) run; returns when the current thread is switched back to. */
static void switch_to(u32 to) {
    GuestThread *t = find(to);
    if (t && t != current && rd32(to + CTX_PC)) {
        drop(t);
        t = 0;
    }
    if (!t) {
        t = add(to);
        Cpu *c = &t->cpu;
        c->cpsr = rd32(to) & 0xFF;
        u32 psr = rd32(to);
        c->n = psr >> 31;
        c->z = (psr >> 30) & 1;
        c->c = (psr >> 29) & 1;
        c->v = (psr >> 28) & 1;
        for (int i = 0; i < 13; i++) c->r[i] = rd32(to + 4 + 4 * i);
        c->r[13] = rd32(to + 0x38);
        c->r[14] = rd32(to + 0x3C);
        cpu_set_stk(c);
        c->r[15] = rd32(to + 0x40) - 4;
        t->co = plat_co_create(thread_start, t);
    }
    if (t == current) return;
    static int log = -1;
    if (log < 0) log = getenv("MKDS_THREADLOG") != 0;
    if (log) {
        plat_log("switch %08X -> %08X (frame %u)", current ? current->ctx : 0, to, g_frame);
#ifdef RT_TRACE
        for (int i = 10; i > 0; i--) plat_log(" %08X", g_trace[(g_trace_i - i) & 255]);
#endif
        plat_log("\n");
    }
    GuestThread *me = current;
    park(me);
    current = t;
#ifdef RT_PROFILE
    /* the profiler's current function is one global: each guest thread keeps its own across the switch,
     * so samples after a resume are not booked to the function the other thread was in */
    extern volatile u32 g_prof_fn, g_prof_sec;
    u32 pf = g_prof_fn, ps = g_prof_sec;
#endif
    plat_co_switch(me->co, t->co);
    /* resumed */
#ifdef RT_PROFILE
    g_prof_fn = pf, g_prof_sec = ps;
#endif
}

static GuestThread *current_thread(void) {
    if (!current) {
        current = add(0);
        current->co = plat_co_self();
    }
    return current;
}

void HLE_OS_SaveContext(Cpu *c) {
    u32 ctx = c->r[0];
    GuestThread *me = current_thread();
    if (me->ctx != ctx) {
        GuestThread *other = find(ctx);
        if (other && other != me) plat_fatal("SaveContext into another thread's context");
        me->ctx = ctx;
    }
    cp_save(ctx + 0x48);
    wr32(ctx, cpu_read_psr(c, 0));
    c->r[0] = 0;
}

void HLE_OS_LoadContext(Cpu *c) {
    u32 ctx = c->r[0];
    current_thread();
    cp_load(ctx + 0x48);
    switch_to(ctx);
    /* this thread was switched back to: OS_SaveContext "returned 1" in it, and its caller returns */
    c->r[0] = 1;
}

void HLE_OS_IrqHandler(Cpu *ic) {
    if (!(IO32(0x208) & 1)) return;
    u32 pend = IO32(0x210) & IO32(0x214);
    if (!pend) return;
    u32 bit = (u32)__builtin_ctz(pend);
    IO32(0x214) &= ~(1u << bit);
    u32 handler = rd32(OS_IRQ_TABLE + 4 * bit);
    ic->r[0] = bit;
    ic->r[14] = 0xFFFF0018u;
    if (handler) call_guest(ic, handler);
    /* wake the threads waiting for an interrupt (OS_WaitIrq) */
    for (u32 t = rd32(OS_IRQ_THREAD_QUEUE); t;) {
        wr32(t + T_STATE, 1);
        wr32(t + 0x78, 0);
        wr32(t + 0x7C, 0);
        u32 next = rd32(t + T_QUEUE_NEXT);
        wr32(t + T_QUEUE_NEXT, 0);
        t = next;
    }
    wr32(OS_IRQ_THREAD_QUEUE, 0);
    wr32(OS_IRQ_THREAD_QUEUE + 4, 0);
    wr16(OS_THREAD_INFO, 1);
    irq_resched = 1;
}

/* Thread switch at IRQ exit, run in the interrupted thread once the handler is done. */
void thread_irq_exit(Cpu *c) {
    if (!irq_resched) return;
    irq_resched = 0;
    if (!rd16(OS_THREAD_INFO)) return;
    wr16(OS_THREAD_INFO, 0);
    u32 next = rd32(OS_THREAD_INFO + 8);
    while (next && rd16(next + T_STATE) != 1) next = rd32(next + T_LINK);
    u32 cur = rd32(OS_THREAD_INFO + 4);
    if (!next || next == cur) return;
    u32 cb = rd32(OS_THREAD_INFO + 0xC);
    if (cb) {
        Cpu tmp = *c;
        tmp.r[0] = cur;
        tmp.r[1] = next;
        tmp.r[14] = 0;
        call_guest(&tmp, cb);
    }
    wr32(OS_THREAD_INFO + 4, next);
    GuestThread *me = current_thread();
    if (me->ctx != cur) me->ctx = cur;
    cp_save(cur + 0x48);
    cp_load(next + 0x48);
    switch_to(next);
}
