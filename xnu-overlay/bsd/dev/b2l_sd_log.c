/* SPDX-License-Identifier: MIT
 * b2llog partition: validation, first-use initialization, slot rotation.
 * See b2l_sd_log.h for the layout. Nothing outside the partition handed in
 * is addressed, and nothing is written before the partition is recognized
 * as ours or as blank.
 */
#include "b2l_sd_log.h"
#ifdef B2L_UFS_HOST_TEST
#include <errno.h>
#include <string.h>
#else
#include <sys/errno.h>
#include <libkern/libkern.h>
#endif

static const uint8_t super_magic[8] = { 'B', '2', 'L', 'S', 'D', 'L', 'G', '1' };

static uint32_t
get32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
get64(const uint8_t *p)
{
	return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32;
}

static void
put32(uint8_t *p, uint32_t n)
{
	for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(n >> (8 * i));
}

static void
put64(uint8_t *p, uint64_t n)
{
	put32(p, (uint32_t)n);
	put32(p + 4, (uint32_t)(n >> 32));
}

static uint32_t
slot_count(uint64_t bytes)
{
	uint64_t n;
	if (bytes < B2L_SD_LOG_MIN_BYTES || bytes > B2L_SD_LOG_MAX_BYTES ||
	    bytes % B2L_SD_LOG_PAGE) return 0;
	n = (bytes - B2L_SD_LOG_SLOTS_OFFSET) / B2L_SD_LOG_SLOT_BYTES;
	return n > B2L_SD_LOG_MAX_SLOTS ? B2L_SD_LOG_MAX_SLOTS : (uint32_t)n;
}

int
b2l_sd_log_partition(const struct b2l_gpt *g, uint32_t bs, uint64_t capacity,
    struct b2l_sd_log_layout *out)
{
	const struct b2l_gpt_partition *log = NULL;
	unsigned found = 0;
	if (out) memset(out, 0, sizeof(*out));
	if (!g || !out || bs < 512 || bs > 4096 || (bs & (bs - 1)) ||
	    g->partition_count > B2L_GPT_MAX_ENTRIES) return EINVAL;
	for (unsigned i = 0; i < g->partition_count; i++) {
		if (b2l_gpt_label_equal(g->partitions[i].name, B2L_SD_LOG_NAME)) {
			log = &g->partitions[i];
			found++;
		}
	}
	if (!found) return ENOENT;
	if (found != 1) return EEXIST;
	if (!log->index || !log->block_count || log->first_lba > UINT64_MAX / bs ||
	    log->block_count > UINT64_MAX / bs) return EINVAL;
	uint64_t base = log->first_lba * bs, size = log->block_count * bs;
	if (base > capacity || size > capacity - base || !slot_count(size)) return EINVAL;
	/* The GPT reader checks each entry against the disk, not entries against
	 * each other; a log extent shared with any other partition is refused. */
	for (unsigned i = 0; i < g->partition_count; i++) {
		const struct b2l_gpt_partition *p = &g->partitions[i];
		if (p == log) continue;
		if (p->block_count > UINT64_MAX - p->first_lba) return EINVAL;
		if (p->first_lba < log->first_lba + log->block_count &&
		    log->first_lba < p->first_lba + p->block_count) return EINVAL;
	}
	out->base = base;
	out->size = size;
	out->index = log->index;
	out->slots = slot_count(size);
	return 0;
}

void
b2l_sd_log_make_super(uint8_t *p, uint64_t bytes, uint64_t boot)
{
	uint32_t slots = slot_count(bytes);
	memset(p, 0, B2L_SD_LOG_PAGE);
	memcpy(p, super_magic, 8);
	put32(p + 8, 1);
	put32(p + 12, B2L_SD_LOG_PAGE);
	put64(p + 16, bytes);
	put32(p + 24, slots);
	put32(p + 28, slots && boot ? (uint32_t)((boot - 1) % slots) : 0);
	put64(p + 32, B2L_SD_LOG_SLOTS_OFFSET);
	put64(p + 40, boot);
	put64(p + 56, B2L_SD_LOG_SLOT_BYTES);
	put32(p + 48, b2l_log_page_crc(p));
}

int
b2l_sd_log_parse_super(const uint8_t *p, uint64_t bytes, uint64_t *boot)
{
	uint32_t slots = slot_count(bytes);
	if (!p || !boot || !slots || memcmp(p, super_magic, 8) || get32(p + 8) != 1 ||
	    get32(p + 12) != B2L_SD_LOG_PAGE || get64(p + 16) != bytes ||
	    get32(p + 24) != slots || get64(p + 32) != B2L_SD_LOG_SLOTS_OFFSET ||
	    get32(p + 52) || get64(p + 56) != B2L_SD_LOG_SLOT_BYTES ||
	    get32(p + 48) != b2l_log_page_crc(p)) return EINVAL;
	uint64_t n = get64(p + 40);
	if (!n || n > B2L_SD_LOG_BOOT_LIMIT || get32(p + 28) != (n - 1) % slots) return EINVAL;
	for (unsigned i = 64; i < B2L_SD_LOG_PAGE; i++) if (p[i]) return EINVAL;
	*boot = n;
	return 0;
}

/* 0: count bytes at offset are all zero. ENOTEMPTY: they are not. */
static int
blank(const struct b2l_log_sink *io, uint64_t offset, uint64_t count,
    uint8_t *scratch, size_t scratch_bytes)
{
	while (count) {
		size_t n = count > scratch_bytes ? scratch_bytes : (size_t)count;
		int error = io->read(io->context, offset, scratch, n);
		if (error) return error;
		for (size_t i = 0; i < n; i++) if (scratch[i]) return ENOTEMPTY;
		offset += n;
		count -= n;
	}
	return 0;
}

int
b2l_sd_log_open(const struct b2l_log_sink *io, uint8_t *scratch, size_t scratch_bytes,
    struct b2l_sd_log_state *out)
{
	uint64_t boots[2] = { 0, 0 }, boot;
	int valid[2] = { 0, 0 }, error;
	unsigned previous = 1; /* a blank partition starts with copy A */
	if (out) memset(out, 0, sizeof(*out));
	if (!io || !io->read || !io->write || !io->sync || !out || !scratch ||
	    scratch_bytes < B2L_SD_LOG_PAGE || scratch_bytes % B2L_SD_LOG_PAGE) return EINVAL;
	const uint64_t bytes = io->region_bytes;
	const uint32_t slots = slot_count(bytes);
	if (!slots) return EINVAL;
	for (unsigned i = 0; i < 2; i++) {
		error = io->read(io->context, (uint64_t)i * B2L_SD_LOG_PAGE, scratch, B2L_SD_LOG_PAGE);
		if (error) return error;
		valid[i] = !b2l_sd_log_parse_super(scratch, bytes, &boots[i]);
	}
	if (valid[0] || valid[1]) {
		previous = valid[1] && (!valid[0] || boots[1] > boots[0]) ? 1 : 0;
		if (boots[previous] >= B2L_SD_LOG_BOOT_LIMIT) return ENOSPC;
		boot = boots[previous] + 1;
	} else {
		/* Not ours. Only an empty partition may become ours. */
		if ((error = blank(io, 0, B2L_SD_LOG_SLOTS_OFFSET, scratch, scratch_bytes))) return error;
		for (uint32_t s = 0; s < slots; s++) {
			error = blank(io, B2L_SD_LOG_SLOTS_OFFSET + s * B2L_SD_LOG_SLOT_BYTES,
			    2 * B2L_SD_LOG_PAGE, scratch, scratch_bytes);
			if (error) return error;
		}
		if ((error = blank(io, bytes - B2L_SD_LOG_PAGE, B2L_SD_LOG_PAGE, scratch, scratch_bytes)))
			return error;
		boot = 1;
		out->formatted = 1;
	}
	/* A boot whose superblock was lost (torn, or the older copy won) may
	 * already have logged under the number chosen here. Its slot says so;
	 * skip past it instead of reusing its number and epoch. */
	uint32_t slot = 0;
	uint64_t slot_offset = 0;
	unsigned settled = 0;
	for (unsigned tries = 0; tries <= slots && !settled; tries++) {
		uint64_t newest = 0, epoch;
		slot = (uint32_t)((boot - 1) % slots);
		slot_offset = B2L_SD_LOG_SLOTS_OFFSET + slot * B2L_SD_LOG_SLOT_BYTES;
		for (unsigned i = 0; i < 2; i++) {
			error = io->read(io->context, slot_offset + (uint64_t)i * B2L_SD_LOG_PAGE, scratch,
			    B2L_SD_LOG_PAGE);
			if (error) return error;
			if (!b2l_log_parse_header(scratch, &epoch) && epoch > newest) newest = epoch;
		}
		if (newest < 2 * boot) settled = 1;
		else if (newest / 2 >= B2L_SD_LOG_BOOT_LIMIT) return ENOSPC;
		else boot = newest / 2 + 1;
	}
	if (!settled) return EINVAL;
	/* The region writer raises this epoch by one in the slot's second header
	 * and stamps its records with that; whatever an older boot left in the
	 * slot has a smaller epoch. */
	b2l_log_make_header(scratch, 2 * boot);
	if ((error = io->write(io->context, slot_offset, scratch, B2L_SD_LOG_PAGE))) return error;
	if ((error = io->sync(io->context))) return error;
	b2l_sd_log_make_super(scratch, bytes, boot);
	error = io->write(io->context, (uint64_t)(previous ^ 1U) * B2L_SD_LOG_PAGE, scratch,
	    B2L_SD_LOG_PAGE);
	if (error) return error;
	if ((error = io->sync(io->context))) return error;
	out->boot = boot;
	out->slot = slot;
	out->slots = slots;
	out->slot_offset = slot_offset;
	return 0;
}
