#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The card's read-ahead queue with real threads.

b2l_sd_readahead.h and the strategy functions of b2l_ufs_disk.c, unchanged,
over a slow synthetic card: several readers with their own read-ahead, writers,
and one worker. Built twice, with ASan/UBSan and with TSan. A finished
asynchronous buffer is freed at once, so a late access is an error."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DEV = ROOT / 'xnu-overlay/bsd/dev'
disk = (DEV / 'b2l_ufs_disk.c').read_text()


def between(a, b):
    start = disk.index(a)
    return disk[start:disk.index(b, start)]


strategy = between('static uint64_t\nb2l_sd_us(uint64_t ticks)', 'static int\nb2l_read(dev_t dev')
worker = between('static void\nb2l_sd_worker(__unused', '/* Boot argument b2l_sd_async=0')
start = between('static void\nb2l_sd_worker_start(void)', 'void\nb2l_ufs_disk_init(void)')
# The switch, and the worker only after the card's views can exist.
assert '"b2l_sd_async"' in start and start.index('kernel_thread_start') < start.index('enabled = on != 0')
assert 'b2l_strategy_now(bp, 1)' in worker and 'b2l_ra_next(&b2l_sd_queue, 2)' in worker

TEST = r'''
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define B_READ 1
#define B_ASYNC 2
#define B_CLUSTER 0x40
#define B_PAGEIO 0x80
#define PRIBIO 16
typedef char *host_caddr;
#define caddr_t host_caddr
/* One lock type: a mutex with one condition for everything slept on. */
typedef struct { pthread_mutex_t m; pthread_cond_t c; } lck_mtx_t;
static lck_mtx_t b2l_ufs_disk_lock = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER };
static lck_mtx_t b2l_sd_queue_lock = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER };
static void lck_mtx_lock(lck_mtx_t *l) { assert(!pthread_mutex_lock(&l->m)); }
static void lck_mtx_unlock(lck_mtx_t *l) { assert(!pthread_mutex_unlock(&l->m)); }
static void wakeup(void *chan) { (void)chan; pthread_cond_broadcast(&b2l_sd_queue_lock.c); }
static int msleep(void *chan, lck_mtx_t *l, int pri, const char *why, struct timespec *t)
{
	struct timespec until;
	(void)chan; (void)pri; (void)why; assert(l == &b2l_sd_queue_lock);
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += t->tv_sec; until.tv_nsec += t->tv_nsec;
	if (until.tv_nsec >= 1000000000L) { until.tv_nsec -= 1000000000L; until.tv_sec++; }
	return pthread_cond_timedwait(&l->c, &l->m, &until);
}
static uint64_t mach_absolute_time(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

struct buf { int dev, flags, error; uint32_t count, resid; int64_t blkno; unsigned char *data; void *drv; int done, mapped; };
#define BLOCKS 4096u
static unsigned char card[BLOCKS * 512];
static unsigned finished_ahead, by_worker, in_transfer;
static pthread_t worker_id;
static int buf_device(struct buf *b) { return b->dev; }
static uint32_t buf_count(struct buf *b) { return b->count; }
static int buf_flags(struct buf *b) { return b->flags; }
static int64_t buf_blkno(struct buf *b) { return b->blkno; }
static void buf_setresid(struct buf *b, uint32_t n) { b->resid = n; }
static void buf_seterror(struct buf *b, int e) { b->error = e; }
static void *buf_drvdata(struct buf *b) { return b->drv; }
static void buf_setdrvdata(struct buf *b, void *p) { b->drv = p; }
static int buf_map(struct buf *b, caddr_t *out) { assert(!b->mapped); b->mapped = 1; *out = (caddr_t)b->data; return 0; }
static void buf_unmap(struct buf *b) { assert(b->mapped); b->mapped = 0; }
static void buf_biodone(struct buf *b)
{
	assert(!b->done && !b->mapped); b->done = 1;
	if (!(b->flags & B_ASYNC)) return;
	if (b->blkno >= 0) assert(!b->error && !b->resid && !memcmp(b->data, card + b->blkno * 512, b->count));
	else assert(b->error == EINVAL && b->resid == b->count);
	if (pthread_equal(pthread_self(), worker_id)) __atomic_fetch_add(&by_worker, 1, __ATOMIC_RELAXED);
	free(b->data); free(b);
	__atomic_fetch_add(&finished_ahead, 1, __ATOMIC_RELEASE);
}
#define B2L_DISK_UFS 0U
#define B2L_DISK_SD 1U
struct b2l_ufs_view { uint64_t base, size; uint32_t sector_size; int ready, writable; };
struct b2l_disk { int reader; } b2l_disks[2];
static struct b2l_ufs_view view = { 0, sizeof(card), 512, 1, 1 };
static struct b2l_disk *b2l_disk_of(int dev) { return &b2l_disks[dev]; }
static struct b2l_ufs_view *b2l_view(int dev) { (void)dev; return &view; }
static void slow(size_t n) { assert(!in_transfer); in_transfer = 1; usleep((useconds_t)(20 + n / 2000)); assert(in_transfer); in_transfer = 0; }
static int b2l_ufs_read_view(int *r, uint64_t base, uint64_t size, uint64_t off, size_t n, int w, void *out, size_t *done)
{ (void)r; (void)w; assert(off + n <= size); slow(n); memcpy(out, card + base + off, n); *done = n; return 0; }
static int b2l_ufs_write_view(int *r, uint64_t base, uint64_t size, uint64_t off, size_t n, const void *in, size_t *done)
{ (void)r; assert(off + n <= size); slow(n); memcpy(card + base + off, in, n); *done = n; return 0; }
#include "b2l_sd_readahead.h"
#include "b2l_sd_trace.h"
static struct b2l_sd_trace b2l_sd_trace;
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static struct b2l_ra_queue b2l_sd_queue = { .lock = &b2l_sd_queue_lock };
STRATEGY
static int stop;
static void *worker(void *arg)
{
	(void)arg;
	while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE) || b2l_sd_queue.head) {
		struct buf *bp = b2l_ra_next(&b2l_sd_queue, 1);
		if (bp) b2l_strategy_now(bp, 1);
	}
	return NULL;
}
static unsigned issued;
static void ahead(int64_t block, uint32_t bytes)
{
	struct buf *b = calloc(1, sizeof(*b));
	*b = (struct buf){ .dev = B2L_DISK_SD, .flags = B_READ | B_ASYNC | B_CLUSTER, .count = bytes, .blkno = block, .data = malloc(bytes) };
	__atomic_fetch_add(&issued, 1, __ATOMIC_RELAXED);
	b2l_strategy(b);
}
/* Each reader has its own quarter, read from front to back with read-ahead;
 * the last quarter belongs to the writer. */
static void *reader(void *arg)
{
	unsigned k = (unsigned)(uintptr_t)arg, seed = k + 1;
	static _Thread_local unsigned char out[32768];
	for (unsigned i = 0; i < 150; i++) {
		int64_t block = k * 1024 + rand_r(&seed) % (1024 - 192);
		uint32_t bytes = 512u << rand_r(&seed) % 7;
		if (i % 3) ahead(block + 64, 65536);
		if (i % 50 == 7) ahead(-1, 512);
		struct buf b = { .dev = B2L_DISK_SD, .flags = B_READ | B_CLUSTER, .count = bytes, .blkno = block, .data = out };
		b2l_strategy(&b);
		assert(b.done && !b.error && !b.resid && !memcmp(out, card + block * 512, bytes));
	}
	return NULL;
}
static void *writer(void *arg)
{
	unsigned char data[4096], back[4096];
	(void)arg;
	for (unsigned i = 0; i < 100; i++) {
		int64_t block = 3 * 1024 + (i * 37) % 1000;
		memset(data, (int)i + 1, sizeof(data));
		struct buf b = { .dev = B2L_DISK_SD, .flags = B_CLUSTER, .count = sizeof(data), .blkno = block, .data = data };
		b2l_strategy(&b); assert(b.done && !b.error);
		b = (struct buf){ .dev = B2L_DISK_SD, .flags = B_READ, .count = sizeof(back), .blkno = block, .data = back };
		b2l_strategy(&b); assert(b.done && !b.error && !memcmp(data, back, sizeof(data)));
	}
	return NULL;
}
int main(void)
{
	pthread_t t[4];
	for (size_t i = 0; i < sizeof(card); i++) card[i] = (unsigned char)(i * 31 + i / 512);
	/* Traced from both sides at once, under the disk lock. */
	b2l_sd_trace = (struct b2l_sd_trace){ .entry = calloc(4096, sizeof(struct b2l_sd_trace_entry)), .capacity = 4096, .open = 1 };
	assert(!pthread_create(&worker_id, NULL, worker, NULL));
	for (int on = 0; on < 2; on++) {
		lck_mtx_lock(&b2l_sd_queue_lock); b2l_sd_queue.enabled = on; lck_mtx_unlock(&b2l_sd_queue_lock);
		for (unsigned i = 0; i < 4; i++)
			assert(!pthread_create(&t[i], NULL, i < 3 ? reader : writer, (void *)(uintptr_t)i));
		for (unsigned i = 0; i < 4; i++) assert(!pthread_join(t[i], NULL));
		/* Nothing is lost, and nothing is starved: the queue empties. */
		for (unsigned ms = 0; __atomic_load_n(&finished_ahead, __ATOMIC_ACQUIRE) != issued; ms++) { assert(ms < 20000); usleep(1000); }
		if (!on) assert(!by_worker && issued);
	}
	assert(by_worker);
	/* The point of it: starting a read-ahead does not wait for the card. */
	uint64_t before = mach_absolute_time();
	lck_mtx_lock(&b2l_ufs_disk_lock);
	for (unsigned i = 0; i < 8; i++) ahead(i * 128, 65536);
	lck_mtx_unlock(&b2l_ufs_disk_lock);
	assert(mach_absolute_time() - before < 5000000000ULL);
	__atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
	assert(!pthread_join(worker_id, NULL));
	assert(finished_ahead == issued && !b2l_sd_queue.depth && !b2l_sd_queue.head && !b2l_sd_queue.tail && !b2l_sd_queue.demand);
	struct b2l_ra_stats *s = &b2l_sd_queue.stats;
	uint64_t traced = 0;
	for (unsigned i = 0; i < b2l_sd_trace.count; i++) traced += b2l_sd_trace.entry[i].blocks * 512u;
	assert(!b2l_sd_trace.lost && traced == s->kind[0].bytes + s->kind[1].bytes + s->kind[2].bytes);
	free(b2l_sd_trace.entry);
	assert(s->kind[B2L_RA_DEMAND].ops + s->kind[B2L_RA_AHEAD].ops && s->kind[B2L_RA_WRITE].ops == 200);
	printf("read-ahead %u of %u by the worker, held %llu, full %llu\n", by_worker, issued, s->held, s->full);
	return 0;
}
'''.replace('STRATEGY', strategy)

with tempfile.TemporaryDirectory(prefix='b2l-sd-ahead-') as td:
    source = Path(td) / 'test.c'
    source.write_text(TEST)
    cc = shlex.split(os.environ.get('CC', 'clang'))
    for name, flags in (('ASan', '-fsanitize=address,undefined'), ('TSan', '-fsanitize=thread')):
        binary = Path(td) / name
        subprocess.run(cc + ['-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-g', '-O1',
                             flags, '-I' + str(DEV), str(source), '-o', str(binary)], check=True)
        out = subprocess.run([str(binary)], check=True, capture_output=True, text=True, timeout=120).stdout
        print(name + ':', out.strip())
print('SD read-ahead queue, worker and strategy dispatch tests passed')
