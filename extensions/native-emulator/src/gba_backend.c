// SPDX-License-Identifier: MIT
#include "pxa_native_gba.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* SkyEmu's CLI diagnostics and filesystem frontend are outside this port. */
#define PXA_SKY_GBA 1
#define SE_AUDIO_SAMPLE_RATE PXA_NATIVE_GBA_AUDIO_RATE
#define printf(...) ((void)0)

static unsigned days_in_year(unsigned year) {
    return 365u + (year % 4u == 0 && (year % 100u != 0 || year % 400u == 0));
}

static void pxa_gba_utc(uint32_t seconds, struct tm *out) {
    static const uint8_t month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    unsigned days = (unsigned)((seconds / 86400u) % 47482u);
    unsigned time = (unsigned)(seconds % 86400u);
    *out = (struct tm){.tm_sec = time % 60u, .tm_min = time / 60u % 60u,
        .tm_hour = time / 3600u, .tm_wday = (days + 4u) % 7u};
    unsigned year = 1970, month = 0;
    while (days >= days_in_year(year)) days -= days_in_year(year++);
    for (;;) {
        unsigned length = month_days[month] + (month == 1 && days_in_year(year) == 366);
        if (days < length) break;
        days -= length;
        ++month;
    }
    out->tm_year = (int)year - 1900;
    out->tm_mon = (int)month;
    out->tm_mday = (int)days + 1;
}

#include "gba.h"
#include "gba_dispatch.inc"

typedef struct {
    gba_t gba;
    sb_emu_state_t emu;
} gba_session_t;

static int backup_marker(const uint8_t *p, unsigned available) {
    if (available >= 7 && p[0] == 'E' && !memcmp(p, "EEPROM_", 7)) return GBA_BACKUP_EEPROM;
    if (available >= 5 && p[0] == 'S' && !memcmp(p, "SRAM_", 5)) return GBA_BACKUP_SRAM;
    if (available >= 8 && p[0] == 'F' && !memcmp(p, "FLASH1M_", 8)) return GBA_BACKUP_FLASH_128K;
    if (p[0] == 'F' && ((available >= 6 && !memcmp(p, "FLASH_", 6)) ||
        (available >= 9 && !memcmp(p, "FLASH512_", 9)))) return GBA_BACKUP_FLASH_64K;
    return GBA_BACKUP_NONE;
}

static int detect_backup(const pxa_gba_cartridge_t *cartridge) {
    uint8_t boundary[16];
    int detected = GBA_BACKUP_NONE;
    for (uint32_t offset = 0; offset < cartridge->rom_bytes; offset += PXA_NATIVE_GBA_PAGE_SIZE) {
        const uint8_t *page = cartridge->page(cartridge->context, offset);
        if (!page) return -1;
        unsigned count = cartridge->rom_bytes - offset;
        if (count > PXA_NATIVE_GBA_PAGE_SIZE) count = PXA_NATIVE_GBA_PAGE_SIZE;
        if (offset) {
            unsigned prefix = count < 8 ? count : 8;
            memcpy(boundary + 8, page, prefix);
            for (unsigned i = 0; i < 8; ++i) {
                int kind = backup_marker(boundary + i, 8 + prefix - i);
                if (kind != GBA_BACKUP_NONE) detected = kind;
            }
        }
        for (unsigned i = 0; i < count; ++i) {
            int kind = backup_marker(page + i, count - i);
            if (kind != GBA_BACKUP_NONE) detected = kind;
        }
        if (count == PXA_NATIVE_GBA_PAGE_SIZE) memcpy(boundary, page + count - 8, 8);
    }
    return detected;
}

static int32_t gba_open(void *opaque, const pxa_gba_cartridge_t *cartridge) {
    if (!cartridge || !cartridge->page || cartridge->rom_bytes < 192 ||
        cartridge->rom_bytes > PXA_NATIVE_GBA_ROM_MAX) return -1;
    const int backup = detect_backup(cartridge);
    if (backup < 0) return -1;

    gba_session_t *session = opaque;
    gba_t *gba = &session->gba;
    gba->cart.rom_size = cartridge->rom_bytes;
    gba->cart.backup_type = (uint8_t)backup;
    gba->mem.page = cartridge->page;
    gba->mem.page_context = cartridge->context;
    gba->mem.rom_page_base = UINT32_MAX;
    gba->mem.bios = (uint8_t *)gba_bios_bin;
    memset(gba->mem.cart_backup, 0xff, sizeof(gba->mem.cart_backup));
    gba->mem.flash_chip_id[0] = backup == GBA_BACKUP_FLASH_64K ? 0xbf : 0x62;
    gba->mem.flash_chip_id[1] = backup == GBA_BACKUP_FLASH_64K ? 0xd4 : 0x13;
    gba->rtc.initial_rtc_time = (time_t)cartridge->unix_seconds;

    gba_ptrs_init(gba, NULL, NULL);
    gba->cpu.trigger_breakpoint = gba_cpu_trigger_breakpoint;
    fill_arm_dispatch(gba->cpu.arm_dispatch);
    fill_thumb_dispatch(gba->cpu.thumb_dispatch);
    gba->cpu.prefetch_pc = -1;
    gba->cpu.phased_op_id = ARM_PHASED_FILL_PIPE;
    gba->cpu.registers[13] = 0x03007f00;
    gba->cpu.registers[PC] = 0x08000000;
    gba->cpu.registers[CPSR] = 0x000000df;
    gba->cpu.registers[R13_irq] = 0x03007fa0;
    gba->cpu.registers[R13_svc] = 0x03007fe0;
    gba_recompute_waitstate_table(gba, 0);
    gba_recompute_mmio_mask_table(gba);
    /* Post-boot registers from SkyEmu's bundled BIOS startup path. */
    static const uint32_t mmio[][2] = {{0x04000000, 0x80}, {0x04000004, 0x7e0000},
        {0x04000020, 0x100}, {0x04000024, 0x1000000}, {0x04000030, 0x100},
        {0x04000034, 0x1000000}, {0x04000080, 0xe0000}, {0x04000084, 0xf},
        {0x04000088, 0x200}, {0x04000100, 0xff8a}, {0x04000130, 0x3ff},
        {0x04000134, 0x8000}, {0x04000300, 0x1}};
    for (unsigned i = 0; i < sizeof(mmio) / sizeof(mmio[0]); ++i)
        arm7_write32(gba, mmio[i][0], mmio[i][1]);
    gba_store32(gba, GBA_IE, 1);
    gba_store16(gba, GBA_DISPCNT, 0x9140);
    return 0;
}

static int32_t gba_step(void *opaque, pxa_native_gba_frame_t *frame) {
    static const uint8_t keys[] = {SE_KEY_A, SE_KEY_B, SE_KEY_SELECT, SE_KEY_START,
        SE_KEY_RIGHT, SE_KEY_LEFT, SE_KEY_UP, SE_KEY_DOWN, SE_KEY_R, SE_KEY_L};
    gba_session_t *session = opaque;
    sb_emu_state_t *emu = &session->emu;
    gba_t *gba = &session->gba;
    for (unsigned i = 0; i < sizeof(keys); ++i) emu->joy.inputs[keys[i]] = (frame->buttons >> i) & 1u;
    emu->render_frame = (frame->outputs & PXA_NATIVE_GBA_VIDEO) != 0;
    gba->framebuffer = emu->render_frame ? frame->pixels : NULL;
    emu->pcm = (frame->outputs & PXA_NATIVE_GBA_AUDIO) ? frame->audio : NULL;
    emu->pcm_frames = 0;
    gba_tick(emu, gba, NULL);
    frame->audio_frames = emu->pcm_frames;
    emu->pcm = NULL;
    gba->framebuffer = NULL;
    return gba->mem.rom_error || gba->frame_in_progress ? -1 : 0;
}

static uint8_t *gba_battery(void *opaque) {
    return ((gba_session_t *)opaque)->gba.mem.cart_backup;
}

#ifdef PXA_GBA_MODULE
__attribute__((section(".text.pxa_entry"), used))
#endif
void pxa_gba_query_backend(pxa_gba_backend_t *out) {
    out->abi = PXA_NATIVE_GBA_ABI;
    out->state_bytes = sizeof(gba_session_t);
    out->open = gba_open;
    out->step = gba_step;
    out->battery = gba_battery;
}
