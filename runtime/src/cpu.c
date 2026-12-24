#include <stdlib.h>
/* CPU system state: CPSR/SPSR with banked SP/LR, CP15, faults. */
#include <string.h>
#include "rt.h"

extern u32 g_bank_sp[32], g_bank_lr[32], g_bank_spsr[32];

static int bank(u32 mode) {
    mode &= 31;
    return mode == MODE_USR ? MODE_SYS : (int)mode;
}

u32 cpu_read_psr(Cpu *c, int spsr) {
    if (spsr) return c->spsr;
    return (c->n << 31) | (c->z << 30) | (c->c << 29) | (c->v << 28) | (c->cpsr & 0xFF);
}

void cpu_write_psr(Cpu *c, int spsr, u32 mask, u32 v) {
    u32 m = (mask & 1 ? 0xFFu : 0) | (mask & 2 ? 0xFF00u : 0) | (mask & 4 ? 0xFF0000u : 0) | (mask & 8 ? 0xFF000000u : 0);
    if (spsr) {
        c->spsr = (c->spsr & ~m) | (v & m);
        return;
    }
    if (mask & 8) {
        c->n = v >> 31;
        c->z = (v >> 30) & 1;
        c->c = (v >> 29) & 1;
        c->v = (v >> 28) & 1;
    }
    if (mask & 1) {
        u32 old = c->cpsr & 31, mode = v & 31;
        if (bank(old) != bank(mode)) {
            g_bank_sp[bank(old)] = c->r[13];
            g_bank_lr[bank(old)] = c->r[14];
            g_bank_spsr[bank(old)] = c->spsr;
            c->r[13] = g_bank_sp[bank(mode)];
            c->r[14] = g_bank_lr[bank(mode)];
            c->spsr = g_bank_spsr[bank(mode)];
            cpu_set_stk(c);
        }
        int irq_on = (c->cpsr & 0x80) && !(v & 0x80);
        c->cpsr = (c->cpsr & ~0xFFu) | (v & 0xFF);
        if (irq_on && g_irq_pending) irq_poll(c);
    }
}

/* CP15: caches, write buffer and protection unit settings are accepted and ignored; the TCM
 * placement the game programs is the one the memory map already has. */
static u32 cp15_regs[0x8000]; /* (op1 << 12 | crn << 8 | crm << 4 | op2) */

u32 cp15_read(Cpu *c, u32 key) {
    (void)c;
    switch (key) {
    case 0x0000: return 0x41059461; /* main ID: ARM946E-S */
    case 0x0001: return 0x0F0D2112; /* cache type */
    case 0x0910: return cp15_regs[key] ? cp15_regs[key] : 0x027E000A; /* DTCM region */
    case 0x0911: return cp15_regs[key] ? cp15_regs[key] : 0x00000020; /* ITCM region */
    }
    return cp15_regs[key & 0x7FFF];
}

void cp15_write(Cpu *c, u32 key, u32 v) {
    (void)c;
    if (key == 0x0704 || key == 0x0782) { /* wait for interrupt */
        frame_halt(c);
        return;
    }
    cp15_regs[key & 0x7FFF] = v;
}

void cpu_exception_return(Cpu *c) {
    cpu_fault(c, c->r[15], "exception return outside of a replaced handler");
}

#ifdef RT_TRACE
u32 g_trace[256];

u32 ldrw_check(u32 pc, u32 a) {
    if (UNLIKELY(a & 3)) {
        static u32 seen[256];
        static int nseen;
        int i = 0;
        while (i < nseen && seen[i] != pc) i++;
        if (i == nseen && nseen < 256) {
            seen[nseen++] = pc;
            plat_log("unaligned LDR at %08X from %08X (frame %u)\n", pc, a, g_frame);
        }
    }
    return ldr_rot(a);
}

u8 *stk_entry_check(Cpu *c, u32 sp) {
    u8 *want = stack_base(sp);
    if (c->stk != want) {
        static int n;
        if (n++ < 10) plat_log("stack base stale at entry of %08X: sp %08X (frame %u)\n", g_trace[(g_trace_i - 1) & 255], sp,
                               g_frame);
        c->stk = want;
    }
    return want;
}

void stack_check(u32 sp) {
    static int n;
    if (n++ < 10) plat_log("stack base: sp %08X outside DTCM and main RAM (in %08X, frame %u)\n", sp,
                           g_trace[(g_trace_i - 1) & 255], g_frame);
}

void unaligned_ldr(u32 a) {
    /* once per function (the last one entered) */
    static u32 seen[256];
    static int nseen;
    u32 fn = g_trace[(g_trace_i - 1) & 255];
    for (int i = 0; i < nseen; i++)
        if (seen[i] == fn) return;
    if (nseen < 256) seen[nseen++] = fn;
    plat_log("unaligned LDR from %08X in %08X (frame %u)\n", a, fn, g_frame);
}

u32 lit_check(u32 a, u32 v) {
    u32 m = rd32(a);
    if (m != v) {
        static u32 seen[64];
        static int nseen;
        int i = 0;
        while (i < nseen && seen[i] != a) i++;
        if (i == nseen && nseen < 64) {
            seen[nseen++] = a;
            plat_log("literal %08X is %08X at runtime, %08X in the code (frame %u)\n", a, m, v, g_frame);
        }
    }
    return m;
}

void abi_violation(Cpu *c, u32 callee) {
    static u32 seen[64];
    static int nseen;
    for (int i = 0; i < nseen; i++)
        if (seen[i] == callee) return;
    if (nseen < 64) seen[nseen++] = callee;
    plat_log("ABI: callee %08X changed a callee-saved register (frame %u)\n", callee, g_frame);
}
u32 g_trace_i;
u32 g_watch[4] = {1, 1, 1, 1};

/* the words among the n above sp that look like return addresses (just after a BL or BLX), innermost
 * first: the call chain without frame pointers */
void trace_stack(u32 sp, int n) {
    plat_log("  stack:");
    for (int i = 0; i < n; i++) {
        u32 v = rd32(sp + 4 * i);
        if ((v >> 24) != 2 && (v >> 24) != 1) continue;
        int call = 0;
        if (v & 1) {
            u32 a = (v & ~1u) - 4;
            u32 h0 = rd16(a), h1 = rd16(a + 2);
            call = (h0 & 0xF800) == 0xF000 && ((h1 & 0xF800) == 0xF800 || (h1 & 0xF800) == 0xE800);
            if (!call) call = (rd16(a + 2) & 0xFF87) == 0x4780; /* blx rX */
        } else if (!(v & 3)) {
            u32 w = rd32(v - 4);
            call = (w & 0x0F000000) == 0x0B000000 || (w >> 25) == 0x7D || (w & 0x0FFFFFF0) == 0x012FFF30;
        }
        if (call) plat_log(" %08X", v);
    }
    plat_log("\n");
}

/* MKDS_WATCH=addr[,addr..]: log registers (and r0/r1 as strings when they point at text) */
void trace_hit(Cpu *c, u32 a) {
    plat_log("watch %08X f%u: r0 %08X r1 %08X r2 %08X r3 %08X sp %08X lr %08X", a, g_frame, c->r[0], c->r[1], c->r[2], c->r[3], c->r[13],
             c->r[14]);
    for (int r = 0; r < 2; r++) {
        u32 p = c->r[r];
        if ((p >> 24) != 2) continue;
        char s[64];
        int i = 0;
        for (; i < 63; i++) {
            u32 ch = rd8(p + i);
            if (ch < 32 || ch > 126) break;
            s[i] = (char)ch;
        }
        s[i] = 0;
        if (i >= 3) plat_log(" r%d=\"%s\"", r, s);
    }
    plat_log("\n");
    static int depth = -1;
    if (depth < 0) depth = getenv("MKDS_WATCH_STACK") ? atoi(getenv("MKDS_WATCH_STACK")) : 0;
    if (depth > 0) trace_stack(c->r[13], depth);
}
#endif

void cpu_fault(Cpu *c, u32 addr, const char *why) {
    plat_log("FAULT at %08X: %s\n", addr, why);
#ifdef RT_TRACE
    plat_log("  last functions entered (oldest first):");
    for (int i = 32; i > 0; i--) plat_log(" %08X", g_trace[(g_trace_i - i) & 255]);
    plat_log("\n");
#endif
    for (int i = 0; i < 16; i += 4)
        plat_log("  r%-2d %08X  r%-2d %08X  r%-2d %08X  r%-2d %08X\n", i, c->r[i], i + 1, c->r[i + 1], i + 2,
                 c->r[i + 2], i + 3, c->r[i + 3]);
    plat_fatal(why);
}

u32 g_blk_scratch[16];

u32 *blk_load_slow(u32 a, u32 n) {
    for (u32 k = 0; k < n; k++) g_blk_scratch[k] = rd32(a + 4 * k);
    return g_blk_scratch;
}

void blk_store_slow(u32 a, u32 n) {
    u32 v[16];
    memcpy(v, g_blk_scratch, 4 * n); /* wr32 may reach I/O handlers; keep the values */
    for (u32 k = 0; k < n; k++) wr32(a + 4 * k, v[k]);
}

/* The general access out of line, for sites the census saw in one region only (cpu.h SITE_RD) when
 * they reach anything else: the page table (DTCM, mirrors, the 0x027FFxxx system area, VRAM, palettes,
 * OAM, WRAM), then the I/O handlers. */
#ifdef RT_TRACE
u32 g_site_miss;
void site_gap(u32 site, u32 a) {
    static int n;
    if (n++ < 10) plat_log("window site %08X reached %08X (main RAM mirror or past DTCM), frame %u\n", site, a, g_frame);
}
u32 g_site_umiss;
void site_umiss(u32 site, u32 a) { /* a hot site the PSP reaches unchecked (RT_TRUST_SITES) left main RAM/DTCM */
    if (g_site_umiss++ < 20) plat_log("hot site %08X reached %08X outside main RAM and DTCM, frame %u\n", site, a, g_frame);
}
#endif
u32 mem_rd32(u32 a) {
    u8 *p = g_pages[a >> PAGE_SHIFT];
    if (LIKELY(p != 0)) return *(u32 *)(p + (a & (PAGE_MASK & ~3u)));
    return io_rd32(a & ~3u);
}
u32 mem_rd16(u32 a) {
    u8 *p = g_pages[a >> PAGE_SHIFT];
    if (LIKELY(p != 0)) return *(u16 *)(p + (a & (PAGE_MASK & ~1u)));
    return io_rd16(a & ~1u);
}
u32 mem_rd8(u32 a) {
    u8 *p = g_pages[a >> PAGE_SHIFT];
    if (LIKELY(p != 0)) return p[a & PAGE_MASK];
    return io_rd8(a);
}
void mem_wr32(u32 a, u32 v) {
    u8 *p = g_pages[a >> PAGE_SHIFT];
    if (LIKELY(p != 0)) *(u32 *)(p + (a & (PAGE_MASK & ~3u))) = v;
    else io_wr32(a & ~3u, v);
}
void mem_wr16(u32 a, u32 v) {
    u8 *p = g_pages[a >> PAGE_SHIFT];
    if (LIKELY(p != 0)) *(u16 *)(p + (a & (PAGE_MASK & ~1u))) = (u16)v;
    else io_wr16(a & ~1u, v);
}
void mem_wr8(u32 a, u32 v) {
    u8 *p = g_pages[a >> PAGE_SHIFT];
    if (LIKELY(p != 0)) p[a & PAGE_MASK] = (u8)v;
    else io_wr8(a, v);
}

u32 os_irq_restore(Cpu *c, u32 nv) {
    u32 cp = c->cpsr;
    if ((nv ^ cp) & 0x1Fu) return 2;
    u32 on = (cp & 0x80u) && !(nv & 0x80u);
    c->cpsr = (cp & ~0xFFu) | (nv & 0xFFu);
    return on && g_irq_pending;
}
