/* DS card ROM reads by the ARM9 (command 0xB7 through ROMCTRL and the data port at 0x04100010).
 * The image itself stays in the player's file; plat_rom_read fetches what a command asks for. */
#include <stdlib.h>
#include <string.h>
#include "rt.h"

static u8 buf[0x4000] __attribute__((aligned(16)));
static u32 buf_len, buf_pos;
static int dma_ch = -1;
u32 g_ovl_gen;  /* bumped on every card transfer: overlay code may have changed */

void card_dma_armed(int ch) { dma_ch = ch; }

u32 card_ctrl_read(void) {
    u32 v = IO32(0x1A4);
    if (buf_pos < buf_len) v |= 0x00800000u | 0x80000000u;
    else v &= ~(0x00800000u | 0x80000000u);
    return v;
}

static void finish(void) {
    IO32(0x1A4) &= ~(0x00800000u | 0x80000000u);
    if (IO16(0x1A0) & 0x4000) irq_raise(IRQ_CARD);
}

void card_write_ctrl(u32 v) {
    if (!(v & 0x80000000u)) return;
    u8 cmd[8];
    memcpy(cmd, &g_io[0x1A8], 8);
    u32 bs = (v >> 24) & 7;
    u32 len = bs == 0 ? 0 : bs == 7 ? 4 : 0x100u << bs;
    buf_pos = 0;
    buf_len = len;
    switch (cmd[0]) {
    case 0xB7: {
        u32 addr = ((u32)cmd[1] << 24) | ((u32)cmd[2] << 16) | ((u32)cmd[3] << 8) | cmd[4];
        if (addr < 0x8000) addr = 0x8000 + (addr & 0x1FF);
        plat_rom_read(addr, buf, len);
        static int nlog;
        if (getenv("MKDS_CARDLOG") && nlog++ < 200) plat_log("card: read %08X len %X dma %d\n", addr, len, dma_ch);
        break;
    }
    case 0xB8: /* chip ID */
        for (u32 o = 0; o < len; o += 4) *(u32 *)(buf + o) = 0x00001FC2;
        break;
    default:
        plat_log("card: command %02X not handled\n", cmd[0]);
        memset(buf, 0xFF, len);
        break;
    }
    g_ovl_gen++;
    if (len == 0) {
        finish();
        return;
    }
    if (dma_ch >= 0) {
        u32 base = 0xB0 + 12 * dma_ch;
        u32 cnt = IO32(base + 8);
        if ((cnt & 0x80000000u) && ((cnt >> 27) & 7) == 5) {
            u32 dst = IO32(base + 4);
            for (; buf_pos < buf_len; buf_pos += 4, dst += 4) wr32(dst, *(u32 *)(buf + buf_pos));
            IO32(base + 4) = dst;
            if (!(cnt & (1u << 25))) IO32(base + 8) = cnt & ~0x80000000u;
            if (cnt & (1u << 30)) irq_raise(IRQ_DMA0 << dma_ch);
            finish();
        }
    }
    if (buf_pos < buf_len) IO32(0x1A4) |= 0x00800000u | 0x80000000u;
}

u32 card_read_data(void) {
    if (buf_pos >= buf_len) return 0;
    u32 v = *(u32 *)(buf + buf_pos);
    buf_pos += 4;
    if (buf_pos >= buf_len) finish();
    return v;
}

void card_write_data(u32 v) { (void)v; }
