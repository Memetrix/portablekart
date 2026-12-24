/* Direct boot: what the DS firmware leaves in memory before jumping to the ARM9 entry point, then
 * the recompiled entry point itself. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"

Cpu g_cpu;
u8 g_rom_header[0x200];
extern u8 g_ov1_sig[64];
extern u32 g_ov1_sig_addr;
extern u32 g_bank_sp[32];

static u32 le32(const u8 *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }

/* Backward LZ used by the NitroSDK for the static module and overlays (decompresses in place;
 * `buf` must have room for the decompressed size). Returns the decompressed length. */
static u32 blz(u8 *buf, u32 len) {
    u32 inf = le32(buf + len - 8), extra = le32(buf + len - 4);
    if (!extra) return len;
    u32 enc = inf & 0xFFFFFF, hdr = inf >> 24;
    u32 src = len - hdr, dst = len + extra, end = len - enc;
    while (src > end) {
        u8 flags = buf[--src];
        for (int i = 0; i < 8 && src > end; i++, flags <<= 1) {
            if (flags & 0x80) {
                src -= 2;
                u32 pair = buf[src] | (buf[src + 1] << 8);
                u32 n = (pair >> 12) + 3, disp = (pair & 0xFFF) + 3;
                for (u32 k = 0; k < n; k++, dst--) buf[dst - 1] = buf[dst - 1 + disp];
            } else {
                buf[--dst] = buf[--src];
            }
        }
    }
    return len + extra;
}

/* Firmware user settings as the reference emulator (DeSmuME) presents them, so the reference and the
 * host build see the same profile; the PSP replaces nickname and language with the console's own
 * (plat_user_profile in runtime/psp/ui.c). */
const u8 g_user_settings[0x70] = {
    0x05, 0x00, 0x07, 0x06, 0x17, 0x00, 0x44, 0x00, 0x65, 0x00, 0x53, 0x00, 0x6d, 0x00, 0x75, 0x00,
    0x4d, 0x00, 0x45, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0x00, 0x44, 0x00, 0x65, 0x00,
    0x53, 0x00, 0x6d, 0x00, 0x75, 0x00, 0x4d, 0x00, 0x45, 0x00, 0x20, 0x00, 0x6d, 0x00, 0x61, 0x00,
    0x6b, 0x00, 0x65, 0x00, 0x73, 0x00, 0x20, 0x00, 0x79, 0x00, 0x6f, 0x00, 0x75, 0x00, 0x20, 0x00,
    0x68, 0x00, 0x61, 0x00, 0x70, 0x00, 0x70, 0x00, 0x79, 0x00, 0x21, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x21, 0x21, 0x00, 0x0e,
    0x00, 0x08, 0xe1, 0x81, 0x31, 0xfc, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static void load_ov1_signature(void) {
    u32 ovt = le32(g_rom_header + 0x50), fat = le32(g_rom_header + 0x48);
    u8 e[32];
    plat_rom_read(ovt + 32 * 1, e, 32);
    u32 addr = le32(e + 4), size = le32(e + 8), file = le32(e + 24), flags = le32(e + 28);
    u8 f[8];
    plat_rom_read(fat + 8 * file, f, 8);
    u32 start = le32(f), end = le32(f + 4);
    u8 *buf = malloc(size + 0x100);
    plat_rom_read(start, buf, end - start);
    if (flags & 0x01000000) blz(buf, flags & 0xFFFFFF);
    /* a stretch of code past the start (overlay 0 begins with the same SDK glue) */
    g_ov1_sig_addr = addr + 0x100;
    memcpy(g_ov1_sig, buf + 0x100, sizeof g_ov1_sig);
    free(buf);
}

void bench_log(void);

void boot_run(void) {
#ifdef RT_PROFILE
    bench_log(); /* (~0.2 s of memory and code timing: profiler builds only) */
#endif
#ifdef RT_TRACE
    const char *w = getenv("MKDS_WATCH");
    for (int i = 0; w && *w && i < 4; i++) {
        g_watch[i] = (u32)strtoul(w, (char **)&w, 16);
        if (*w == ',') w++;
    }
#endif
    plat_rom_read(0, g_rom_header, sizeof g_rom_header);
    u32 arm9_off = le32(g_rom_header + 0x20), entry = le32(g_rom_header + 0x24);
    u32 ram = le32(g_rom_header + 0x28), size = le32(g_rom_header + 0x2C);

    mem_init();
    memset(g_io, 0, sizeof g_io);

    /* static module: loaded compressed by the firmware and decompressed by crt0 on the DS; here it is
     * decompressed now and the module parameters say "not compressed" */
    u8 *img = &g_main[ram & 0x3FFFFF];
    plat_rom_read(arm9_off, img, size);
    u32 footer[3];
    plat_rom_read(arm9_off + size, footer, 12);
    u32 mp = footer[1];
    u32 cend = le32(img + mp + 20);
    if (cend) {
        u32 clen = cend - ram, tail = size - clen;
        u8 *t = malloc(tail);
        memcpy(t, img + clen, tail);
        u32 dlen = blz(img, clen);
        memcpy(img + dlen, t, tail);
        free(t);
        memset(img + mp + 20, 0, 4);
    }

    /* system area the firmware fills in */
    memcpy(&g_main[0x3FFE00], g_rom_header, 0x170);
    MAIN32(0x027FF800) = 0x00001FC2;
    MAIN32(0x027FF804) = 0x00001FC2;
    MAIN16(0x027FF808) = (u16)le32(g_rom_header + 0x15E);
    MAIN32(0x027FFC00) = 0x00001FC2;
    MAIN32(0x027FFC40) = 1; /* booted from card */
    memcpy(&g_main[0x3FFC80], g_user_settings, sizeof g_user_settings);
    if (plat_user_profile) plat_user_profile(&g_main[0x3FFC80]); /* the console's nickname and language */

    load_ov1_signature();
    mwatch_init();
    arm7_init();
    gx_init();

    memset(&g_cpu, 0, sizeof g_cpu);
    g_cpu.cpsr = MODE_SYS | 0xC0;
    g_cpu.r[13] = 0x0380FD80;
    g_cpu.r[14] = 0;
    cpu_set_stk(&g_cpu);
    plat_log("boot: entry %08X, ARM9 %u bytes\n", entry, size);
    call_guest(&g_cpu, entry);
    plat_fatal("entry point returned");
}
