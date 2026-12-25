/* SPDX-License-Identifier: MIT
 * Every transfer of the card during the start of the system, kept in memory
 * and written to the log afterwards, so that recording it costs the card
 * nothing while it matters. scripts/sd-trace.py reads it: what is read twice,
 * how long reads of each size take, what other read sizes would have done.
 *
 * Text form, one line of many entries:
 *   B2L SD TRACE <first entry>:<entry> <entry> ...
 *   entry = kind letter, block (hex) , blocks (hex) , ms since the entry
 *   before (hex) , time in units of 10 us (hex), e.g. "p3f0a40,40,1,5c"
 * Included by b2l_ufs_disk.c and tests/test_sd_trace.py. */
#ifndef B2L_SD_TRACE_H
#define B2L_SD_TRACE_H

struct b2l_sd_trace_entry {
	uint32_t block, ms, us;
	uint16_t blocks;
	/* p: page-in, r: file read, m: metadata read, a: read-ahead, w: write */
	char kind;
};
struct b2l_sd_trace {
	struct b2l_sd_trace_entry *entry;
	unsigned count, capacity;
	/* Transfers that no longer fitted. */
	unsigned lost;
	int open;
};

/* The longest entry: letter, 8+1+4+1+8+1+8 digits and commas, blank. */
#define B2L_SD_TRACE_ENTRY_CHARS 32U

static inline char
b2l_sd_trace_kind(int flags)
{
	if (!(flags & B_READ)) return 'w';
	if (flags & B_PAGEIO) return 'p';
	if (!(flags & B_CLUSTER)) return 'm';
	return flags & B_ASYNC ? 'a' : 'r';
}

/* The caller holds the disk's lock. */
static inline void
b2l_sd_trace_add(struct b2l_sd_trace *t, char kind, uint64_t block, uint32_t blocks, uint64_t ms, uint64_t us)
{
	if (!t->open) return;
	if (t->count == t->capacity || block > UINT32_MAX || blocks > UINT16_MAX) {
		t->lost++;
		return;
	}
	t->entry[t->count++] = (struct b2l_sd_trace_entry){ .block = (uint32_t)block, .blocks = (uint16_t)blocks,
		.ms = (uint32_t)ms, .us = us > UINT32_MAX ? UINT32_MAX : (uint32_t)us, .kind = kind };
}

/* The next line, from entry *at on, which it advances. Returns its length, 0
 * at the end. The trace must be closed. */
static inline size_t
b2l_sd_trace_line(const struct b2l_sd_trace *t, unsigned *at, char *out, size_t cap)
{
	size_t n;
	if (*at >= t->count || cap < 32 + B2L_SD_TRACE_ENTRY_CHARS) return 0;
	n = (size_t)snprintf(out, cap, "B2L SD TRACE %u:", *at);
	while (*at < t->count && n + B2L_SD_TRACE_ENTRY_CHARS + 2 <= cap) {
		const struct b2l_sd_trace_entry *e = &t->entry[*at];
		uint32_t before = *at ? t->entry[*at - 1].ms : 0;
		n += (size_t)snprintf(out + n, cap - n, "%c%x,%x,%x,%x ", e->kind, e->block, e->blocks,
		    e->ms > before ? e->ms - before : 0, e->us / 10);
		++*at;
	}
	out[n - 1] = '\n';
	return n;
}
#endif
