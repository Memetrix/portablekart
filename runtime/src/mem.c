/* ARM9 memory map: RAM, TCM, shared WRAM, palettes, OAM and the VRAM banks behind a page table. */
#include <stdio.h>
#include <string.h>
#include "rt.h"

u8 *g_pages[1u << (32 - PAGE_SHIFT)];

/* Memory blocks are 16 KB aligned so a page pointer plus offset never crosses a block. */
#define ALIGNED __attribute__((aligned(16384)))
GuestWindow g_win ALIGNED; /* main RAM, DTCM (cpu.h) */
u8 g_itcm[32 << 10] ALIGNED;
u8 g_wram[32 << 10] ALIGNED;
u8 g_pal[16 << 10] ALIGNED;  /* 2 KB used: main and sub engine palettes */
u8 g_oam[16 << 10] ALIGNED;  /* 2 KB used: main and sub engine OAM */
u8 g_vram[VRAM_TOTAL] ALIGNED;

const u32 g_vram_bank_off[9] = {0, 0x20000, 0x40000, 0x60000, 0x80000, 0x90000, 0x94000, 0x98000, 0xA0000};
const u32 g_vram_bank_size[9] = {0x20000, 0x20000, 0x20000, 0x20000, 0x10000, 0x4000, 0x4000, 0x8000, 0x4000};

/* Pages of 16 KB from (addr) for (size) bytes, mirrored every (block) bytes, pointing into (mem). */
static void map(u32 addr, u32 size, u8 *mem, u32 block) {
    for (u32 o = 0; o < size; o += 1u << PAGE_SHIFT)
        g_pages[(addr + o) >> PAGE_SHIFT] = mem ? mem + (o % block) : 0;
}

void __attribute__((weak)) r3d_ge_vram_changed(void) {}

void mem_map_vram(void) {
    /* banks A-G entering or leaving the texture / texture palette role invalidate converted textures
     * (uploads go through the LCDC mapping in between) */
    static u8 prev[7];
    for (int b = 0; b < 7; b++) {
        u8 cnt = g_io[0x240 + b];
        int was = (prev[b] & 0x87) == 0x83, now = (cnt & 0x87) == 0x83;
        if (cnt != prev[b] && (was || now)) {
            r3d_ge_vram_changed();
            break;
        }
    }
    memcpy(prev, &g_io[0x240], 7);
    /* clear all VRAM windows of the ARM9 */
    map(0x06000000, 0x01000000, 0, 1);
    static const u32 lcdc[9] = {0x06800000, 0x06820000, 0x06840000, 0x06860000, 0x06880000, 0x06890000,
                                0x06894000, 0x06898000, 0x068A0000};
    for (int b = 0; b < 9; b++) {
        u8 cnt = g_io[0x240 + b + (b >= 7 ? 1 : 0)];
        if (!(cnt & 0x80)) continue;
        u32 mst = cnt & 7, ofs = (cnt >> 3) & 3;
        u8 *mem = g_vram + g_vram_bank_off[b];
        u32 size = g_vram_bank_size[b];
        u32 addr = 0;
        if (mst == 0) addr = lcdc[b];
        else if (b <= 3) {
            if (mst == 1) addr = 0x06000000 + 0x20000 * ofs;
            else if (mst == 2 && b <= 1) addr = 0x06400000 + 0x20000 * (ofs & 1);
            else if (mst == 4 && b == 2) addr = 0x06200000;
            else if (mst == 4 && b == 3) addr = 0x06600000;
        } else if (b == 4) {
            if (mst == 1) addr = 0x06000000;
            else if (mst == 2) addr = 0x06400000;
        } else if (b <= 6) {
            u32 o = 0x4000 * (ofs & 1) + 0x10000 * (ofs >> 1);
            if (mst == 1) addr = 0x06000000 + o;
            else if (mst == 2) addr = 0x06400000 + o;
        } else if (b == 7) {
            if (mst == 1) addr = 0x06200000;
        } else if (b == 8) {
            if (mst == 1) addr = 0x06208000;
            else if (mst == 2) addr = 0x06600000;
        }
        if (addr) map(addr, size, mem, size);
    }
    /* the game's own mirrors of the BG/OBJ windows are not used: leave the rest unmapped */
}

void mem_init(void) {
    memset(g_pages, 0, sizeof g_pages);
    map(0x00000000, 0x01000000, g_itcm, sizeof g_itcm);       /* ITCM, mirrored to 0x01FFFFFF */
    map(0x01000000, 0x01000000, g_itcm, sizeof g_itcm);
    map(0x02000000, 0x01000000, g_main, sizeof g_main);       /* main RAM, mirrored */
    map(0x027E0000, sizeof g_dtcm, g_dtcm, sizeof g_dtcm);     /* DTCM over the main RAM mirror */
    map(0x03000000, 0x01000000, g_wram, sizeof g_wram);
    map(0x05000000, 0x01000000, g_pal, sizeof g_pal);
    map(0x07000000, 0x01000000, g_oam, sizeof g_oam);
    mem_map_vram();
}
