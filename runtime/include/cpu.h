/* Guest CPU state and memory access used by the recompiled code.
 *
 * Memory is a table of 16 KB pages: a page either points at host memory (RAM, TCM, VRAM bank,
 * palette, OAM) or is NULL, which routes the access to the I/O handlers. Word and halfword accesses
 * are aligned down, as on the ARM946E-S, so the PSP never sees an unaligned access.
 */
#pragma once
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

enum { MODE_USR = 0x10, MODE_FIQ = 0x11, MODE_IRQ = 0x12, MODE_SVC = 0x13, MODE_ABT = 0x17, MODE_UND = 0x1B,
       MODE_SYS = 0x1F };

typedef struct Cpu {
    u32 r[16];
    u32 n, z, c, v;
    u32 cpsr;          /* mode, I, F, T; the flag bits live in n/z/c/v */
    u32 spsr;
    u32 ret;           /* address the called function returns to (its caller's return for tail calls) */
    u8 *stk;           /* stack base for r[13] (stack_base): kept by the generated code and by whatever moves sp */
} Cpu;

#define PAGE_SHIFT 14
#define PAGE_MASK 0x3FFFu
/* the table covers the first 256 MB, where all of the DS's memory lies, and one empty page for every
 * address above (the game follows garbage pointers now and then; they must read as unmapped) */
#define NPAGES (1u << (28 - PAGE_SHIFT))
static inline __attribute__((always_inline)) u32 page_of(u32 a) {
    u32 p = a >> PAGE_SHIFT;
#ifdef __psp__
    __asm__("min %0, %1, %2" : "=r"(p) : "r"(p), "r"(NPAGES)); /* (GCC makes a compare and a move of it) */
#else
    if (p > NPAGES) p = NPAGES;
#endif
    return p;
}
#define PAGE_OF(a) page_of(a)
extern u8 *g_pages[NPAGES + 1];

u32 io_rd32(u32 a);
u32 io_rd16(u32 a);
u32 io_rd8(u32 a);
void io_wr32(u32 a, u32 v);
void io_wr16(u32 a, u32 v);
void io_wr8(u32 a, u32 v);

/* RT_MEMSIM (make hostmemsim): every guest data access also goes through a model of the PSP's data
 * cache (16 KB, 2-way, 64-byte lines), to count the misses the game's own data causes per frame. */
#ifdef RT_MEMSIM
void memsim(u32 a);
#define MEMSIM(a) memsim(a)
#else
#define MEMSIM(a) ((void)0)
#endif

/* Slow paths (I/O, VRAM, mirrors). On the PSP they go through runtime/psp/memstub.S, which keeps
 * every register but v0: the compiler then need not spill around each of the generated code's
 * thousands of access sites just because one of them might call out. */
#if defined(__psp__)
#define STUB_R(name, a)                                                                                    \
    ({                                                                                                     \
        register u32 a0_ __asm__("$4") = (a);                                                              \
        register u32 v0_ __asm__("$2");                                                                    \
        __asm__ volatile("jal " #name "\n\tnop" : "=r"(v0_) : "r"(a0_) : "$31", "hi", "lo", "memory");    \
        v0_;                                                                                               \
    })
#define STUB_W(name, a, v)                                                                                 \
    do {                                                                                                   \
        register u32 a0_ __asm__("$4") = (a);                                                              \
        register u32 a1_ __asm__("$5") = (v);                                                              \
        __asm__ volatile("jal " #name "\n\tnop" : : "r"(a0_), "r"(a1_) : "$31", "hi", "lo", "memory");    \
    } while (0)
#define STUB_V(name)                                                                                       \
    __asm__ volatile("jal " #name "\n\tnop" : : : "$2", "$31", "hi", "lo", "memory")
#define MATH_DIV() STUB_V(math_div_stub)
#define MATH_SQRT() STUB_V(math_sqrt_stub)
#define GX_FIFO_WRITE(v) STUB_W(gx_fifo_write_stub, v, 0)
#define IO_RD32(a) STUB_R(io_rd32_stub, a)
#define IO_RD16(a) STUB_R(io_rd16_stub, a)
#define IO_RD8(a) STUB_R(io_rd8_stub, a)
#define IO_WR32(a, v) STUB_W(io_wr32_stub, a, v)
#define IO_WR16(a, v) STUB_W(io_wr16_stub, a, v)
#define IO_WR8(a, v) STUB_W(io_wr8_stub, a, v)
#define BLK_LOAD_SLOW(a, n) ((u32 *)STUB_R2(blk_load_slow_stub, a, n))
#define BLK_STORE_SLOW(a, n) STUB_W(blk_store_slow_stub, a, n)
#define MEM_RD32(a) STUB_R(mem_rd32_stub, a)
#define MEM_RD16(a) STUB_R(mem_rd16_stub, a)
#define MEM_RD8(a) STUB_R(mem_rd8_stub, a)
#define MEM_WR32(a, v) STUB_W(mem_wr32_stub, a, v)
#define MEM_WR16(a, v) STUB_W(mem_wr16_stub, a, v)
#define MEM_WR8(a, v) STUB_W(mem_wr8_stub, a, v)
#define STUB_R2(name, a, b)                                                                                \
    ({                                                                                                     \
        register u32 a0_ __asm__("$4") = (a);                                                              \
        register u32 a1_ __asm__("$5") = (b);                                                              \
        register u32 v0_ __asm__("$2");                                                                    \
        __asm__ volatile("jal " #name "\n\tnop" : "=r"(v0_) : "r"(a0_), "r"(a1_) : "$31", "hi", "lo", "memory"); \
        v0_;                                                                                               \
    })
#else
#define MATH_DIV() math_div()
#define MATH_SQRT() math_sqrt()
#define GX_FIFO_WRITE(v) gx_fifo_write(v)
#define IO_RD32(a) io_rd32(a)
#define IO_RD16(a) io_rd16(a)
#define IO_RD8(a) io_rd8(a)
#define IO_WR32(a, v) io_wr32(a, v)
#define IO_WR16(a, v) io_wr16(a, v)
#define IO_WR8(a, v) io_wr8(a, v)
#define BLK_LOAD_SLOW(a, n) blk_load_slow(a, n)
#define BLK_STORE_SLOW(a, n) blk_store_slow(a, n)
#define MEM_RD32(a) mem_rd32(a)
#define MEM_RD16(a) mem_rd16(a)
#define MEM_RD8(a) mem_rd8(a)
#define MEM_WR32(a, v) mem_wr32(a, v)
#define MEM_WR16(a, v) mem_wr16(a, v)
#define MEM_WR8(a, v) mem_wr8(a, v)
#endif
/* the general access out of line (cpu.c): page table, then I/O */
u32 mem_rd32(u32 a);
u32 mem_rd16(u32 a);
u32 mem_rd8(u32 a);
void mem_wr32(u32 a, u32 v);
void mem_wr16(u32 a, u32 v);
void mem_wr8(u32 a, u32 v);

/* Guest addresses the compiler knows (globals reached through a folded literal): main RAM, its
 * mirrors and DTCM become host addresses at compile time, I/O a direct call; the page table is for
 * the rest. The 0x027FFxxx system area is main RAM's last page through the mirror. */
/* Main RAM and DTCM sit in one host block at their guest offsets (guest 0x02000000-0x027FFFFF): one
 * bias turns any address in either into a host address. The gap between them (main RAM's mirrors
 * and the system area at 0x027FFxxx, which the page table maps onto main RAM) is never reached
 * through the bias (host builds check). Aligned as defined (mem.c): plain lw/sw. */
typedef struct GuestWindow {
    u8 main[4 << 20];
    u8 gap[0x7E0000 - (4 << 20)];
    u8 dtcm[16 << 10];
} GuestWindow;
extern GuestWindow g_win __attribute__((aligned(64)));
#define g_main (g_win.main)
#define g_dtcm (g_win.dtcm)
#if defined(__psp__)
/* the window's bias (host address of guest 0) lives in s7 for the whole program: -ffixed-23 keeps
 * the compiler off it, the SDK's code saves and restores it, every thread that runs guest code sets
 * it first (RAM_BIAS_INIT) */
register uintptr_t g_ram_bias __asm__("$23");
#define RAM_BIAS g_ram_bias
#define RAM_BIAS_INIT() (g_ram_bias = (uintptr_t)&g_win - 0x02000000u)
#else
#define RAM_BIAS ((uintptr_t)&g_win - 0x02000000u)
#define RAM_BIAS_INIT() ((void)0)
#endif
#define KNOWN(a, top) (__builtin_constant_p(a) && ((a) >> 24) == (top))
#define KNOWN_RAM(a) ((a) - 0x027E0000u < 0x4000u ? g_dtcm + ((a) - 0x027E0000u) : g_main + ((a) & 0x3FFFFFu))

/* The I/O registers the game names most (constant addresses): interrupt enables, DMA fill values,
 * the hardware divider and square root, the geometry FIFO. Handled inline with io.c's effects
 * (reg_write, reg_read32): the rest of the I/O space goes through the slow path. */
extern u8 g_io[0x2000] __attribute__((aligned(16)));
extern volatile u32 g_irq_pending;
extern int g_div_dirty, g_sqrt_dirty;
void math_div(void);
void math_sqrt(void);
void gx_fifo_write(u32 v);

static inline __attribute__((always_inline)) int io_inline_wr(u32 a, u32 v, int size) {
    u32 r = a - 0x04000000u;
    int plain = r == 0x208 || r == 0x210 || (r >= 0x280 && r < 0x2A0) || (r >= 0x2B0 && r < 0x2C0 && r != 0x2B4) ||
                (r >= 0x0E0 && r < 0x0F0);
    if (r == 0x400 && size == 4) {
        GX_FIFO_WRITE(v);
        return 1;
    }
    if (!plain || size == 1) return 0;
    if (size == 4) *(u32 *)&g_io[r & ~3u] = v;
    else *(u16 *)&g_io[r & ~1u] = (u16)v;
    if (r == 0x208 || r == 0x210) g_irq_pending = 1;
    else if (r >= 0x280 && r < 0x2A0) g_div_dirty = 1;
    else if (r >= 0x2B0 && r < 0x2C0) g_sqrt_dirty = 1;
    return 1;
}

static inline __attribute__((always_inline)) int io_inline_rd(u32 a, int size, u32 *out) {
    u32 r = a - 0x04000000u;
    if (size == 1) return 0;
    if (r >= 0x280 && r < 0x2B0) {
        if (g_div_dirty) {
            g_div_dirty = 0;
            MATH_DIV();
        }
    } else if (r >= 0x2B0 && r < 0x2C0) {
        if (g_sqrt_dirty) {
            g_sqrt_dirty = 0;
            MATH_SQRT();
        }
    } else if (!(r == 0x208 || r == 0x210 || (r >= 0x0E0 && r < 0x0F0))) {
        return 0;
    }
    *out = size == 4 ? *(const u32 *)&g_io[r & ~3u] : *(const u16 *)&g_io[r & ~1u];
    return 1;
}

static inline __attribute__((always_inline)) u32 rd32(u32 a) {
    MEMSIM(a);
    if (KNOWN(a, 0x02)) return *(const u32 *)KNOWN_RAM(a & ~3u);
    if (KNOWN(a, 0x04)) {
        u32 v;
        if (io_inline_rd(a & ~3u, 4, &v)) return v;
        return IO_RD32(a & ~3u);
    }
    u8 *p = g_pages[PAGE_OF(a)];
    if (LIKELY(p != 0)) return *(u32 *)(p + (a & (PAGE_MASK & ~3u)));
    return IO_RD32(a & ~3u);
}
static inline __attribute__((always_inline)) u32 rd16(u32 a) {
    MEMSIM(a);
    if (KNOWN(a, 0x02)) return *(const u16 *)KNOWN_RAM(a & ~1u);
    if (KNOWN(a, 0x04)) {
        u32 v;
        if (io_inline_rd(a & ~1u, 2, &v)) return v;
        return IO_RD16(a & ~1u);
    }
    u8 *p = g_pages[PAGE_OF(a)];
    if (LIKELY(p != 0)) return *(u16 *)(p + (a & (PAGE_MASK & ~1u)));
    return IO_RD16(a & ~1u);
}
static inline __attribute__((always_inline)) u32 rd8(u32 a) {
    MEMSIM(a);
    if (KNOWN(a, 0x02)) return *(const u8 *)KNOWN_RAM(a);
    if (KNOWN(a, 0x04)) return IO_RD8(a);
    u8 *p = g_pages[PAGE_OF(a)];
    if (LIKELY(p != 0)) return p[a & PAGE_MASK];
    return IO_RD8(a);
}
static inline __attribute__((always_inline)) void wr32(u32 a, u32 v) {
    MEMSIM(a);
    if (KNOWN(a, 0x02)) {
        *(u32 *)KNOWN_RAM(a & ~3u) = v;
        return;
    }
    if (KNOWN(a, 0x04)) {
        if (!io_inline_wr(a & ~3u, v, 4)) IO_WR32(a & ~3u, v);
        return;
    }
    u8 *p = g_pages[PAGE_OF(a)];
    if (LIKELY(p != 0)) *(u32 *)(p + (a & (PAGE_MASK & ~3u))) = v;
    else IO_WR32(a & ~3u, v);
}
static inline __attribute__((always_inline)) void wr16(u32 a, u32 v) {
    MEMSIM(a);
    if (KNOWN(a, 0x02)) {
        *(u16 *)KNOWN_RAM(a & ~1u) = (u16)v;
        return;
    }
    if (KNOWN(a, 0x04)) {
        if (!io_inline_wr(a & ~1u, v & 0xFFFF, 2)) IO_WR16(a & ~1u, v);
        return;
    }
    u8 *p = g_pages[PAGE_OF(a)];
    if (LIKELY(p != 0)) *(u16 *)(p + (a & (PAGE_MASK & ~1u))) = (u16)v;
    else IO_WR16(a & ~1u, v);
}
static inline __attribute__((always_inline)) void wr8(u32 a, u32 v) {
    MEMSIM(a);
    if (KNOWN(a, 0x02)) {
        *KNOWN_RAM(a) = (u8)v;
        return;
    }
    if (KNOWN(a, 0x04)) {
        IO_WR8(a, v);
        return;
    }
    u8 *p = g_pages[PAGE_OF(a)];
    if (LIKELY(p != 0)) p[a & PAGE_MASK] = (u8)v;
    else IO_WR8(a, v);
}

/* Stack accesses (sp-relative loads and stores, push/pop) go straight to host memory: the stack
 * lies in DTCM or in main RAM, each contiguous on the host, so stk + guest address is the host
 * address. Generated code sets stk at entry and wherever sp may have moved to another region. */
#ifdef RT_TRACE
void stack_check(u32 sp); /* host builds: sp outside DTCM and main RAM */
#endif
static inline __attribute__((always_inline)) u8 *stack_base(u32 sp) {
#ifdef RT_TRACE
    if (UNLIKELY(sp - 0x027E0000u > 0x4000u && sp - 0x02000000u > 0x400000u)) stack_check(sp);
#endif
    if (LIKELY((sp >> 23) == 4)) return (u8 *)RAM_BIAS; /* DTCM and main RAM share the window */
    /* the boot code's first calls run on the BIOS stack (shared WRAM): its page, as mapped */
    u8 *p = g_pages[PAGE_OF(sp)];
    return p ? p - (sp & ~PAGE_MASK) : (u8 *)RAM_BIAS;
}
/* the runtime moved sp (boot, thread switch, interrupt entry, mode switch): refresh the stack base */
static inline void cpu_set_stk(Cpu *c) { c->stk = stack_base(c->r[13]); }
/* generated code at function entry: the stack base (host builds check the caller's) */
#ifdef RT_TRACE
u8 *stk_entry_check(Cpu *c, u32 sp);
#define STK_ENTRY(c, sp) stk_entry_check(c, sp)
#else
#define STK_ENTRY(c, sp) ((c)->stk)
#endif
#define SRD32(a) (*(const u32 *)(stk + (a)))
#define SRD8(a) ((u32)*(const u8 *)(stk + (a)))
#define SWR32(a, v) (*(u32 *)(stk + (a)) = (v))
#define SWR8(a, v) (*(u8 *)(stk + (a)) = (u8)(v))
#define SBLK(a) ((u32 *)(stk + (a)))

/* LDM/STM/PUSH/POP: one page lookup for the whole block when it lies in one mapped page (the stack
 * always does); otherwise word by word through rd32/wr32 via a scratch buffer. */
extern u32 g_blk_scratch[16];
u32 *blk_load_slow(u32 a, u32 n);
void blk_store_slow(u32 a, u32 n);
static inline __attribute__((always_inline)) u32 *blk(u32 a, u32 len) {
#ifdef RT_MEMSIM
    for (u32 o = 0; o < len; o += 4) memsim(a + o);
#endif
    u8 *p = g_pages[PAGE_OF(a)];
    u32 o = a & (PAGE_MASK & ~3u);
    if (LIKELY(p != 0 && o + len <= 0x4000u)) return (u32 *)(p + o);
    return 0;
}

static inline u32 ror32(u32 v, u32 n) { n &= 31; return n ? (v >> n) | (v << (32 - n)) : v; }

/* An unaligned LDR rotates the aligned word so the addressed byte lands in bits 0-7 (the SDK's
 * strlen relies on it). The recompiler uses plain rd32 where the address is known to be aligned. */
#ifdef RT_TRACE
void unaligned_ldr(u32 a); /* host builds report LDRs from unaligned addresses (rotated by the ARM9) */
#endif
static inline __attribute__((always_inline)) u32 ldr_rot(u32 a) {
#ifdef RT_TRACE
    if (UNLIKELY(a & 3)) unaligned_ldr(a);
#endif
    u32 v = rd32(a), s = (a & 3) << 3;
    return (v >> s) | (v << ((32 - s) & 31));
}

/* Generic accesses carry the guest instruction they come from (tools/recomp/recomp.py SITE_RE): plain
 * accesses, except in the host's census of which memory each site reaches (make hostsites). */
#ifdef RT_SITES
void site_note(u32 site, u32 a, u32 size);
#define SITE_NOTE(s, a, n) site_note(s, a, n)
#else
#define SITE_NOTE(s, a, n) ((void)0)
#endif
/* Sites the census (extracted/sites.tsv) saw reach only main RAM and DTCM: one test that the address
 * is in the window and the host address inline; the general access out of line when the test fails
 * (always right, only slower). The census build (RT_SITES) keeps recording them. */
#if defined(RT_TRACE)
extern u32 g_site_miss; /* host: window sites that reached other memory */
void site_gap(u32 site, u32 a); /* host: a window site reached the gap between main RAM and DTCM */
#define SITE_MISS() (g_site_miss++)
#define SITE_GAP(s, a) (UNLIKELY(((a) - 0x02400000u) < 0x3E0000u || ((a) - 0x027E4000u) < 0x1C000u) ? site_gap(s, a) : (void)0)
#else
#define SITE_MISS() ((void)0)
#define SITE_GAP(s, a) ((void)0)
#endif
#define IN_WIN(a) LIKELY(((a) >> 23) == 4)
#define SITE_RD(W, T, MASK, s, a)                                                                  \
    ({                                                                                            \
        u32 a_ = (a), v_;                                                                         \
        SITE_NOTE(s, a_, sizeof(T));                                                              \
        MEMSIM(a_);                                                                               \
        if (IN_WIN(a_)) {                                                                         \
            SITE_GAP(s, a_);                                                                      \
            v_ = *(const T *)(RAM_BIAS + (a_ & MASK));                                            \
        } else {                                                                                  \
            SITE_MISS();                                                                          \
            v_ = MEM_RD##W(a_);                                                                   \
        }                                                                                         \
        v_;                                                                                       \
    })
#define SITE_WR(W, T, MASK, s, a, v)                                                               \
    do {                                                                                          \
        u32 a_ = (a), v_ = (v);                                                                   \
        SITE_NOTE(s, a_, sizeof(T));                                                              \
        MEMSIM(a_);                                                                               \
        if (IN_WIN(a_)) {                                                                         \
            SITE_GAP(s, a_);                                                                      \
            *(T *)(RAM_BIAS + (a_ & MASK)) = (T)v_;                                               \
        } else {                                                                                  \
            SITE_MISS();                                                                          \
            MEM_WR##W(a_, v_);                                                                    \
        }                                                                                         \
    } while (0)
/* W: the census saw only main RAM and DTCM, always aligned; WA: the same, sometimes unaligned (the
 * address aligned down as the ARM9 does) */
#define RD16W(s, a) SITE_RD(16, u16, ~0u, s, a)
#define RD8W(s, a) SITE_RD(8, u8, ~0u, s, a)
#define LDRWW(s, a) SITE_RD(32, u32, ~0u, s, a)
#define WR32W(s, a, v) SITE_WR(32, u32, ~0u, s, a, v)
#define WR16W(s, a, v) SITE_WR(16, u16, ~0u, s, a, v)
#define WR8W(s, a, v) SITE_WR(8, u8, ~0u, s, a, v)
#define RD16WA(s, a) SITE_RD(16, u16, ~1u, s, a)
#define RD8WA(s, a) SITE_RD(8, u8, ~0u, s, a)
#define LDRWWA(s, a) SITE_RD(32, u32, ~3u, s, a)
#define WR32WA(s, a, v) SITE_WR(32, u32, ~3u, s, a, v)
#define WR16WA(s, a, v) SITE_WR(16, u16, ~1u, s, a, v)
#define WR8WA(s, a, v) SITE_WR(8, u8, ~0u, s, a, v)
#define BLKW_(s, a, len)                                                                              \
    ({                                                                                            \
        u32 b_ = (a);                                                                             \
        SITE_NOTE(s, b_, 4);                                                                      \
        IN_WIN(b_) && ((b_ + (len)-1) >> 23) == 4 && !(b_ & 3) ? (SITE_GAP(s, b_), (u32 *)(RAM_BIAS + b_)) : blk(b_, len); \
    })
#define BLKW(s, a, len) BLKW_(s, a, len)
#define BLKWA(s, a, len) BLKW_(s, a, len)
/* U: the same sites in functions the profile saw run (hot), whose census covered them: on the PSP
 * (RT_TRUST_SITES) the window test and its out-of-line slow path go. The address is kept inside the
 * window (its low 23 bits, one ext): the census cannot see every pointer (courses 3 and 8 follow a null
 * one), and past the window there is no memory. Blocks keep their test: one may run past the window's
 * end. Host builds keep every test and report any miss (site_umiss). */
#if defined(RT_TRUST_SITES) && !defined(RT_TRACE) && !defined(RT_SITES) && !defined(RT_MEMSIM)
#ifndef RT_TRUST_U_PLAIN
#define SITE_RDU(T, MASK, a) (*(const T *)(RAM_BIAS + 0x02000000u + ((u32)(a) & (0x7FFFFFu & (MASK)))))
#define SITE_WRU(T, MASK, a, v) (*(T *)(RAM_BIAS + 0x02000000u + ((u32)(a) & (0x7FFFFFu & (MASK)))) = (T)(v))
#define BLKWU(s, a, len) BLKW(s, a, len)
#else /* (measurement: straight through the bias, whatever the address) */
#define SITE_RDU(T, MASK, a) (*(const T *)(RAM_BIAS + ((u32)(a) & (MASK))))
#define SITE_WRU(T, MASK, a, v) (*(T *)(RAM_BIAS + ((u32)(a) & (MASK))) = (T)(v))
#define BLKWU(s, a, len) ((u32 *)(RAM_BIAS + (u32)(a)))
#endif
#define RD16WU(s, a) SITE_RDU(u16, ~0u, a)
#define RD8WU(s, a) SITE_RDU(u8, ~0u, a)
#define LDRWWU(s, a) SITE_RDU(u32, ~0u, a)
#define WR32WU(s, a, v) SITE_WRU(u32, ~0u, a, v)
#define WR16WU(s, a, v) SITE_WRU(u16, ~0u, a, v)
#define WR8WU(s, a, v) SITE_WRU(u8, ~0u, a, v)
#define RD16WAU(s, a) SITE_RDU(u16, ~1u, a)
#define RD8WAU(s, a) SITE_RDU(u8, ~0u, a)
#define LDRWWAU(s, a) SITE_RDU(u32, ~3u, a)
#define WR32WAU(s, a, v) SITE_WRU(u32, ~3u, a, v)
#define WR16WAU(s, a, v) SITE_WRU(u16, ~1u, a, v)
#define WR8WAU(s, a, v) SITE_WRU(u8, ~0u, a, v)
#define BLKWAU(s, a, len) BLKWU(s, a, len)
/* M: the same in functions that run only in the race scene (tools/recomp/race_only.txt), many callers
 * or not: the address is kept inside the window (its low 23 bits, one ext), so a pointer the census
 * never saw reads or writes somewhere in the window, as an unchecked one would on the DS, and never
 * leaves the PSP's memory */
#ifndef RT_TRUST_M_PLAIN
#define SITE_RDM(T, MASK, a) (*(const T *)(RAM_BIAS + 0x02000000u + ((u32)(a) & (0x7FFFFFu & (MASK)))))
#define SITE_WRM(T, MASK, a, v) (*(T *)(RAM_BIAS + 0x02000000u + ((u32)(a) & (0x7FFFFFu & (MASK)))) = (T)(v))
#else /* (measurement: the U form for them too) */
#define SITE_RDM SITE_RDU
#define SITE_WRM SITE_WRU
#endif
#define RD16WM(s, a) SITE_RDM(u16, ~0u, a)
#define RD8WM(s, a) SITE_RDM(u8, ~0u, a)
#define LDRWWM(s, a) SITE_RDM(u32, ~0u, a)
#define WR32WM(s, a, v) SITE_WRM(u32, ~0u, a, v)
#define WR16WM(s, a, v) SITE_WRM(u16, ~0u, a, v)
#define WR8WM(s, a, v) SITE_WRM(u8, ~0u, a, v)
#define RD16WAM(s, a) SITE_RDM(u16, ~1u, a)
#define RD8WAM(s, a) SITE_RDM(u8, ~0u, a)
#define LDRWWAM(s, a) SITE_RDM(u32, ~3u, a)
#define WR32WAM(s, a, v) SITE_WRM(u32, ~3u, a, v)
#define WR16WAM(s, a, v) SITE_WRM(u16, ~1u, a, v)
#define WR8WAM(s, a, v) SITE_WRM(u8, ~0u, a, v)
#define BLKWM BLKW /* (blocks keep their test: one may run past the window's end) */
#define BLKWAM BLKWA
#elif defined(RT_TRACE)
/* host: the W forms, and a hot site that leaves the window is reported (it would be wrong unchecked) */
void site_umiss(u32 site, u32 a);
#define UCHK(s, a) (IN_WIN(a) && ((a) - 0x02400000u) >= 0x3E0000u && ((a) - 0x027E4000u) >= 0x1C000u ? (void)0 : site_umiss(s, a))
#define RD16WU(s, a) (UCHK(s, a), RD16W(s, a))
#define RD8WU(s, a) (UCHK(s, a), RD8W(s, a))
#define LDRWWU(s, a) (UCHK(s, a), LDRWW(s, a))
#define WR32WU(s, a, v) do { UCHK(s, a); WR32W(s, a, v); } while (0)
#define WR16WU(s, a, v) do { UCHK(s, a); WR16W(s, a, v); } while (0)
#define WR8WU(s, a, v) do { UCHK(s, a); WR8W(s, a, v); } while (0)
#define RD16WAU(s, a) (UCHK(s, a), RD16WA(s, a))
#define RD8WAU(s, a) (UCHK(s, a), RD8WA(s, a))
#define LDRWWAU(s, a) (UCHK(s, a), LDRWWA(s, a))
#define WR32WAU(s, a, v) do { UCHK(s, a); WR32WA(s, a, v); } while (0)
#define WR16WAU(s, a, v) do { UCHK(s, a); WR16WA(s, a, v); } while (0)
#define WR8WAU(s, a, v) do { UCHK(s, a); WR8WA(s, a, v); } while (0)
#define BLKWU(s, a, len) (UCHK(s, a), UCHK(s, (a) + (len) - 1), BLKW(s, a, len))
#define BLKWAU BLKWU
#define RD16WM RD16WU
#define RD8WM RD8WU
#define LDRWWM LDRWWU
#define WR32WM WR32WU
#define WR16WM WR16WU
#define WR8WM WR8WU
#define RD16WAM RD16WAU
#define RD8WAM RD8WAU
#define LDRWWAM LDRWWAU
#define WR32WAM WR32WAU
#define WR16WAM WR16WAU
#define WR8WAM WR8WAU
#define BLKWM BLKWU
#define BLKWAM BLKWAU
#else
#define RD16WU RD16W
#define RD8WU RD8W
#define LDRWWU LDRWW
#define WR32WU WR32W
#define WR16WU WR16W
#define WR8WU WR8W
#define RD16WAU RD16WA
#define RD8WAU RD8WA
#define LDRWWAU LDRWWA
#define WR32WAU WR32WA
#define WR16WAU WR16WA
#define WR8WAU WR8WA
#define BLKWU BLKW
#define BLKWAU BLKWA
#define RD16WM RD16W
#define RD8WM RD8W
#define LDRWWM LDRWW
#define WR32WM WR32W
#define WR16WM WR16W
#define WR8WM WR8W
#define RD16WAM RD16WA
#define RD8WAM RD8WA
#define LDRWWAM LDRWWA
#define WR32WAM WR32WA
#define WR16WAM WR16WA
#define WR8WAM WR8WA
#define BLKWM BLKW
#define BLKWAM BLKWA
#endif
#define RD16S(s, a) (SITE_NOTE(s, a, 2), rd16(a))
#define RD8S(s, a) (SITE_NOTE(s, a, 1), rd8(a))
#define WR32S(s, a, v) (SITE_NOTE(s, a, 4), wr32(a, v))
#define WR16S(s, a, v) (SITE_NOTE(s, a, 2), wr16(a, v))
#define WR8S(s, a, v) (SITE_NOTE(s, a, 1), wr8(a, v))
#define LDR_ROTS(s, a) (SITE_NOTE(s, a, 4), ldr_rot(a))
#define BLKS(s, a, len) (SITE_NOTE(s, a, 4), blk(a, len))

/* A word load the host never saw unaligned: the aligned word (host builds check it and report the
 * load's address; those keep ldr_rot, see ROT_PCS in tools/recomp/recomp.py). */
#ifdef RT_TRACE
u32 ldrw_check(u32 pc, u32 a);
#define LDRW(pc, a) (SITE_NOTE(pc, a, 4), ldrw_check(pc, a))
#else
#define LDRW(pc, a) rd32(a)
#endif

/* Register-specified shifts (amount 0..255) and their carry-out. */
static inline u32 sh_lsl(u32 v, u32 s) { return s >= 32 ? 0 : v << s; }
static inline u32 sh_lsr(u32 v, u32 s) { return s >= 32 ? 0 : v >> s; }
static inline u32 sh_asr(u32 v, u32 s) { return s >= 32 ? (u32)((s32)v >> 31) : (u32)((s32)v >> s); }
static inline u32 sh_ror(u32 v, u32 s) { return ror32(v, s); }
static inline u32 shc_lsl(u32 v, u32 s, u32 c) { return s == 0 ? c : s < 32 ? (v >> (32 - s)) & 1 : s == 32 ? v & 1 : 0; }
static inline u32 shc_lsr(u32 v, u32 s, u32 c) { return s == 0 ? c : s < 32 ? (v >> (s - 1)) & 1 : s == 32 ? v >> 31 : 0; }
static inline u32 shc_asr(u32 v, u32 s, u32 c) { return s == 0 ? c : s < 32 ? (v >> (s - 1)) & 1 : v >> 31; }
static inline u32 shc_ror(u32 v, u32 s, u32 c) { return s == 0 ? c : (v >> ((s - 1) & 31)) & 1; }

static inline u32 clz32(u32 v) { return v ? (u32)__builtin_clz(v) : 32; }

static inline u32 qsat(s64 v) { return v > 0x7FFFFFFF ? 0x7FFFFFFFu : v < -0x80000000LL ? 0x80000000u : (u32)(s32)v; }
static inline u32 qadd(u32 a, u32 b) { return qsat((s64)(s32)a + (s32)b); }
static inline u32 qsub(u32 a, u32 b) { return qsat((s64)(s32)a - (s32)b); }
static inline u32 qdadd(u32 a, u32 b) { return qadd(a, qadd(b, b)); }
static inline u32 qdsub(u32 a, u32 b) { return qsub(a, qadd(b, b)); }
