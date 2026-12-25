#!/usr/bin/env python3
"""Buffer-object bookkeeping of the B2LMali type 1 client, on the host.

Runs the real b2l_mali_bo.h: address ranges never overlap and never leave the
arena, a small buffer's freed address is not the first one handed out again, a
load like backboardd's leaves room for whole-screen pictures, the heap is
backed to its limit only, imports cost no memory of our own and keep one
handle per object, limits hold and failed reservations leave nothing behind,
a submit must name the buffer its job chain is in, and job results are kept
for the last 64 jobs. Clients sharing a space see only their own buffers. Also the two additions to b2l_mali_core.h: the page
entry lookup, and the chain runner, which must report a failed chain at once.
"""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "xnu-overlay/iokit/Kernel/arm"
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "b2l_mali_core.h"
#include "b2l_mali_bo.h"
#include "b2l_mali_uapi.h"

#define BASE 0x44000000ull
#define ARENA (0xfe000000ull - BASE)
#define CAP 64u
static uint64_t bitmap[B2L_BO_BITMAP_WORDS(ARENA)];
static struct b2l_bo table[CAP];
static struct b2l_bo_space s;

static void fresh(uint64_t bytes, uint64_t limit, uint64_t heap) {
 memset(bitmap, 0xa5, sizeof bitmap); memset(table, 0xa5, sizeof table);
 assert(b2l_bo_space_init(&s, BASE, bytes, bitmap, table, CAP, limit, heap));
}
static void check_disjoint(void) {
 uint64_t own = 0, imports = 0; unsigned live = 0;
 for (unsigned i = 0; i < CAP; i++) {
  if (!table[i].va) continue;
  live++;
  uint64_t a = table[i].va, b = a + ((uint64_t)table[i].pages << 12);
  assert(a >= s.base && b <= s.base + ((uint64_t)s.pages << 12) && !(a & 4095));
  assert(table[i].backed <= table[i].pages);
  if (table[i].flags & B2L_BO_IMPORT) imports += (uint64_t)table[i].pages << 12;
  else own += (uint64_t)table[i].backed << 12;
  for (unsigned j = i + 1; j < CAP; j++) {
   if (!table[j].va) continue;
   uint64_t c = table[j].va, d = c + ((uint64_t)table[j].pages << 12);
   assert(b <= c || d <= a);
  }
  for (uint32_t p = 0; p < table[i].pages; p++)
   assert(b2l_bo_page_taken(&s, (uint32_t)((a - s.base) >> 12) + p));
 }
 assert(live == s.live && own == s.own_bytes && imports == s.import_bytes);
 uint64_t taken = 0;
 for (uint32_t p = 0; p < s.pages; p++) taken += b2l_bo_page_taken(&s, p);
 assert(taken << 12 == own + imports + /* unbacked heap tail */ 0 ||
        taken << 12 >= own + imports);
}

/* The chain runner against a GPU that finishes, fails or hangs. */
static struct { uint32_t regs[0x5000 / 4]; int mode, polls, stopped; } g;
static uint32_t rd(void *c, uint32_t o) {
 (void)c;
 if (o == B2L_MALI_JOB_IRQ_RAWSTAT && g.regs[(B2L_MALI_JS0 + B2L_MALI_JS_STRIDE + B2L_MALI_JS_COMMAND_NEXT) / 4]) {
  if (++g.polls < 3) return 0;
  if (g.mode == 0) return B2L_MALI_JOB_DONE(1);
  if (g.mode == 1) return B2L_MALI_JOB_FAILED(1);
  if (g.mode == 3) return B2L_MALI_JOB_FAILED(1);
  return g.stopped ? B2L_MALI_JOB_FAILED(1) : 0;
 }
 if (o == B2L_MALI_JS0 + B2L_MALI_JS_STRIDE + B2L_MALI_JS_STATUS) return g.mode == 1 ? 0x58 : 0;
 return g.regs[o / 4];
}
static void wr(void *c, uint32_t o, uint32_t v) {
 (void)c; g.regs[o / 4] = v;
 if (o == B2L_MALI_JS0 + B2L_MALI_JS_STRIDE + B2L_MALI_JS_COMMAND && v == B2L_MALI_JS_HARD_STOP) g.stopped = 1;
}
static void dl(void *c, uint32_t us) { (void)c; (void)us; }

/* What backboardd has (boot 100): some 900 small buffers and 600 MiB of large ones that come and go. The 1984 MiB
 * and 768 MiB of boot 99, so that the way of searching is what is tested. */
#define LOAD_CAP 4096u
static void load(void) {
 static struct b2l_bo many[LOAD_CAP]; static uint32_t live[2][LOAD_CAP]; unsigned n[2] = { 0 }; uint32_t r = 1;
 assert(b2l_bo_space_init(&s, BASE, 1984ull << 20, bitmap, many, LOAD_CAP, 768ull << 20, 32ull << 20));
 uint32_t heap, handle; struct b2l_bo *bo; uint64_t large = 0;
 assert(b2l_bo_reserve(&s, 128ull << 20, B2L_BO_HEAP, 0, &heap, &bo) == B2L_BO_OK);
 for (unsigned k = 0; k < 60000; k++) {
  r = r * 1664525u + 1013904223u;
  unsigned big = (r >> 16) % 8 == 0;
  uint64_t bytes = big ? (4ull + (r >> 20) % 36) << 20 : (uint64_t)(1 + (r >> 20) % 32) << 12;
  while (big ? large + bytes > 600ull << 20 : n[0] >= 900) {
   unsigned i = (r >> 8) % n[big]; uint32_t gone = live[big][i];
   if (big) large -= (uint64_t)b2l_bo_lookup(&s, gone)->pages << 12;
   assert(b2l_bo_release(&s, gone) == B2L_BO_OK); live[big][i] = live[big][--n[big]];
  }
  int error = b2l_bo_reserve(&s, bytes, 0, 0, &handle, &bo);
  if (error) { printf("round %u: %llu KiB refused, error %d, %llu MiB in use\n", k, (unsigned long long)bytes >> 10, error, (unsigned long long)s.own_bytes >> 20); exit(1); }
  if (big) large += bytes;
  live[big][n[big]++] = handle;
 }
}

int main(void) {
 uint32_t h[CAP + 1]; struct b2l_bo *bo;
 load();

 /* Bad arenas. */
 assert(!b2l_bo_space_init(&s, BASE + 1, ARENA, bitmap, table, CAP, 1, 1));
 assert(!b2l_bo_space_init(&s, BASE, 0, bitmap, table, CAP, 1, 1));
 assert(!b2l_bo_space_init(&s, BASE, ARENA, bitmap, table, 0, 1, 1));

 /* Sizes round up to pages; ranges are disjoint and inside the arena. */
 fresh(ARENA, 256ull << 20, 32ull << 20);
 assert(s.next_job == 1 && !s.live);
 assert(b2l_bo_reserve(&s, 1, 0, 0, &h[0], &bo) == B2L_BO_OK && bo->pages == 1 && bo->backed == 1 && bo->va == BASE);
 assert(b2l_bo_reserve(&s, 4097, B2L_BO_EXEC, 0, &h[1], &bo) == B2L_BO_OK && bo->pages == 2 && bo->va == BASE + 4096);
 assert(bo->flags == B2L_BO_EXEC && h[0] == 1 && h[1] == 2);
 assert(b2l_bo_reserve(&s, 0, 0, 0, &h[2], &bo) == B2L_BO_E_ARGUMENT);
 assert(b2l_bo_reserve(&s, 4096, 0x80, 0, &h[2], &bo) == B2L_BO_E_ARGUMENT);
 assert(b2l_bo_reserve(&s, 4096, B2L_BO_IMPORT, 0, &h[2], &bo) == B2L_BO_E_ARGUMENT);
 assert(b2l_bo_reserve(&s, 4096, B2L_BO_HEAP, 1, &h[2], &bo) == B2L_BO_E_ARGUMENT);
 assert(b2l_bo_reserve(&s, ARENA + 4096, 0, 1, &h[2], &bo) == B2L_BO_E_ARGUMENT);
 assert(b2l_bo_reserve(&s, ~0ull, 0, 0, &h[2], &bo) == B2L_BO_E_ARGUMENT);
 check_disjoint();

 /* The heap: range in full, memory to the limit; a small heap is all backed. */
 assert(b2l_bo_reserve(&s, 128ull << 20, B2L_BO_HEAP, 0, &h[2], &bo) == B2L_BO_OK);
 assert(bo->pages == (128u << 20) >> 12 && bo->backed == (32u << 20) >> 12);
 assert(s.own_bytes == 3 * 4096 + (32ull << 20));
 uint64_t heap_va = bo->va;
 assert(heap_va == BASE + ARENA - (128ull << 20));    /* large: as high as it fits */
 assert(b2l_bo_reserve(&s, 1ull << 20, B2L_BO_HEAP, 0, &h[3], &bo) == B2L_BO_OK && bo->backed == bo->pages);
 assert(bo->va == heap_va - (1ull << 20));
 check_disjoint();

 /* Our own memory is limited; imports are not, and take no memory of ours. */
 assert(b2l_bo_reserve(&s, 256ull << 20, 0, 0, &h[4], &bo) == B2L_BO_E_MEMORY);
 check_disjoint();
 static int object_a, object_b;
 assert(b2l_bo_reserve(&s, 512ull << 20, 0, 1, &h[4], &bo) == B2L_BO_OK);
 assert((bo->flags & B2L_BO_IMPORT) && bo->backed == bo->pages && s.import_bytes == 512ull << 20);
 bo->object = &object_a;
 assert(b2l_bo_find_import(&s, &object_a) == h[4] && !b2l_bo_find_import(&s, &object_b));
 /* An object of our own with the same pointer is not an import. */
 b2l_bo_lookup(&s, h[0])->object = &object_b;
 assert(!b2l_bo_find_import(&s, &object_b));
 check_disjoint();

 /* Lookups. */
 assert(!b2l_bo_lookup(&s, 0) && !b2l_bo_lookup(&s, CAP + 1) && !b2l_bo_lookup(&s, 40));
 assert(b2l_bo_lookup(&s, h[1])->va == BASE + 4096);
 assert(b2l_bo_release(&s, 40) == B2L_BO_E_ARGUMENT && b2l_bo_release(&s, 0) == B2L_BO_E_ARGUMENT);

 /* A small one's freed address comes back, but not first: the search goes on
  * from the last allocation and wraps. */
 uint64_t freed = b2l_bo_lookup(&s, h[1])->va;
 assert(b2l_bo_release(&s, h[1]) == B2L_BO_OK && !b2l_bo_lookup(&s, h[1]));
 assert(b2l_bo_release(&s, h[1]) == B2L_BO_E_ARGUMENT);
 uint32_t again;
 assert(b2l_bo_reserve(&s, 8192, 0, 0, &again, &bo) == B2L_BO_OK && again == h[1] && bo->va != freed);
 assert(bo->va == freed + 8192 && b2l_bo_lookup(&s, h[4])->va == heap_va - (513ull << 20));
 check_disjoint();
 assert(b2l_bo_release(&s, h[4]) == B2L_BO_OK && s.import_bytes == 0 && !b2l_bo_find_import(&s, &object_a));

 /* Submits. */
 uint32_t list[3] = { h[0], h[2], h[3] };
 uint64_t a0 = b2l_bo_lookup(&s, h[0])->va;
 assert(b2l_bo_check_submit(&s, a0, list, 3) == B2L_BO_OK);
 assert(b2l_bo_check_submit(&s, a0 + 64, list, 3) == B2L_BO_OK);
 assert(b2l_bo_check_submit(&s, a0 + 4096 - 64, list, 3) == B2L_BO_OK);
 assert(b2l_bo_check_submit(&s, a0 + 4096, list, 3) == B2L_BO_E_JOB);    /* past its end */
 assert(b2l_bo_check_submit(&s, a0 + 32, list, 3) == B2L_BO_E_JOB);      /* unaligned */
 assert(b2l_bo_check_submit(&s, 0, list, 3) == B2L_BO_E_JOB);
 assert(b2l_bo_check_submit(&s, a0, list + 1, 2) == B2L_BO_E_JOB);       /* its buffer not named */
 assert(b2l_bo_check_submit(&s, a0, list, 0) == B2L_BO_E_JOB);
 /* In the heap: fine where backed, refused in the unbacked tail. */
 assert(b2l_bo_check_submit(&s, heap_va + (32ull << 20) - 64, list, 3) == B2L_BO_OK);
 assert(b2l_bo_check_submit(&s, heap_va + (32ull << 20), list, 3) == B2L_BO_E_JOB);
 uint32_t stale[2] = { h[0], h[4] };
 assert(b2l_bo_check_submit(&s, a0, stale, 2) == B2L_BO_E_ARGUMENT);     /* freed handle */

 /* Job numbers and results. */
 assert(b2l_bo_job_status(&s, 0) == B2L_BO_JOB_UNKNOWN && b2l_bo_job_status(&s, 1) == B2L_BO_JOB_UNKNOWN);
 uint64_t j1 = b2l_bo_job_begin(&s, list, 3);
 assert(j1 == 1 && b2l_bo_lookup(&s, h[2])->last_job == 1 && b2l_bo_lookup(&s, again)->last_job == 0);
 assert(b2l_bo_job_status(&s, j1) == B2L_BO_JOB_PENDING);
 b2l_bo_job_end(&s, j1, 1);
 assert(b2l_bo_job_status(&s, j1) == 1 && b2l_bo_job_status(&s, 2) == B2L_BO_JOB_UNKNOWN);
 uint64_t j2 = b2l_bo_job_begin(&s, list, 1);
 b2l_bo_job_end(&s, j2, 0x58);
 assert(b2l_bo_job_status(&s, j2) == 0x58 && b2l_bo_job_status(&s, j1) == 1);
 for (unsigned i = 0; i < B2L_BO_RESULTS; i++) b2l_bo_job_end(&s, b2l_bo_job_begin(&s, list, 1), 1);
 assert(b2l_bo_job_status(&s, j1) == B2L_BO_JOB_FORGOTTEN && b2l_bo_job_status(&s, j2) == B2L_BO_JOB_FORGOTTEN);
 assert(b2l_bo_job_status(&s, 3) == 1 && b2l_bo_job_status(&s, s.next_job - 1) == 1);
 assert(b2l_bo_lookup(&s, h[0])->last_job == s.next_job - 1);

 /* Two clients in one space: each names only its own buffers, imports the
    same surface under its own handle, and leaves nothing when it goes. */
 fresh(4096ull * 4096, 1ull << 30, 0);
 uint32_t c1, c2, i1, i2, next = 0, n2 = 0;
 struct b2l_bo *b1, *b2;
 assert(b2l_bo_reserve_owned(&s, 4096, B2L_BO_EXEC, 0, 1, &c1, &b1) == B2L_BO_OK && b1->owner == 1);
 assert(b2l_bo_reserve_owned(&s, 4096, B2L_BO_EXEC, 0, 2, &c2, &b2) == B2L_BO_OK && b2->owner == 2);
 assert(b2l_bo_lookup_owned(&s, c1, 1) == b1 && !b2l_bo_lookup_owned(&s, c1, 2));
 assert(!b2l_bo_lookup_owned(&s, c2, 1) && b2l_bo_lookup_owned(&s, c2, 2) == b2);
 assert(b2l_bo_check_submit_owned(&s, b1->va, &c1, 1, 1) == B2L_BO_OK);
 assert(b2l_bo_check_submit_owned(&s, b1->va, &c1, 1, 2) == B2L_BO_E_ARGUMENT);   /* not its buffer */
 assert(b2l_bo_check_submit_owned(&s, b2->va, &c1, 1, 1) == B2L_BO_E_JOB);        /* chain in another's */
 uint32_t both[2] = { c1, c2 };
 assert(b2l_bo_check_submit_owned(&s, b1->va, both, 2, 1) == B2L_BO_E_ARGUMENT);
 assert(b2l_bo_reserve_owned(&s, 8192, 0, 1, 1, &i1, &bo) == B2L_BO_OK); bo->object = &object_a;
 assert(b2l_bo_reserve_owned(&s, 8192, 0, 1, 2, &i2, &bo) == B2L_BO_OK); bo->object = &object_a;
 assert(i1 != i2 && b2l_bo_find_import_owned(&s, &object_a, 1) == i1 && b2l_bo_find_import_owned(&s, &object_a, 2) == i2);
 assert(!b2l_bo_find_import_owned(&s, &object_a, 3) && !b2l_bo_find_import(&s, &object_a));
 assert(b2l_bo_check_submit(&s, b1->va, &c1, 1) != B2L_BO_OK);                               /* owner 0 sees neither */
 check_disjoint();
 while ((next = b2l_bo_next_owned(&s, 2, next)) != 0) { assert(table[next - 1].owner == 2); n2++; }
 assert(n2 == 2);
 while ((next = b2l_bo_next_owned(&s, 2, 0)) != 0) assert(!b2l_bo_release(&s, next));
 assert(s.live == 2 && b2l_bo_lookup_owned(&s, c1, 1) && b2l_bo_find_import_owned(&s, &object_a, 1) == i1);
 assert(!b2l_bo_next_owned(&s, 2, 0) && b2l_bo_next_owned(&s, 1, 0));
 /* A handle that comes back belongs to whoever took it last. */
 assert(b2l_bo_reserve_owned(&s, 4096, 0, 0, 2, &c2, &b2) == B2L_BO_OK && !b2l_bo_lookup_owned(&s, c2, 1));
 assert(b2l_bo_reserve(&s, 4096, 0, 0, &c2, &b2) == B2L_BO_OK && b2->owner == 0);
 check_disjoint();

 /* A full handle table, then a full arena, each leaving nothing behind. */
 fresh(64 * 4096, 1ull << 30, 0);
 for (unsigned i = 0; i < CAP; i++) assert(b2l_bo_reserve(&s, 4096, 0, 0, &h[i], &bo) == B2L_BO_OK);
 assert(b2l_bo_reserve(&s, 4096, 0, 0, &h[CAP], &bo) == B2L_BO_E_HANDLES);
 check_disjoint();
 fresh(16 * 4096, 1ull << 30, 0);
 for (unsigned i = 0; i < 5; i++) assert(b2l_bo_reserve(&s, 3 * 4096, 0, 0, &h[i], &bo) == B2L_BO_OK);
 assert(b2l_bo_reserve(&s, 2 * 4096, 0, 0, &h[5], &bo) == B2L_BO_E_ADDRESS && s.live == 5 && s.own_bytes == 15 * 4096);
 assert(b2l_bo_reserve(&s, 4096, 0, 0, &h[5], &bo) == B2L_BO_OK && bo->va == BASE + 15 * 4096);
 /* Fragmentation: free two apart, a run of six does not exist, three does. */
 assert(!b2l_bo_release(&s, h[0]) && !b2l_bo_release(&s, h[2]));
 assert(b2l_bo_reserve(&s, 6 * 4096, 0, 0, &h[0], &bo) == B2L_BO_E_ADDRESS);
 assert(b2l_bo_reserve(&s, 3 * 4096, 0, 0, &h[0], &bo) == B2L_BO_OK && bo->va == BASE);
 check_disjoint();
 /* An arena that is not a multiple of 64 pages never hands out its tail. */
 fresh(70 * 4096, 1ull << 30, 0);
 assert(b2l_bo_reserve(&s, 70 * 4096, 0, 0, &h[0], &bo) == B2L_BO_OK);
 assert(b2l_bo_reserve(&s, 4096, 0, 0, &h[1], &bo) == B2L_BO_E_ADDRESS);
 assert(!b2l_bo_release(&s, h[0]));
 assert(b2l_bo_reserve(&s, 71 * 4096, 0, 0, &h[0], &bo) == B2L_BO_E_ARGUMENT);

 /* Churn: random sizes in and out, invariants after every step. */
 fresh(4096ull * 4096, 8ull << 20, 1ull << 20);
 unsigned seed = 12345, lived[CAP], n = 0;
 for (unsigned step = 0; step < 4000; step++) {
  seed = seed * 1103515245u + 12345u;
  if (n && ((seed >> 16) & 3) == 0) {
   unsigned k = (seed >> 8) % n;
   assert(b2l_bo_release(&s, lived[k]) == B2L_BO_OK); lived[k] = lived[--n];
  } else {
   uint32_t handle; uint64_t bytes = (((seed >> 10) % 96) + 1) * 4096ull;
   int import = ((seed >> 20) & 7) == 0, heap = !import && ((seed >> 23) & 15) == 0;
   int r = b2l_bo_reserve(&s, bytes * (heap ? 8 : 1), heap ? B2L_BO_HEAP : 0, import, &handle, &bo);
   if (r == B2L_BO_OK) { lived[n++] = handle; assert(n <= CAP); }
   else assert(r == B2L_BO_E_HANDLES || r == B2L_BO_E_ADDRESS || r == B2L_BO_E_MEMORY);
  }
  if (step % 50 == 0) check_disjoint();
 }
 while (n) assert(b2l_bo_release(&s, lived[--n]) == B2L_BO_OK);
 check_disjoint();
 for (uint32_t p = 0; p < s.pages; p++) assert(!b2l_bo_page_taken(&s, p));

 /* Page entry lookup: NULL before the walk tables exist, the entry after. */
 static uint64_t tables[8 * 512];
 struct b2l_mali_pt pt;
 assert(b2l_mali_pt_init(&pt, tables, 0x880000000ull, 8));
 assert(b2l_mali_pt_entry(&pt, BASE) == NULL);
 assert(b2l_mali_pt_map(&pt, BASE + 5 * 4096, 0x890005000ull));
 uint64_t *entry = b2l_mali_pt_entry(&pt, BASE + 5 * 4096);
 assert(entry && (*entry & B2L_MALI_PT_ADDRESS) == 0x890005000ull);
 assert(b2l_mali_pt_entry(&pt, BASE) == entry - 5 && *b2l_mali_pt_entry(&pt, BASE) == 0);
 assert(b2l_mali_pt_entry(&pt, BASE + (2ull << 20)) == NULL);
 b2l_mali_pt_unmap(&pt, BASE + 5 * 4096);
 assert(*entry == 0);

 /* A table that grows: full after the root, two upper levels and one last level;
  * another piece is taken only then, and what was mapped stays where it was. */
 static uint64_t one[4 * 512], two[4 * 512], many[B2L_MALI_PT_CHUNKS][512];
 assert(b2l_mali_pt_init(&pt, one, 0x880000000ull, 4) && !b2l_mali_pt_add(&pt, two, 0x700000000ull, 4));
 assert(b2l_mali_pt_map(&pt, BASE, 0x890000000ull) && pt.used == 4 && pt.capacity == 4);
 assert(!b2l_mali_pt_map(&pt, BASE + (2ull << 20), 0x890001000ull));
 memset(two, 0xa5, sizeof two);
 assert(!b2l_mali_pt_add(&pt, two, 0x700000008ull, 4) && !b2l_mali_pt_add(&pt, two, 0x700000000ull, 0));
 assert(b2l_mali_pt_add(&pt, two, 0x700000000ull, 4) && pt.capacity == 8 && pt.chunks == 2);
 assert(b2l_mali_pt_map(&pt, BASE + (2ull << 20), 0x890001000ull) && pt.used == 5 && pt.chunk[1].used == 1);
 assert((*b2l_mali_pt_entry(&pt, BASE) & B2L_MALI_PT_ADDRESS) == 0x890000000ull);
 entry = b2l_mali_pt_entry(&pt, BASE + (2ull << 20));
 assert(entry == two && (*entry & B2L_MALI_PT_ADDRESS) == 0x890001000ull && entry[1] == 0 && pt.tables_pa == 0x880000000ull);
 b2l_mali_pt_unmap(&pt, BASE + (2ull << 20)); assert(*entry == 0);
 assert(b2l_mali_pt_init(&pt, many[0], 0x880000000ull, 1));
 for (unsigned page = 0; page < B2L_MALI_PT_CHUNKS - 3; page++) {
  while (!b2l_mali_pt_map(&pt, BASE + ((uint64_t)page << 21), 0x890000000ull)) {
   unsigned i = pt.chunks; assert(i < B2L_MALI_PT_CHUNKS && pt.used == pt.capacity);
   assert(b2l_mali_pt_add(&pt, many[i], 0x700000000ull + ((uint64_t)i << 21), 1));
  }
 }
 assert(b2l_mali_pt_map(&pt, BASE + ((B2L_MALI_PT_CHUNKS - 4ull) << 21), 0x890000000ull) && pt.used == B2L_MALI_PT_CHUNKS);
 assert(!b2l_mali_pt_map(&pt, BASE + ((B2L_MALI_PT_CHUNKS - 3ull) << 21), 0x890000000ull) && !b2l_mali_pt_add(&pt, two, 0x600000000ull, 4));
 /* Two clients at the same address: each table gives its own page. */
 struct b2l_mali_pt other;
 assert(b2l_mali_pt_init(&pt, one, 0x880000000ull, 4) && b2l_mali_pt_init(&other, two, 0x700000000ull, 4));
 assert(b2l_mali_pt_map(&pt, BASE, 0x891000000ull) && b2l_mali_pt_map(&other, BASE, 0x892000000ull));
 assert((*b2l_mali_pt_entry(&pt, BASE) ^ *b2l_mali_pt_entry(&other, BASE)) == (0x891000000ull ^ 0x892000000ull));

 /* Chain runner: done, failed with a code at once, failed without a code, hung. */
 struct b2l_mali_io io = { NULL, rd, wr, dl };
 g.regs[B2L_MALI_SHADER_READY / 4] = 0x770077;
 for (int mode = 0; mode < 4; mode++) {
  g.mode = mode; g.polls = 0; g.stopped = 0;
  g.regs[(B2L_MALI_JS0 + B2L_MALI_JS_STRIDE + B2L_MALI_JS_COMMAND_NEXT) / 4] = 0;
  uint32_t status = b2l_mali_run_chain(&io, B2L_MALI_SLOT_TILER, 0x44001040ull, 1000);
  assert(g.regs[(B2L_MALI_JS0 + B2L_MALI_JS_STRIDE + B2L_MALI_JS_HEAD_NEXT_LO) / 4] == 0x44001040u);
  assert(g.regs[(B2L_MALI_JS0 + B2L_MALI_JS_STRIDE + B2L_MALI_JS_AFFINITY_NEXT_LO) / 4] == 0x770077);
  if (mode == 0) assert(status == 1 && g.polls == 3);
  if (mode == 1) assert(status == 0x58 && g.polls == 3 && !g.stopped);
  if (mode == 3) assert(status == 0x40 && !g.stopped);
  if (mode == 2) assert(status == 0 && g.stopped && g.polls > 50);
 }

 /* The interface structures other code is built against. */
 assert(sizeof(struct b2l_mali_bo_submit) == 16);
 assert(sizeof(struct b2l_mali_bo_info) % 8 == 0 && offsetof(struct b2l_mali_bo_info, shader_present) % 8 == 0);
 puts("PASS");
 return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / "bo_test.c"
    src.write_text(TEST)
    exe = Path(tmp) / "bo_test"
    subprocess.run(["clang", "-std=gnu11", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I", str(CORE), str(src), "-o", str(exe)], check=True)
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    assert run.returncode == 0 and run.stdout.strip() == "PASS", run.stdout + run.stderr[-2500:]

source = (CORE / "B2LMali.cpp").read_text()
# The client must stay behind its switches, and must not reach past the driver's
# existing boundaries: no PMU or CMU access was added for it.
assert 'PE_parse_boot_argn("b2l_metal", &metal, sizeof(metal));\n\tif (gles != 1 && metal != 1) {\n\t\treturn kIOReturnUnsupported;' in source
# Every buffer-object call goes through the client's own space, and the drawing
# client still keeps all of them out (and they it).
# (boSubmit looks its handles up again only after the owned check passed.)
body = source[source.index("B2LMali::boCreate("):source.index("B2LMali::newUserClient(")]
assert body.index("b2l_bo_check_submit_owned(&space->bo, request->job, handles, count, space->id)") < \
    body.index("b2l_bo_lookup(&space->bo, handles[i])")
body = body.replace("b2l_bo_lookup(&space->bo, handles[i])", "")
for unowned in ("b2l_bo_lookup(", "b2l_bo_reserve(", "b2l_bo_find_import(", "b2l_bo_check_submit(",
                "&pt,"):
    assert unowned not in body, unowned
assert "owner->clientOpen || owner->boClients != 0" in source
assert "owner->boDetach(space);\n\t\tspace = NULL;" in source and "--boClients == 0" in source
# The space is selected before the cores come up, and the GPU drops what it
# knew of the other client's tables before the job; a closing client's tables
# leave the GPU before anything of theirs is freed.
submit = source[source.index("B2LMali::boSubmit("):source.index("B2LMaliBOClient::start(")]
assert submit.index("!boSelect(space) || !coresUp()") < submit.index("b2l_mali_flush_all(&io)") < submit.index("b2l_mali_run_chain(")
select = source[source.index("B2LMali::boSelect("):source.index("B2LMali::flushTablesFor(")]
assert "tlbStale = true;" in select and "b2l_mali_set_as0(&io, asRoot)" in select
detach = source[source.index("B2LMali::boDetach("):source.index("B2LMali::boDiscard(")]
assert detach.index("b2l_mali_clear_as0(&io)") < detach.index("asRoot = 0;") < detach.index("boRelease(object)") < detach.index("boDiscard(space)")
# Uncached memory is wired by hand, so it is unwired by hand, and only then.
assert source.count("memory->prepare()") == 2 and '((IOMemoryDescriptor *)object->object)->complete();' in source
assert 'info->kernel = boUncached ? B2L_MALI_BO_KERNEL_UNCACHED : 0;' in source
# The Metal plug-in is named only when asked for.
assert 'if (metal == 1) {\n\t\tstub->setProperty("MetalPluginName", "B2LMetal");' in source
for forbidden in ("0x18400000", "0x1A240000", "0x1a240000", "smc #", "__smc"):
    assert forbidden not in source, forbidden
# The arena fits one client's tables once fully grown: one last-level table per 2 MiB.
import re
va = int(re.search(r"#define B2L_BO_ARENA_VA\s+(0x[0-9a-f]+)ull", source)[1], 16)
end = int(re.search(r"#define B2L_BO_ARENA_END\s+(0x[0-9a-f]+)ull", source)[1], 16)
tables = int(re.search(r"#define B2L_BO_TABLES\s+(\d+)", source)[1]) * \
    int(re.search(r"#define B2L_MALI_PT_CHUNKS\s+(\d+)u", (CORE / "b2l_mali_core.h").read_text())[1])
heap = int(re.search(r"#define B2L_RT_HEAP_BYTES\s+\((\d+)u << 20\)", source)[1]) << 20
heap_va = int(re.search(r"#define B2L_RT_HEAP_VA\s+(0x[0-9a-f]+)ull", source)[1], 16)
assert va % (2 << 20) == 0 and end % (2 << 20) == 0 and end <= 1 << 32
assert heap_va + heap <= va, "the arena overlaps the translator heap"
last_level = (end - va) // (2 << 20)
upper = 1 + 1 + 4       # root, one level-1 table, at most four level-2 tables below 4 GiB
assert last_level + upper <= tables, (last_level, upper, tables)
print("mali buffer-object tests passed")
