/* SPDX-License-Identifier: MIT
 * The card's b2llog partition: GPT selection, blank-only initialization,
 * refusal of foreign data, slot rotation, and the unchanged region writer on
 * a slot. Synthetic fixtures only. argv[1]: where to leave the final partition
 * image for the Python reader test.
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "b2l_sd_log.h"

#define SLOTS 3U
/* Not a whole number of slots: the remainder must stay untouched. */
#define PART_BYTES (B2L_SD_LOG_SLOTS_OFFSET + SLOTS * B2L_SD_LOG_SLOT_BYTES + 5 * 4096)
/* The partition sits inside a larger "card" so stray writes are caught. */
#define GUARD (64 * 4096ULL)

struct disk {
	uint8_t *card;          /* GUARD + PART_BYTES + GUARD */
	uint64_t window_base, window_size; /* relative to the partition */
	unsigned reads, writes, syncs, fail_read, fail_write, fail_sync;
	uint64_t write_offsets[8];
	char order[16];         /* 'w' and 's' in the order they happened */
	unsigned events;
};

static int
rd(void *ctx, uint64_t offset, void *out, size_t n)
{
	struct disk *d = ctx;
	assert(n && offset <= d->window_size && n <= d->window_size - offset);
	d->reads++;
	if (d->fail_read && d->reads == d->fail_read) return EIO;
	memcpy(out, d->card + GUARD + d->window_base + offset, n);
	return 0;
}

static int
wr(void *ctx, uint64_t offset, const void *in, size_t n)
{
	struct disk *d = ctx;
	assert(n == 4096 && offset % 4096 == 0 && offset <= d->window_size - n);
	if (d->writes < 8) d->write_offsets[d->writes] = d->window_base + offset;
	d->writes++;
	if (d->events < sizeof(d->order) - 1) d->order[d->events++] = 'w';
	if (d->fail_write && d->writes == d->fail_write) return EIO;
	memcpy(d->card + GUARD + d->window_base + offset, in, n);
	return 0;
}

static int
sy(void *ctx)
{
	struct disk *d = ctx;
	d->syncs++;
	if (d->events < sizeof(d->order) - 1) d->order[d->events++] = 's';
	return d->fail_sync && d->syncs == d->fail_sync ? EIO : 0;
}

static uint8_t *part(struct disk *d) { return d->card + GUARD; }

static void
reset(struct disk *d)
{
	d->window_base = 0;
	d->window_size = PART_BYTES;
	d->reads = d->writes = d->syncs = d->fail_read = d->fail_write = d->fail_sync = d->events = 0;
	memset(d->order, 0, sizeof(d->order));
}

static void
guards_intact(const struct disk *d)
{
	for (uint64_t i = 0; i < GUARD; i++) {
		assert(d->card[i] == 0xa5 && d->card[GUARD + PART_BYTES + i] == 0xa5);
	}
}

static uint8_t scratch[65536];

static int
open_log(struct disk *d, struct b2l_sd_log_state *state)
{
	reset(d);
	const struct b2l_log_sink io = { rd, wr, sy, d, PART_BYTES };
	return b2l_sd_log_open(&io, scratch, sizeof(scratch), state);
}

/* One boot as the kernel does it: take the slot, narrow the window to it,
 * start the unchanged region writer, log, drain. */
static struct b2l_log_ring ring;
static struct b2l_log_writer writer;

static void
boot(struct disk *d, struct b2l_sd_log_state *state, const char *text, unsigned repeat)
{
	assert(!open_log(d, state));
	d->window_base = state->slot_offset;
	d->window_size = B2L_SD_LOG_SLOT_BYTES;
	const struct b2l_log_sink slot = { rd, wr, sy, d, B2L_SD_LOG_SLOT_BYTES };
	memset(&ring, 0, sizeof(ring));
	assert(!b2l_log_writer_open(&writer, &slot));
	assert(writer.epoch == 2 * state->boot + 1);
	for (unsigned i = 0; i < repeat; i++) {
		b2l_log_ring_append_bytes(&ring, text, strlen(text));
		/* The reduced ring holds little; drain as the worker would. */
		assert(!b2l_log_writer_drain(&writer, &ring, 128));
	}
}

static void
partition_selection(void)
{
	struct b2l_gpt g = { .partition_count = 3 };
	const uint64_t capacity = 8ULL << 30, mib = 2048;
	g.partitions[0] = (struct b2l_gpt_partition){ .index = 1, .first_lba = 2048, .block_count = 64 * mib };
	strcpy(g.partitions[0].name, "BOOT");
	g.partitions[1] = (struct b2l_gpt_partition){ .index = 2, .first_lba = 66 * mib, .block_count = 4096 * mib };
	strcpy(g.partitions[1].name, "b2lroot");
	g.partitions[2] = (struct b2l_gpt_partition){ .index = 3, .first_lba = 5000 * mib, .block_count = 256 * mib };
	strcpy(g.partitions[2].name, "B2LLog");
	struct b2l_sd_log_layout out;
	assert(!b2l_sd_log_partition(&g, 512, capacity, &out));
	assert(out.index == 3 && out.base == 5000ULL << 20 && out.size == 256ULL << 20 && out.slots == 15);
	struct b2l_gpt q = g;
	q.partition_count = 2;
	assert(b2l_sd_log_partition(&q, 512, capacity, &out) == ENOENT && !out.size);
	q = g; strcpy(q.partitions[2].name, "b2llog2");
	assert(b2l_sd_log_partition(&q, 512, capacity, &out) == ENOENT);
	q = g; strcpy(q.partitions[0].name, "b2llog");
	assert(b2l_sd_log_partition(&q, 512, capacity, &out) == EEXIST && !out.size);
	for (unsigned mode = 0; mode < 9; mode++) {
		q = g;
		switch (mode) {
		case 0: q.partitions[2].block_count = 17 * mib - 8; break;       /* under one slot */
		case 1: q.partitions[2].block_count = 256 * mib + 1; break;      /* not whole pages */
		case 2: q.partitions[2].block_count = 4097 * mib; break;         /* absurd */
		case 3: q.partitions[2].first_lba = 8192 * mib - 100; break;     /* past the card */
		case 4: q.partitions[2].first_lba = 4000 * mib; break;           /* inside b2lroot */
		case 5: q.partitions[1].block_count = 5000 * mib; break;         /* b2lroot runs into it */
		case 6: q.partitions[2].index = 0; break;
		case 7: q.partitions[2].first_lba = UINT64_MAX; break;
		case 8: q.partitions[2].block_count = 0; break;
		}
		memset(&out, 0xa5, sizeof(out));
		assert(b2l_sd_log_partition(&q, 512, capacity, &out) == EINVAL && !out.size);
	}
	/* Exactly one slot is the smallest, 64 slots the most that is used. */
	q = g; q.partitions[2].block_count = 17 * mib;
	assert(!b2l_sd_log_partition(&q, 512, capacity, &out) && out.slots == 1);
	q = g; q.partitions[2].block_count = 2000 * mib;
	assert(!b2l_sd_log_partition(&q, 512, capacity, &out) && out.slots == 64);
	assert(b2l_sd_log_partition(NULL, 512, capacity, &out) == EINVAL);
	assert(b2l_sd_log_partition(&g, 768, capacity, &out) == EINVAL);
	assert(b2l_sd_log_partition(&g, 512, capacity, NULL) == EINVAL);
}

int
main(int argc, char **argv)
{
	struct disk d = { 0 };
	struct b2l_sd_log_state state;
	uint64_t n;
	assert(argc == 2);
	partition_selection();
	d.card = malloc(GUARD + PART_BYTES + GUARD);
	assert(d.card);
	memset(d.card, 0xa5, GUARD + PART_BYTES + GUARD);
	uint8_t *p = part(&d);

	/* Foreign data anywhere the blank check looks: refused, nothing written. */
	static const uint64_t probes[] = { 0, 1024, 4096 + 7, 65536, B2L_SD_LOG_SLOTS_OFFSET - 1,
		B2L_SD_LOG_SLOTS_OFFSET, B2L_SD_LOG_SLOTS_OFFSET + 8191,
		B2L_SD_LOG_SLOTS_OFFSET + 2 * B2L_SD_LOG_SLOT_BYTES + 4096, PART_BYTES - 1 };
	for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
		memset(p, 0, PART_BYTES);
		p[probes[i]] = 0x5a;
		assert(open_log(&d, &state) == ENOTEMPTY && !d.writes && !d.syncs && !state.slots);
	}
	/* A file system signature, an erased-flash pattern. */
	memset(p, 0, PART_BYTES); p[1080] = 0x53; p[1081] = 0xef;
	assert(open_log(&d, &state) == ENOTEMPTY && !d.writes);
	memset(p, 0xff, PART_BYTES);
	assert(open_log(&d, &state) == ENOTEMPTY && !d.writes);
	/* Our magic alone is not enough: wrong size (a resized partition), bad CRC. */
	memset(p, 0, PART_BYTES);
	b2l_sd_log_make_super(p, PART_BYTES + 4096, 1);
	assert(b2l_sd_log_parse_super(p, PART_BYTES + 4096, &n) == 0 && n == 1);
	assert(b2l_sd_log_parse_super(p, PART_BYTES, &n) == EINVAL);
	assert(open_log(&d, &state) == ENOTEMPTY && !d.writes);
	b2l_sd_log_make_super(p, PART_BYTES, 1); p[41] ^= 1;
	assert(open_log(&d, &state) == ENOTEMPTY && !d.writes);
	b2l_sd_log_make_super(p, PART_BYTES, 1); p[100] = 1;
	assert(b2l_sd_log_parse_super(p, PART_BYTES, &n) == EINVAL);
	b2l_sd_log_make_super(p, PART_BYTES, 0);
	assert(b2l_sd_log_parse_super(p, PART_BYTES, &n) == EINVAL);
	/* Read errors and bad arguments write nothing either. */
	memset(p, 0, PART_BYTES);
	for (unsigned fail = 1; fail <= 4; fail++) {
		reset(&d); d.fail_read = fail;
		const struct b2l_log_sink io = { rd, wr, sy, &d, PART_BYTES };
		assert(b2l_sd_log_open(&io, scratch, sizeof(scratch), &state) == EIO && !d.writes);
	}
	{
		reset(&d);
		struct b2l_log_sink io = { rd, wr, sy, &d, PART_BYTES };
		assert(b2l_sd_log_open(&io, scratch, 4095, &state) == EINVAL);
		assert(b2l_sd_log_open(&io, NULL, 4096, &state) == EINVAL);
		io.region_bytes = B2L_SD_LOG_MIN_BYTES - 4096;
		assert(b2l_sd_log_open(&io, scratch, sizeof(scratch), &state) == EINVAL);
		io.region_bytes = PART_BYTES; io.write = NULL;
		assert(b2l_sd_log_open(&io, scratch, sizeof(scratch), &state) == EINVAL && !d.writes && !d.reads);
	}

	/* A write or sync failure during the first use leaves no superblock, so
	 * the next boot starts over as boot 1 (its slot header alone is ours:
	 * the blank check must not trip over it). */
	for (unsigned fail = 1; fail <= 2; fail++) {
		memset(p, 0, PART_BYTES);
		reset(&d); d.fail_sync = fail;
		const struct b2l_log_sink io = { rd, wr, sy, &d, PART_BYTES };
		assert(b2l_sd_log_open(&io, scratch, sizeof(scratch), &state) == EIO && !state.boot);
	}
	memset(p, 0, PART_BYTES);
	reset(&d); d.fail_write = 2;
	{
		const struct b2l_log_sink io = { rd, wr, sy, &d, PART_BYTES };
		assert(b2l_sd_log_open(&io, scratch, sizeof(scratch), &state) == EIO);
	}
	assert(b2l_sd_log_parse_super(p, PART_BYTES, &n) == EINVAL);

	/* First use of a blank partition. The slot header of the failed attempt
	 * above is the only thing in it, and it is a region header, not zero. */
	assert(open_log(&d, &state) == ENOTEMPTY && !d.writes);
	memset(p, 0, PART_BYTES);
	assert(!open_log(&d, &state));
	assert(state.formatted && state.boot == 1 && state.slot == 0 && state.slots == SLOTS &&
	    state.slot_offset == B2L_SD_LOG_SLOTS_OFFSET);
	assert(d.writes == 2 && d.syncs == 2 && !strcmp(d.order, "wsws"));
	assert(d.write_offsets[0] == B2L_SD_LOG_SLOTS_OFFSET && d.write_offsets[1] == 0);
	assert(!b2l_sd_log_parse_super(p, PART_BYTES, &n) && n == 1);
	assert(b2l_sd_log_parse_super(p + 4096, PART_BYTES, &n) == EINVAL);
	assert(!b2l_log_parse_header(p + B2L_SD_LOG_SLOTS_OFFSET, &n) && n == 2);
	guards_intact(&d);

	/* That boot never logged (died before the writer started); the next one
	 * takes slot 1 and the superblock copy B. */
	memset(p, 0, PART_BYTES);
	char line[128];
	/* Boot 1: long enough to leave stale records behind in slot 0 later. */
	boot(&d, &state, "boot 1 says hello from the card log, line after line.\n", 400);
	assert(state.formatted && state.boot == 1 && state.slot == 0);
	uint64_t boot1_records = writer.record_index;
	assert(boot1_records == 400);
	for (unsigned b = 2; b <= SLOTS; b++) {
		snprintf(line, sizeof(line), "boot %u line\n", b);
		boot(&d, &state, line, b);
		assert(!state.formatted && state.boot == b && state.slot == b - 1);
		assert(!b2l_sd_log_parse_super(p + ((b & 1) ? 0 : 4096), PART_BYTES, &n) && n == b);
	}
	/* The newest superblock is torn: the older copy names boot SLOTS - 1,
	 * but slot SLOTS - 1 already carries the lost boot's epoch. Its number
	 * and its log are not reused; this boot is SLOTS + 1, back in slot 0,
	 * with a short log: boot 1's records beyond it are still there and are
	 * stale by their epoch. */
	uint8_t *newest = p + ((SLOTS & 1) ? 0 : 4096);
	newest[200] ^= 0xff;
	boot(&d, &state, "boot 4 reuses slot 0\n", 2);
	assert(state.boot == SLOTS + 1 && state.slot == 0 && !state.formatted && writer.record_index == 2);
	assert(!b2l_sd_log_parse_super(newest, PART_BYTES, &n) && n == SLOTS + 1);
	{
		const uint8_t *stale = p + B2L_SD_LOG_SLOTS_OFFSET + B2L_LOG_DATA_OFFSET + 5 * 4096;
		assert(!memcmp(stale, "B2LLOGPG", 8) && stale[16] == 3 /* epoch 2*1+1 */);
	}
	/* Boot SLOTS + 2 in slot 1 logs more than the slot holds: the region
	 * itself wraps and keeps the newest records. */
	static char chunk[201];
	memset(chunk, 'w', 200);
	chunk[199] = '\n';
	boot(&d, &state, chunk, B2L_LOG_RECORD_COUNT + 10);
	assert(state.boot == SLOTS + 2 && state.slot == 1 && writer.record_index == B2L_LOG_RECORD_COUNT + 10);
	/* Slot headers from boots no superblock explains: the number chosen is
	 * past every one of them that is in the way, never one already used. */
	{
		uint8_t *copy = malloc(PART_BYTES);
		assert(copy);
		memcpy(copy, p, PART_BYTES);
		for (unsigned s2 = 0; s2 < SLOTS; s2++)
			b2l_log_make_header(p + B2L_SD_LOG_SLOTS_OFFSET + s2 * B2L_SD_LOG_SLOT_BYTES + 4096,
			    2 * (1000 + s2 * 7) + 1);
		assert(!open_log(&d, &state) && state.boot == 1015 && state.slot == 1014 % SLOTS);
		memcpy(p, copy, PART_BYTES);
		free(copy);
	}
	/* Both superblocks lost: what is there is not blank, so it is left alone. */
	uint8_t saved[8192];
	memcpy(saved, p, sizeof(saved));
	p[60] ^= 1; p[4096 + 60] ^= 1;
	assert(open_log(&d, &state) == ENOTEMPTY && !d.writes);
	memcpy(p, saved, sizeof(saved));
	/* Boot numbers end before the region epoch would overflow. */
	b2l_sd_log_make_super(p + 4096, PART_BYTES, B2L_SD_LOG_BOOT_LIMIT);
	if (b2l_sd_log_parse_super(p + 4096, PART_BYTES, &n) == 0) {
		assert(open_log(&d, &state) == ENOSPC && !d.writes);
	}
	memcpy(p, saved, sizeof(saved));
	/* Nothing ever went past the last slot or outside the partition. */
	for (uint64_t i = B2L_SD_LOG_SLOTS_OFFSET + SLOTS * B2L_SD_LOG_SLOT_BYTES; i < PART_BYTES; i++) assert(!p[i]);
	for (uint64_t i = 8192; i < B2L_SD_LOG_SLOTS_OFFSET; i++) assert(!p[i]);
	guards_intact(&d);
	FILE *f = fopen(argv[1], "wb");
	assert(f && fwrite(p, 1, PART_BYTES, f) == PART_BYTES && !fclose(f));
	free(d.card);
	puts("b2llog partition selection, blank-only initialization, rotation, wrap: PASS");
	return 0;
}
