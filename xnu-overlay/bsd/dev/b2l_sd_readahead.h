/* SPDX-License-Identifier: MIT
 * The card's read-ahead queue and its counters.
 *
 * b2l_strategy() does every transfer in the caller, start to finish. For the
 * reads the cluster layer starts ahead of need (B_ASYNC) that defeats their
 * purpose: the thread that should go on with the data it has waits for data it
 * may want later. Those reads, and only those, are queued here for one worker
 * thread. Everything else (reads somebody waits for, page-ins, every write,
 * everything on UFS) stays in the caller, as before.
 *
 * Reads somebody waits for ("demand") go first: the worker holds the next
 * queued read back while one is in progress, but at most B2L_RA_HOLD_MS, so
 * that a thread waiting for a page of a queued read is not kept waiting by
 * the others.
 *
 * Included by b2l_ufs_disk.c and by tests/test_sd_readahead.py, which runs
 * this code with threads. */
#ifndef B2L_SD_READAHEAD_H
#define B2L_SD_READAHEAD_H

/* Queued reads (512 KiB each at most) before the caller does its own again.
 * Short on purpose: somebody may come to need a page of the last one. */
#define B2L_RA_DEPTH 8U
#define B2L_RA_HOLD_MS 2

enum { B2L_RA_DEMAND, B2L_RA_AHEAD, B2L_RA_WRITE, B2L_RA_KINDS };
/* Reads by size: up to 16, 64 and 256 KiB, and larger. */
#define B2L_RA_SIZES 4U

struct b2l_ra_count {
	uint64_t ops, bytes;
	/* Ticks: waiting for the disk, then the transfer itself. */
	uint64_t wait, busy;
};

struct b2l_ra_stats {
	struct b2l_ra_count kind[B2L_RA_KINDS];
	uint64_t size[B2L_RA_SIZES];
	/* Queued; done by the caller because the queue was full; held back. */
	uint64_t queued, full, held;
};

struct b2l_ra_queue {
	lck_mtx_t *lock;
	struct buf *head, *tail;
	unsigned depth, demand;
	/* Since the last report. */
	unsigned deepest;
	uint64_t longest_demand;
	int enabled;
	struct b2l_ra_stats stats;
};

/* May this buffer be done by another thread, later? Only cluster reads: they
 * carry their own UPL, so any thread can map them, and nobody waits. */
static inline int
b2l_ra_eligible(int flags)
{
	return (flags & (B_READ | B_ASYNC | B_CLUSTER | B_PAGEIO)) == (B_READ | B_ASYNC | B_CLUSTER);
}

/* 1: the worker has it, and it may already be finished and gone. 0: the
 * caller does it. */
static inline int
b2l_ra_submit(struct b2l_ra_queue *q, struct buf *bp)
{
	int taken = 0;
	lck_mtx_lock(q->lock);
	if (q->enabled) {
		if (q->depth < B2L_RA_DEPTH) {
			/* The driver's own field: nothing above looks at it. */
			buf_setdrvdata(bp, NULL);
			if (q->tail) buf_setdrvdata(q->tail, bp);
			else q->head = bp;
			q->tail = bp;
			if (++q->depth > q->deepest) q->deepest = q->depth;
			q->stats.queued++;
			taken = 1;
			wakeup(&q->head);
		} else {
			q->stats.full++;
		}
	}
	lck_mtx_unlock(q->lock);
	return taken;
}

static inline void
b2l_ra_demand_begin(struct b2l_ra_queue *q)
{
	lck_mtx_lock(q->lock);
	q->demand++;
	lck_mtx_unlock(q->lock);
}

static inline void
b2l_ra_demand_end(struct b2l_ra_queue *q)
{
	lck_mtx_lock(q->lock);
	if (--q->demand == 0) wakeup(&q->demand);
	lck_mtx_unlock(q->lock);
}

static inline void
b2l_ra_account(struct b2l_ra_queue *q, unsigned kind, uint32_t bytes, uint64_t wait, uint64_t busy)
{
	struct b2l_ra_count *c = &q->stats.kind[kind];
	lck_mtx_lock(q->lock);
	c->ops++; c->bytes += bytes; c->wait += wait; c->busy += busy;
	if (kind != B2L_RA_WRITE)
		q->stats.size[bytes <= 16384 ? 0 : bytes <= 65536 ? 1 : bytes <= 262144 ? 2 : 3]++;
	if (kind == B2L_RA_DEMAND && wait + busy > q->longest_demand) q->longest_demand = wait + busy;
	lck_mtx_unlock(q->lock);
}

/* The worker's: the next queued read, or NULL after `seconds` without one. */
static inline struct buf *
b2l_ra_next(struct b2l_ra_queue *q, int seconds)
{
	struct timespec idle = { .tv_sec = seconds, .tv_nsec = 0 };
	struct timespec hold = { .tv_sec = 0, .tv_nsec = B2L_RA_HOLD_MS * 1000000L };
	struct buf *bp;
	lck_mtx_lock(q->lock);
	if (!q->head) (void)msleep(&q->head, q->lock, PRIBIO, "b2l_sd_ahead", &idle);
	if (q->head && q->demand) {
		q->stats.held++;
		(void)msleep(&q->demand, q->lock, PRIBIO, "b2l_sd_hold", &hold);
	}
	bp = q->head;
	if (bp) {
		q->head = (struct buf *)buf_drvdata(bp);
		if (!q->head) q->tail = NULL;
		buf_setdrvdata(bp, NULL);
		q->depth--;
	}
	lck_mtx_unlock(q->lock);
	return bp;
}

/* What happened since the last call (the worker's only). Returns 0 if
 * nothing did. */
static inline int
b2l_ra_delta(struct b2l_ra_queue *q, struct b2l_ra_stats *last, struct b2l_ra_stats *out,
    unsigned *deepest, uint64_t *longest)
{
	uint64_t ops = 0;
	lck_mtx_lock(q->lock);
	struct b2l_ra_stats now = q->stats;
	*deepest = q->deepest; *longest = q->longest_demand;
	q->deepest = q->depth; q->longest_demand = 0;
	lck_mtx_unlock(q->lock);
	for (unsigned k = 0; k < B2L_RA_KINDS; k++) {
		out->kind[k].ops = now.kind[k].ops - last->kind[k].ops;
		out->kind[k].bytes = now.kind[k].bytes - last->kind[k].bytes;
		out->kind[k].wait = now.kind[k].wait - last->kind[k].wait;
		out->kind[k].busy = now.kind[k].busy - last->kind[k].busy;
		ops += out->kind[k].ops;
	}
	for (unsigned s = 0; s < B2L_RA_SIZES; s++) out->size[s] = now.size[s] - last->size[s];
	out->queued = now.queued - last->queued;
	out->full = now.full - last->full;
	out->held = now.held - last->held;
	*last = now;
	return ops != 0;
}
#endif
