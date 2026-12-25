/* Indirect calls: guest address -> recompiled function. */
#include <stdint.h>
#include <string.h>
#include "rt.h"

extern const FuncEntry g_funcs_main[];
extern const int g_funcs_main_count;
extern const FuncEntry g_funcs_ov1[];
extern const int g_funcs_ov1_count;

/* Overlay 1 (offline game) shares its address range with overlay 0 (online play): which one is in
 * memory is checked against a signature of overlay 1 after any card transfer. */
#define OVL_LO 0x021804C0u
#define OVL_HI 0x021E0000u
extern u32 g_ovl_gen;
u8 g_ov1_sig[64];
u32 g_ov1_sig_addr;
static u32 checked_gen = ~0u;
static int ov1_loaded;

static const FuncEntry *find(const FuncEntry *t, int n, u32 a) {
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        u32 ma = t[mid].addr & ~1u;
        if (ma == a) return &t[mid];
        if (ma < a) lo = mid + 1;
        else hi = mid - 1;
    }
    return 0;
}

static const FuncEntry *lookup_slow(u32 a) {
    if (a >= OVL_LO && a < OVL_HI) {
        if (checked_gen != g_ovl_gen) {
            checked_gen = g_ovl_gen;
            ov1_loaded = memcmp(&g_main[g_ov1_sig_addr & 0x3FFFFF], g_ov1_sig, sizeof g_ov1_sig) == 0;
        }
        return ov1_loaded ? find(g_funcs_ov1, g_funcs_ov1_count, a) : 0;
    }
    return find(g_funcs_main, g_funcs_main_count, a);
}

/* direct-mapped cache in front of the binary search; flushed when the overlay may have changed. An
 * entry holds the function itself (bit 0: a NativeFn), not its FuncEntry: a call reads one line of
 * the cache, not that and then a line of the 40 KB function table (on the PSP each a likely data-cache
 * miss, the second waiting on the first) */
#define CACHE 4096
static struct {
    u32 addr;
    uintptr_t fn; /* 0: not looked up */
} cache[CACHE];
static u32 cache_gen = ~0u;

uintptr_t wfc_override(u32 a);
extern int wfc_race;
static uintptr_t lookup_fn(u32 a) {
    a &= ~1u;
    if (UNLIKELY(wfc_race)) {
        uintptr_t w = wfc_override(a);
        if (w) return w;
    }
    if (UNLIKELY(cache_gen != g_ovl_gen)) {
        memset(cache, 0, sizeof cache);
        cache_gen = g_ovl_gen;
    }
    u32 i = (a >> 1) & (CACHE - 1);
    if (LIKELY(cache[i].addr == a && cache[i].fn)) return cache[i].fn;
    const FuncEntry *e = lookup_slow(a);
    if (!e) return 0;
    uintptr_t f = (uintptr_t)e->fn | (e->addr & 1);
    cache[i].addr = a;
    cache[i].fn = f;
    return f;
}

int lookup_known(u32 a) { return lookup_fn(a) != 0; }

const FuncEntry *lookup(u32 a) { return lookup_slow(a & ~1u); }

/* a native function called with the context's registers; the context's callee-saved registers come
 * back as they were (the function's own legacy calls put its values there) */
static void call_native(Cpu *c, NativeFn f) {
    const u32 s4 = c->r[4], s5 = c->r[5], s6 = c->r[6], s7 = c->r[7], s8 = c->r[8], s9 = c->r[9], s10 = c->r[10],
              s11 = c->r[11], s13 = c->r[13];
    u8 *const stk = c->stk;
    u64 rv = f(c, s13, c->r[0], c->r[1], c->r[2], c->r[3]);
    c->r[4] = s4, c->r[5] = s5, c->r[6] = s6, c->r[7] = s7, c->r[8] = s8, c->r[9] = s9, c->r[10] = s10, c->r[11] = s11;
    c->r[13] = s13, c->stk = stk;
    c->r[0] = (u32)rv;
    c->r[1] = (u32)(rv >> 32);
}

void call_indirect(Cpu *c, u32 addr) {
#ifdef RT_PROFILE
    u32 prof_prev = g_prof_fn;
    g_prof_fn = PROF_DISPATCH;
    uintptr_t f = lookup_fn(addr);
    g_prof_fn = prof_prev;
#else
    uintptr_t f = lookup_fn(addr);
#endif
    if (UNLIKELY(!f)) {
        c->r[15] = addr;
        cpu_fault(c, addr, "call to an address with no recompiled function");
    }
    if (f & 1) call_native(c, (NativeFn)(f & ~(uintptr_t)1));
    else if (UNLIKELY(f == (uintptr_t)interp_arm || f == (uintptr_t)interp_thumb)) interp_run(c, addr, f == (uintptr_t)interp_thumb);
    else ((GuestFn)f)(c);
}

void jump_indirect(Cpu *c, u32 addr, u32 entry_lr) {
    /* the target returns to whatever is in lr now; if that is not our caller, continue there */
    u32 cont = c->r[14];
    c->ret = cont;
    call_indirect(c, addr);
    if (cont != entry_lr) {
        c->ret = entry_lr;
        call_indirect(c, cont);
    }
}

void call_guest(Cpu *c, u32 addr) {
    c->ret = c->r[14];
    call_indirect(c, addr);
}
