/* The ARM7 is not run: this file answers the ARM9 on the IPC registers the way the SDK's ARM7
 * components would. Messages are 32-bit words: tag in bits 0-4, error bit 5, data in bits 6-31. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "net.h"
#include "snd.h"

#define PXI_TAG(w) ((w) & 31)
#define PXI_DATA(w) ((w) >> 6)

enum { TAG_EX = 0, TAG_USER0, TAG_USER1, TAG_SYSTEM, TAG_NVRAM, TAG_RTC, TAG_TOUCH, TAG_SOUND, TAG_PM, TAG_MIC,
       TAG_WM, TAG_FS, TAG_OS, TAG_CTRDG, TAG_CARD, TAG_WVR, TAG_CTRDG_EX };

static const char *tag_name[32] = {"ex", "user0", "user1", "system", "nvram", "rtc", "touch", "sound", "pm", "mic",
                                   "wm", "fs", "os", "ctrdg", "card", "wvr", "ctrdg_ex"};

/* FIFO from ARM7 to ARM9 */
static u32 rx[16];
static int rx_head, rx_count;
static u32 arm7_sync;  /* ARM7's IPCSYNC output nibble */

static void reply(u32 w) {
    if (rx_count == 16) {
        plat_log("ipc: ARM7->ARM9 FIFO full, dropping %08X\n", w);
        return;
    }
    rx[(rx_head + rx_count) % 16] = w;
    rx_count++;
    if (IO16(0x184) & 0x400) irq_raise(IRQ_FIFO_RECV);
}

static void reply_tag(int tag, u32 data, int err) { reply((u32)tag | (err ? 0x20 : 0) | (data << 6)); }
void arm7_reply_tag(int tag, u32 data, int err) { reply_tag(tag, data, err); }
void wm_command(u32 blk);

/* --- IPCSYNC: the PXI init handshake counts the ARM7's value down to 0 --------------------- */

void ipc_write_sync(u32 v) {
    u32 arm9_out = (v >> 8) & 0xF;
    arm7_sync = (arm9_out - 1) & 0xF;
    IO16(0x180) = (u16)((IO16(0x180) & 0xFFF0) | arm7_sync);
}

/* --- FIFO --------------------------------------------------------------------------------------- */

u32 ipc_fifocnt_read(void) {
    u32 v = IO16(0x184) & 0x8404; /* enable, recv irq enable, send irq enable */
    v |= 1;                       /* send FIFO empty: the ARM7 drains it at once */
    if (rx_count == 0) v |= 0x100;
    if (rx_count == 16) v |= 0x200;
    return v;
}

void ipc_write_fifocnt(u32 v) {
    if (v & 8) { /* clear send FIFO */
    }
    IO16(0x184) = (u16)(v & 0xC404);
    if ((v & 0x400) && rx_count) irq_raise(IRQ_FIFO_RECV);
}

u32 ipc_recv(void) {
    if (!rx_count) return 0;
    u32 w = rx[rx_head];
    rx_head = (rx_head + 1) % 16;
    rx_count--;
    return w;
}

static int logged[32];

/* --- firmware flash (NVRAM) ---------------------------------------------------------------------- */

/* A synthetic 256 KB firmware: header with the MAC address and the user settings block (two copies,
 * with update counter and CRC), the same profile as boot.c puts in RAM. */
static u8 firmware[0xA00]; /* its first 512 bytes and last 2 KB (the Wi-Fi settings, the user's); the rest reads as erased flash */
static u8 *fw_at(u32 a) {
    static u8 erased;
    a &= (256u << 10) - 1;
    if (a < 0x200) return firmware + a;
    if (a >= 0x3F800) return firmware + 0x200 + (a - 0x3F800);
    erased = 0xFF;
    return &erased;
}
extern const u8 g_user_settings[0x70];

static u16 crc16_buf(u16 crc, const u8 *p, u32 n) {
    static const u16 tbl[8] = {0xC0C1, 0xC181, 0xC301, 0xC601, 0xCC01, 0xD801, 0xF001, 0xA001};
    for (u32 i = 0; i < n; i++) {
        crc ^= p[i];
        for (int j = 0; j < 8; j++) {
            int carry = crc & 1;
            crc >>= 1;
            if (carry) crc ^= tbl[j] << (7 - j);
        }
    }
    return crc;
}

static void firmware_init(void) {
    memset(firmware, 0xFF, sizeof firmware);
    memset(firmware, 0, 0x200);
    u32 user = 0x3FE00;
    firmware[0x20] = (u8)(user >> 3);
    firmware[0x21] = (u8)(user >> 11);
    /* the console's wireless MAC address: its network id (net.c), so every copy differs */
    u8 mac[6];
    net_mac(mac);
    memcpy(firmware + 0x36, mac, 6);
    firmware[0x1D] = 0xFF; /* console type: DS */
    for (int copy = 0; copy < 2; copy++) {
        u8 *u = fw_at(user + 0x100u * (u32)copy);
        memset(u, 0, 0x100);
        memcpy(u, g_user_settings, 0x70);
        if (plat_user_profile) plat_user_profile(u); /* the console's own nickname and language */
        u[0x70] = (u8)copy; /* update counter */
        u16 crc = crc16_buf(0xFFFF, u, 0x70);
        u[0x72] = (u8)crc;
        u[0x73] = (u8)(crc >> 8);
    }
}

/* the console's profile as the game reads it (nickname UTF-16 at +6, 10 characters) */
const u8 *arm7_user_settings(void) { return fw_at(0x3FE00); }

/* SPI-style PXI packets (NVRAM, touch): 16-bit payloads, start bit 25, end bit 24, index 16-23 */
#define SPI_START 0x2000000u
#define SPI_END 0x1000000u

static u16 nv_pkt[16];
static int nv_n;

static u8 nv_sr; /* flash status register: bit 0 busy, bit 1 write enabled */

/* payload as a byte stream (big-endian halfwords after the command byte) */
static u32 nv_byte(int i) { return (nv_pkt[(i + 1) / 2] >> ((i + 1) & 1 ? 0 : 8)) & 0xFF; }
static u32 nv_bytes(int i, int n) {
    u32 v = 0;
    for (int k = 0; k < n; k++) v = (v << 8) | nv_byte(i + k);
    return v;
}

static void nvram_packet(void) {
    u32 cmd = nv_pkt[0] >> 8;
    switch (cmd) {
    case 0x20: nv_sr |= 2; reply_tag(TAG_NVRAM, 0, 0); return;    /* write enable */
    case 0x21: nv_sr &= ~2; reply_tag(TAG_NVRAM, 0, 0); return;   /* write disable */
    case 0x22: wr8(nv_bytes(0, 4), nv_sr); reply_tag(TAG_NVRAM, 0, 0); return; /* read status */
    case 0x25: { /* page write: address, size, source */
        u32 addr = nv_bytes(0, 3), size = nv_bytes(3, 2), src = nv_bytes(5, 4);
        for (u32 i = 0; i < size; i++) *fw_at(addr + i) = (u8)rd8(src + i);
        nv_sr &= ~2;
        plat_log("nvram: wrote %u bytes at %06X from %08X:", size, addr, src);
        for (int i = 0; i < nv_n; i++) plat_log(" %04X", nv_pkt[i]);
        plat_log("\n");
        reply_tag(TAG_NVRAM, 0, 0);
        return;
    }
    case 0x23: { /* read */
        u32 addr = ((u32)(nv_pkt[0] & 0xFF) << 16) | nv_pkt[1];
        u32 size = ((u32)nv_pkt[2] << 16) | nv_pkt[3];
        u32 dst = ((u32)nv_pkt[4] << 16) | nv_pkt[5];
        for (u32 i = 0; i < size; i++) wr8(dst + i, *fw_at(addr + i));
        reply_tag(TAG_NVRAM, 0, 0);
        break;
    }
    default:
        plat_log("ipc: nvram command %02X not handled:", cmd);
        for (int i = 0; i < nv_n; i++) plat_log(" %04X", nv_pkt[i]);
        plat_log("\n");
        reply_tag(TAG_NVRAM, 0, 0);
        break;
    }
}

static void nvram_word(u32 w) {
    u32 d = PXI_DATA(w);
    if (d & SPI_START) nv_n = 0;
    if (nv_n < 16) nv_pkt[nv_n++] = (u16)d;
    if (d & SPI_END) nvram_packet();
}

/* --- real-time clock: the ARM7 writes BCD date/time to the system area and acknowledges -------- */

static u8 bcd(u32 v) { return (u8)(((v / 10) << 4) | (v % 10)); }

static void rtc_word(u32 w) {
    u32 d = PXI_DATA(w);
    u32 cmd = (d >> 8) & 0x7F;
    u32 y, mo, da, dow, h, mi, se;
    plat_clock(&y, &mo, &da, &dow, &h, &mi, &se);
    switch (cmd) {
    case 0x10: case 0x11: case 0x12: /* read date+time / date / time */
        g_main[0x3FFDE8] = bcd(y % 100);
        g_main[0x3FFDE9] = bcd(mo);
        g_main[0x3FFDEA] = bcd(da);
        g_main[0x3FFDEB] = (u8)dow;
        g_main[0x3FFDEC] = bcd(h);
        g_main[0x3FFDED] = bcd(mi);
        g_main[0x3FFDEE] = bcd(se);
        g_main[0x3FFDEF] = 0;
        break;
    default:
        if (logged[TAG_RTC]++ < 8) plat_log("ipc: rtc command %02X acknowledged without action\n", cmd);
        break;
    }
    reply_tag(TAG_RTC, cmd << 8, 0);
}

/* --- microphone (balloon battle blows into it): commands acknowledged with their code and result
 * 0 like the power manager's; auto sampling's start (41: flags, buffer, size, timer rate, as 16-bit halves) leaves its ring buffer
 * silent and the last sampled address (HW_MIC_LAST_ADDRESS, 027FFF90) at the buffer's start, as a
 * DS with a quiet microphone would have it somewhere in the buffer. Left at 0, the battle's blow
 * detector (0201EC30) took (0 - buffer) & 0xFFFF, ~37 KB, as the newest sample's offset and scanned
 * that much memory past its 1 KB buffer every frame: 93% of a battle frame's guest instructions --- */

static u16 mic_pkt[8];
static int mic_n;
static u32 mic_buf, mic_size;
volatile int g_mic_on;   /* the game samples: the platform listens (runtime/psp/mic.c) */
volatile int g_mic_blow; /* and says here that somebody blows into the microphone */

/* The detector is tuned to the DS's own microphone (the level, the crossings a second, how their lengths
 * spread), which no other one matches: the platform decides what a blow is, and the game hears this one,
 * which passes at each of the detector's three settings. The rest is the game's: a balloon takes a second,
 * off the gas and the brake. */
static void mic_frame(void) {
    static const u8 len[] = {6, 25, 29, 7, 16, 14, 27, 28, 15, 10, 6, 22, 82, 27, 27, 20, 11, 17, 12, 28, 12, 22, 90, 13,
                             15, 8, 30, 11, 31, 30, 20, 8, 21, 19, 66, 11, 26, 19, 20, 24, 8, 15, 20, 9, 10, 21, 21};
    static int was;
    if (!g_mic_on) was = 0;
    if (!g_mic_on || g_mic_blow == was) return;
    was = g_mic_blow;
    u8 *p = g_main + (mic_buf & 0x3FFFFF);
    memset(p, 0, mic_size);
    for (u32 k = 0, o = 0; was && k < sizeof len; k++)
        for (u32 i = 0; i < len[k] && o < mic_size; i++) p[o++] = (u8)(i < len[k] / 2u ? 119 : -119);
}

static void mic_word(u32 w) {
    u32 d = PXI_DATA(w);
    if (d & SPI_START) mic_n = 0;
    if (mic_n < 8) mic_pkt[mic_n++] = (u16)d;
    if (!(d & SPI_END)) return;
    u32 cmd = (mic_pkt[0] >> 8) & 0x7F;
    if (cmd == 0x41 && mic_n >= 5) {
        u32 buf = (u32)mic_pkt[1] << 16 | mic_pkt[2], size = (u32)mic_pkt[3] << 16 | mic_pkt[4];
        if (buf >= 0x02000000u && size <= 0x10000u && buf + size <= 0x02400000u) {
            /* silence: 0 in the signed types (bit 1 of the flags; the battle's is signed 8-bit, 12), the
             * midpoint in unsigned 8-bit (0); unsigned 12-bit left as it is */
            u32 type = mic_pkt[0] & 0xF;
            if (type == 0 || (type & 2))
                for (u32 i = 0; i < size; i++) g_main[(buf + i) & 0x3FFFFF] = type & 2 ? 0 : 0x80;
            MAIN32(0x027FFF90) = buf;
            mic_buf = buf, mic_size = size, g_mic_on = (type & 3) == 2; /* (signed 8-bit, the battle's) */
        }
    }
    if (cmd == 0x42) g_mic_on = 0;
    if (logged[TAG_MIC]++ < 16) {
        plat_log("ipc: mic command %02X:", cmd);
        for (int i = 0; i < mic_n; i++) plat_log(" %04X", mic_pkt[i]);
        plat_log("\n");
    }
    reply_tag(TAG_MIC, cmd << 8, 0);
}

/* --- power management: commands are acknowledged with their code and result 0 ----------------- */

static u16 pm_pkt[8];
static int pm_n;

static void pm_word(u32 w) {
    u32 d = PXI_DATA(w);
    if (d & SPI_START) pm_n = 0;
    if (pm_n < 8) pm_pkt[pm_n++] = (u16)d;
    if (!(d & SPI_END)) return;
    u32 cmd = (pm_pkt[0] >> 8) & 0x7F;
    if (logged[TAG_PM]++ < 16) plat_log("ipc: pm command %02X param %02X\n", cmd, pm_pkt[0] & 0xFF);
    reply_tag(TAG_PM, cmd << 8, 0);
}

/* --- card backup (save memory) through the ARM7: CARDiCommandArg in main RAM ------------------ */

enum { REQ_INIT = 0, REQ_ACK, REQ_IDENTIFY, REQ_READ_ID, REQ_READ_ROM, REQ_WRITE_ROM, REQ_READ_BACKUP,
       REQ_WRITE_BACKUP, REQ_PROGRAM_BACKUP, REQ_VERIFY_BACKUP, REQ_ERASE_PAGE, REQ_ERASE_SECTOR, REQ_ERASE_CHIP,
       REQ_READ_STATUS, REQ_WRITE_STATUS, REQ_ERASE_SUBSECTOR };
enum { CMD_RESULT = 0, CMD_TYPE = 4, CMD_ID = 8, CMD_SRC = 0xC, CMD_DST = 0x10, CMD_LEN = 0x14 };

static u32 card_cmd;      /* guest address of the command block */
static int card_await_ptr;
u8 g_save[256 << 10];     /* 2 Mbit flash, as the game declares it */
int g_save_dirty;

static void card_request(u32 req) {
    u32 src = rd32(card_cmd + CMD_SRC), dst = rd32(card_cmd + CMD_DST), len = rd32(card_cmd + CMD_LEN);
    u32 result = 0;
    switch (req) {
    case REQ_IDENTIFY: case REQ_READ_STATUS: case REQ_WRITE_STATUS:
        break;
    case REQ_READ_ID:
        wr32(card_cmd + CMD_ID, 0x00001FC2);
        break;
    case REQ_READ_BACKUP:
        for (u32 i = 0; i < len; i++) wr8(dst + i, g_save[(src + i) % sizeof g_save]);
        break;
    case REQ_WRITE_BACKUP: case REQ_PROGRAM_BACKUP:
        for (u32 i = 0; i < len; i++) g_save[(dst + i) % sizeof g_save] = (u8)rd8(src + i);
        g_save_dirty = 1;
        break;
    case REQ_VERIFY_BACKUP:
        for (u32 i = 0; i < len; i++)
            if (g_save[(dst + i) % sizeof g_save] != (u8)rd8(src + i)) result = 1; /* CARD_RESULT_FAILURE */
        break;
    case REQ_ERASE_PAGE: case REQ_ERASE_SECTOR: case REQ_ERASE_SUBSECTOR:
        for (u32 i = 0; i < len; i++) g_save[(dst + i) % sizeof g_save] = 0xFF;
        g_save_dirty = 1;
        break;
    case REQ_ERASE_CHIP:
        memset(g_save, 0xFF, sizeof g_save);
        g_save_dirty = 1;
        break;
    default:
        plat_log("card: backup request %u not handled\n", req);
        result = 1;
        break;
    }
    wr32(card_cmd + CMD_RESULT, result);
    reply_tag(TAG_FS, REQ_ACK, 1); /* the ARM9 side completes on the error bit */
}

static void card_word(u32 w) {
    u32 d = PXI_DATA(w);
    if (card_await_ptr) {
        card_await_ptr = 0;
        card_cmd = d;
        wr32(card_cmd + CMD_RESULT, 0);
        reply_tag(TAG_FS, REQ_ACK, 1);
        return;
    }
    if (d == REQ_INIT) {
        card_await_ptr = 1;
        return;
    }
    card_request(d);
}

/* --- touch panel: no bottom screen on the PSP, so the pen is never down. Commands are
 * acknowledged (end bit, command code, result 0); sampling results read the shared area, which
 * says "not touched". --------------------------------------------------------------------------- */

static u16 tp_pkt[8];
static int tp_auto; /* the ARM9 asked for auto sampling (command 1; 2 stops it) */
static int tp_n;

static void tp_word(u32 w) {
    u32 d = PXI_DATA(w);
    if (d & SPI_START) tp_n = 0;
    if (tp_n < 8) tp_pkt[tp_n++] = (u16)d;
    if (!(d & SPI_END)) return;
    u32 cmd = (tp_pkt[0] >> 8) & 0x7F;
    if (cmd == 1) tp_auto = 1;
    if (cmd == 2) tp_auto = 0;
    if (logged[TAG_TOUCH]++ < 8) plat_log("ipc: touch command %02X\n", cmd);
    reply_tag(TAG_TOUCH, SPI_END | (cmd << 8), 0);
}

/* --- sound driver: command lists are consumed silently. The ARM9 waits on the shared work's
 * "finished command tag", which counts processed lists. Real audio comes later (PSP side). ------ */

enum { SND_SHARED_WORK = 0x1D };
static u32 snd_shared;

static void snd_word(u32 w) {
    u32 list = PXI_DATA(w) | 0x02000000u;
    if ((PXI_DATA(w) >> 20) != 0x21 && (PXI_DATA(w) >> 20) != 0x22 && (PXI_DATA(w) >> 20) != 0x23) {
        if (logged[TAG_SOUND]++ < 8) plat_log("ipc: sound message %07X\n", PXI_DATA(w));
        return;
    }
    list = PXI_DATA(w);
#ifdef RT_TRACE
    if (getenv("SNDTRACE")) {
        plat_log("snd f%u list %07X:", g_frame, list);
        for (u32 q = list; q; q = rd32(q)) plat_log(" %02X(%X,%X,%X,%X)", rd32(q + 4), rd32(q + 8), rd32(q + 12), rd32(q + 16), rd32(q + 20));
        plat_log(" | trace");
        for (int k = 12; k > 0; k--) plat_log(" %08X", g_trace[(g_trace_i - k) & 255]);
        plat_log("\n");
    }
#endif
    snd_list_begin();
    for (int n = 0; list && n < 4096; n++) {
        u32 id = rd32(list + 4), a0 = rd32(list + 8);
        if (id == SND_SHARED_WORK) snd_shared = a0;
        snd_command(id, a0, rd32(list + 12), rd32(list + 16), rd32(list + 20));
        list = rd32(list);
    }
    snd_list_done(snd_shared); /* the finished-command counter, once the list has run */
}

/* --- per-component handlers --------------------------------------------------------------------- */

static void unhandled(u32 w) {
    if (logged[PXI_TAG(w)]++ < 8) {
        plat_log("ipc: to ARM7 tag %d (%s) data %07X: no handler\n", PXI_TAG(w),
                 tag_name[PXI_TAG(w)] ? tag_name[PXI_TAG(w)] : "?", PXI_DATA(w));
#ifdef __APPLE__
        if (getenv("MKDS_BT")) {
            extern int backtrace(void **, int);
            extern void backtrace_symbols_fd(void *const *, int, int);
            void *bt[48];
            backtrace_symbols_fd(bt, backtrace(bt, 48), 2);
        }
#endif
        u32 a = PXI_DATA(w);
        if ((a >> 22) == 0x02000000 >> 22 || (a & 0xFF000000) == 0x02000000) {
            plat_log("   at %08X:", a);
            for (int i = 0; i < 16; i++) plat_log(" %08X", rd32(a + 4 * i));
            plat_log("\n");
        }
    }
}

void ipc_send(u32 w) {
    int tag = PXI_TAG(w);
    switch (tag) {
    case TAG_NVRAM:
        nvram_word(w);
        break;
    case TAG_RTC:
        rtc_word(w);
        break;
    case TAG_PM:
        pm_word(w);
        break;
    case TAG_MIC:
        mic_word(w);
        break;
    case TAG_FS:
        card_word(w);
        break;
    case TAG_TOUCH:
        tp_word(w);
        break;
    case TAG_SOUND:
        snd_word(w);
        break;
    case TAG_WM:
        wm_command(PXI_DATA(w));
        break;
    case TAG_WVR:
        /* wireless driver load (0x10000) / unload (0x20000): report success, no radio */
        reply_tag(TAG_WVR, PXI_DATA(w) & 0xFFFF0000u, 0);
        break;
    default:
        unhandled(w);
        break;
    }
}

/* --- shared work area kept by the ARM7 --------------------------------------------------------- */

void arm7_init(void) {
    /* every PXI component of the ARM7 has registered its callback */
    MAIN32(0x027FFF8C) = 0xFFFFFFFF;
    firmware_init();
    memset(g_save, 0xFF, sizeof g_save);
    plat_save_load(g_save, sizeof g_save);
}

/* The pen (plat_pen, optional: the native UI drives a virtual stylus over a touch-only screen; none
 * means "pen up", as before). The sample goes where the SDK's TP code reads it (HW_TOUCHPANEL_BUF at
 * 0x027FFFAA: x 12 bits, y 12 bits, touch bit 24, validity bits 25-26 = 0), in raw units from the
 * firmware calibration (user settings +0x58: raw 0x200 at pixel 33, 16 a pixel, both axes). */
int plat_pen(int *x, int *y) __attribute__((weak));
static void pen_sample(void) {
    int x = 0, y = 0, down = plat_pen && plat_pen(&x, &y);
    u32 v = 0;
    if (down) {
        u32 rx = (u32)(0x200 + (x - 33) * 16) & 0xFFF, ry = (u32)(0x200 + (y - 33) * 16) & 0xFFF;
        v = rx | ry << 12 | 1u << 24;
    }
    static int was_down;
    if (!down && !was_down) return; /* idle: nothing written, nothing sent (as without the pen) */
    MAIN16(0x027FFFAA) = (u16)v;
    MAIN16(0x027FFFAC) = (u16)(v >> 16);
    static u32 idx;
    if (tp_auto) reply_tag(TAG_TOUCH, SPI_END | (0x10 << 8) | (idx++ & 3), 0); /* an auto sample is in: its index */
    was_down = down;
}

u32 g_keys; /* this frame's keys, as the game gets them */
void wm_vblank(void);
void arm7_vblank(void) {
    pen_sample();
    wm_vblank();
    snd_vblank();
    /* X/Y buttons and the hinge come from the ARM7 (EXTKEYIN) through the shared area */
    /* already in KEYINPUT positions (the SDK ORs it in): bit 10 X, 11 Y, 13 debug, 1 = released;
     * bit 15 set would mean the lid is closed */
    mic_frame();
    u32 keys = g_keys = plat_keys();
    u16 ext = 0x2C00;
    if (keys & (1 << 10)) ext &= ~0x0400;
    if (keys & (1 << 11)) ext &= ~0x0800;
    MAIN16(0x027FFFA8) = ext;
}
