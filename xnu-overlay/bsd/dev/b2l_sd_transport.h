/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef B2L_SD_TRANSPORT_H
#define B2L_SD_TRANSPORT_H
#ifdef KERNEL
#include <sys/types.h>
#else
#include <stdint.h>
#endif
/* 512 KiB a command, the IDMAC ceiling Linux uses on this controller (one
 * page of 128 descriptors, 4 KiB each). The disk layer advertises it for the
 * card only; UFS keeps 64 KiB. */
#define B2L_SD_MAX_TRANSFER_BYTES 524288U
/* A card needs more than 4 GiB to be block addressed beyond doubt, and the
 * command argument limits it to 2 TiB. */
#define B2L_SD_MIN_BLOCKS 8388609ULL
#define B2L_SD_MAX_BLOCKS 4294967296ULL
struct b2l_sd_geometry {
    uint64_t block_count;
    uint32_t block_size;
};
/* /chosen "b2l,sd-card", written by the loader only for a card that firmware
 * brought up and that carries a b2lroot partition. */
struct b2l_sd_handoff {
    uint64_t block_count;
    uint32_t block_size;
    uint32_t version;
};
#define B2L_SD_HANDOFF_VERSION 1U
/* /chosen "b2l,sd-firmware": the firmware board library's record of the slot
 * bring-up (uefi/S5E9820PlatformMshcLib/B2lSdReport.h, layout version 2),
 * logged as is. */
struct b2l_sd_firmware_report {
    uint32_t magic, version, stage, status, flags, pll_con0, mux, div, gpa1_dat, gpf1_con;
    uint8_t ldo15_before, ldo2_before, ldo15_after, ldo2_after;
    uint32_t power_cycles;
    uint8_t mode, tuning_pass, tuning_runs, ldo2_uhs;
    uint32_t card_clock_hz, clksel, uhs_reg;
};
_Static_assert(sizeof(struct b2l_sd_firmware_report) == 64, "firmware SD report layout");
#define B2L_SD_REPORT_VERSION 2U
#define B2L_SD_MODE_SDR104 4U
static inline const char *b2l_sd_mode_name(unsigned mode)
{
    static const char *const names[] = { "none", "default-speed", "high-speed", "SDR50", "SDR104" };
    return mode < sizeof(names) / sizeof(names[0]) ? names[mode] : "unknown";
}
static inline int b2l_sd_handoff_valid(const struct b2l_sd_handoff *h)
{
    return h && h->version == B2L_SD_HANDOFF_VERSION && h->block_size == 512U &&
        h->block_count >= B2L_SD_MIN_BLOCKS && h->block_count <= B2L_SD_MAX_BLOCKS;
}
/* 512-byte card blocks. ENOENT from init: no card was handed over. These are
 * kernel-internal; the BSD adapter enforces the validated root extent before
 * every write. A successful write is on the medium. */
int b2l_sd_transport_init(struct b2l_sd_geometry *out);
int b2l_sd_transport_read(uint64_t lba, uint32_t blocks, void *out);
int b2l_sd_transport_write(uint64_t lba, uint32_t blocks, const void *in);
int b2l_sd_transport_sync(void);
/* Times a transfer slept or polled again, since boot. */
uint64_t b2l_sd_transport_waits(void);
#endif
