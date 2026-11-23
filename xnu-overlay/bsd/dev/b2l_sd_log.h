/* SPDX-License-Identifier: MIT
 * The persistent console on the microSD card: a dedicated GPT partition named
 * "b2llog" (any letter case) that holds one 16 MiB log region per boot, used
 * round robin. Each region is exactly the framed region of b2l_log_core.h, so
 * the same writer and the same decoder work on it.
 *
 * All integers little-endian. Partition layout:
 *
 *   0        superblock copy A (4096 bytes)
 *   4096     superblock copy B
 *   8192     zero up to 1 MiB
 *   1 MiB    slot 0: a B2LLOG01 region of 16 MiB
 *   17 MiB   slot 1 ...   (slots = (bytes - 1 MiB) / 16 MiB, at most 64)
 *
 * Superblock (CRC as in the log pages: CRC32 of the page with 48..51 zero):
 *
 *   0   "B2LSDLG1"
 *   8   u32 version 1          12  u32 superblock bytes 4096
 *   16  u64 partition bytes    24  u32 slot count      28  u32 slot of this boot
 *   32  u64 offset of slot 0   40  u64 boot number (1 for the first)
 *   48  u32 CRC32              52  u32 zero
 *   56  u64 slot bytes         64..4095 zero
 *
 * Boot n writes the copy the previous boot did not, and logs to slot
 * (n - 1) % slots with region epoch 2n + 1 (the slot's first header is
 * rewritten with epoch 2n before, so records of an older boot in that slot
 * are stale by their epoch).
 */
#ifndef B2L_SD_LOG_H
#define B2L_SD_LOG_H
#include "b2l_ufs_core.h"
#if defined(B2L_UFS_HOST_TEST)
#include "b2l_log_core.h"
#else
#include <arm64/b2l_log_core.h>
#endif

#define B2L_SD_LOG_NAME "b2llog"
#define B2L_SD_LOG_PAGE B2L_LOG_PAGE_BYTES
#define B2L_SD_LOG_SLOTS_OFFSET (1024ULL * 1024)
#define B2L_SD_LOG_SLOT_BYTES ((uint64_t)B2L_LOG_REGION_BYTES)
#define B2L_SD_LOG_MAX_SLOTS 64U
#define B2L_SD_LOG_MIN_BYTES (B2L_SD_LOG_SLOTS_OFFSET + B2L_SD_LOG_SLOT_BYTES)
#define B2L_SD_LOG_MAX_BYTES (4096ULL * 1024 * 1024)
/* 2n + 1 must stay a valid region epoch. */
#define B2L_SD_LOG_BOOT_LIMIT (UINT64_MAX / 4)

struct b2l_sd_log_layout {
	uint64_t base, size; /* bytes on the card */
	unsigned index;      /* one-based GPT entry */
	uint32_t slots;
};

struct b2l_sd_log_state {
	uint64_t boot;        /* number of this boot */
	uint64_t slot_offset; /* of this boot's region, from the partition start */
	uint32_t slot, slots;
	int formatted;        /* the partition was blank and is now initialized */
};

/* The one partition named b2llog. ENOENT: none; EEXIST: more than one;
 * EINVAL: its extent is not usable (size, alignment, outside the card, or
 * overlapping another partition). */
int b2l_sd_log_partition(const struct b2l_gpt *, uint32_t block_size,
    uint64_t capacity, struct b2l_sd_log_layout *);

void b2l_sd_log_make_super(uint8_t page[B2L_SD_LOG_PAGE], uint64_t partition_bytes,
    uint64_t boot);
/* 0 and *boot for a superblock of exactly this partition. */
int b2l_sd_log_parse_super(const uint8_t page[B2L_SD_LOG_PAGE],
    uint64_t partition_bytes, uint64_t *boot);

/* Take the next boot's slot. io addresses the whole partition
 * (io->region_bytes is its size). A partition without a valid superblock is
 * initialized only if it is blank: the first 1 MiB, the first two pages of
 * every slot and the last page all read as zero. Anything else there is
 * left alone (ENOTEMPTY). Writes, in order: this boot's slot header, sync,
 * the superblock, sync. scratch: at least 4096 bytes, a multiple of 4096. */
int b2l_sd_log_open(const struct b2l_log_sink *io, uint8_t *scratch,
    size_t scratch_bytes, struct b2l_sd_log_state *out);
#endif
