/* SPDX-License-Identifier: MIT
 * Minimal native BSD view over the inherited Samsung storage transports: UFS
 * (unit 0, /dev/b2lufs0*) and the microSD card (unit 1, /dev/b2lsd0*).
 * Only the selected, validated HFS root view is writable; whole-disk and other
 * views remain read-only even when they overlap the authorized physical range.
 */
#include <sys/param.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <miscfs/devfs/devfs.h>
#include "b2l_ufs_disk.h"
#include "b2l_ufs_core.h"
#include "b2l_ufs_transport.h"
#include "b2l_sd_transport.h"
#include "b2l_ufs_aux.h"
#include "b2l_sd_log.h"
#include <arm64/b2l_persistent_log.h>
#include <arm64/b2l_early.h>
#include <arm64/b2l_diag.h>
#include "b2l_sd_readahead.h"
#include "b2l_sd_trace.h"
#include <kern/kalloc.h>
#include "../kern/b2l_native_cache.h"
#include "../kern/b2l_cache_core.h"
#include "b2l_plan.h"
void b2l_plan_start(void);
int b2l_capture_io(int,uint64_t,void*,size_t);
int b2l_capture_sync(void);

struct b2l_ufs_view {
	uint64_t base, size;
	uint32_t sector_size;
	int ready, writable;
	void *block_node, *char_node;
};

/* One disk per transport. Both share the device switch entries; the unit is
 * the minor number above the low nine bits, so every UFS minor is unchanged. */
#define B2L_DISK_UFS 0U
#define B2L_DISK_SD 1U
#define B2L_DISK_UNITS 2U
#define B2L_DISK_MINOR_BITS 9U
#define B2L_DISK_MINOR_MASK ((1U << B2L_DISK_MINOR_BITS) - 1U)

struct b2l_disk {
	const char *node, *tag;
	int (*sync)(void);
	struct b2l_ufs_reader reader;
	struct b2l_gpt partitions;
	struct b2l_ufs_view views[B2L_GPT_MAX_ENTRIES + 1];
	unsigned root_index, aux_cache_index;
	uint64_t aux_cache_size;
};

static LCK_GRP_DECLARE(b2l_ufs_disk_group, "b2l-ufs-disk");
static LCK_MTX_DECLARE(b2l_ufs_disk_lock, &b2l_ufs_disk_group);
static struct b2l_disk b2l_disks[B2L_DISK_UNITS] = {
	[B2L_DISK_UFS] = { .node = "b2lufs0", .tag = "B2L UFS" },
	[B2L_DISK_SD] = { .node = "b2lsd0", .tag = "B2L SD" },
};
/* Read-ahead from the card, and what the card spends its time on. */
static LCK_MTX_DECLARE(b2l_sd_queue_lock, &b2l_ufs_disk_group);
static struct b2l_ra_queue b2l_sd_queue = { .lock = &b2l_sd_queue_lock };
static struct b2l_sd_trace b2l_sd_trace;
static unsigned char b2l_read_scratch[B2L_DISK_UNITS][B2L_UFS_MAX_BLOCK_SIZE];
static unsigned char b2l_batch_probe[B2L_UFS_MAX_IO_BYTES];
static int b2l_block_major = -1, b2l_char_major = -1;
/* UFS: one 64 KiB ceiling for reads and writes. The card may take more per
 * command (its reader's max_io_bytes); every disk advertises its own. */
_Static_assert(B2L_UFS_MAX_READ_BYTES == B2L_UFS_MAX_IO_BYTES, "one UFS transfer ceiling");
_Static_assert(B2L_SD_MAX_TRANSFER_BYTES >= B2L_UFS_MAX_IO_BYTES &&
    B2L_SD_MAX_TRANSFER_BYTES % B2L_UFS_MAX_IO_BYTES == 0, "SD transfer ceiling");

static struct b2l_disk *
b2l_disk_of(dev_t dev)
{
	unsigned unit = (unsigned)minor(dev) >> B2L_DISK_MINOR_BITS;
	return unit < B2L_DISK_UNITS ? &b2l_disks[unit] : NULL;
}

static struct b2l_ufs_view *
b2l_view(dev_t dev)
{
	struct b2l_disk *d = b2l_disk_of(dev);
	unsigned n = (unsigned)minor(dev) & B2L_DISK_MINOR_MASK;
	return d && n <= B2L_GPT_MAX_ENTRIES && d->views[n].ready ? &d->views[n] : NULL;
}

static unsigned
b2l_minor(const struct b2l_disk *d, unsigned index)
{
	return (unsigned)(d - b2l_disks) << B2L_DISK_MINOR_BITS | index;
}

static int
b2l_open(dev_t dev, int flags, __unused int type, __unused struct proc *p)
{
	if (!b2l_view(dev)) return ENXIO;
	return (flags & FWRITE) && !b2l_view(dev)->writable ? EROFS : 0;
}

static int
b2l_close(__unused dev_t dev, __unused int flags, __unused int type,
    __unused struct proc *p)
{
	return 0;
}

static uint64_t
b2l_sd_us(uint64_t ticks)
{
	uint64_t ns;
	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / 1000;
}

/* The whole transfer, in this thread. bp is finished (and may be gone) on
 * return. ahead: called by the card's read-ahead worker. */
static void
b2l_strategy_now(struct buf *bp, int ahead)
{
	struct b2l_disk *d = b2l_disk_of(buf_device(bp));
	struct b2l_ufs_view *v = b2l_view(buf_device(bp));
	uint32_t count = buf_count(bp);
	size_t done = 0;
	caddr_t data = NULL;
	int error = 0;
	int card = d == &b2l_disks[B2L_DISK_SD], reading = (buf_flags(bp) & B_READ) != 0;
	uint64_t asked = 0, begun = 0, ended = 0;
	buf_setresid(bp, count);
	if (!v) {
		error = ENXIO;
	} else if (!(buf_flags(bp) & B_READ) && !v->writable) {
		error = EROFS;
	} else if (buf_blkno(bp) < 0) {
		error = EINVAL;
	} else {
		if (card) asked = mach_absolute_time();
		lck_mtx_lock(&b2l_ufs_disk_lock);
		if (card) begun = mach_absolute_time();
		uint64_t block = (uint64_t)buf_blkno(bp);
		if (block > UINT64_MAX / v->sector_size) {
			error = EINVAL;
		} else if ((error = buf_map(bp, &data)) == 0) {
			if (buf_flags(bp) & B_READ)
				error = b2l_ufs_read_view(&d->reader, v->base, v->size,
				    block * v->sector_size, count, 0, data, &done);
			else
				error = b2l_ufs_write_view(&d->reader, v->base, v->size,
				    block * v->sector_size, count, data, &done);
			buf_unmap(bp);
		}
		if (card) ended = mach_absolute_time();
		if (card && b2l_sd_trace.open && done)
			b2l_sd_trace_add(&b2l_sd_trace, b2l_sd_trace_kind(buf_flags(bp)),
			    v->base / 512 + block * v->sector_size / 512, (uint32_t)done / 512,
			    b2l_sd_us(begun) / 1000, b2l_sd_us(ended - begun));
		lck_mtx_unlock(&b2l_ufs_disk_lock);
	}
	if (ended)
		b2l_ra_account(&b2l_sd_queue, ahead ? B2L_RA_AHEAD : reading ? B2L_RA_DEMAND : B2L_RA_WRITE,
		    (uint32_t)done, begun - asked, ended - begun);
	buf_setresid(bp, count - (uint32_t)done);
	if (error) buf_seterror(bp, error);
	buf_biodone(bp);
}

static void
b2l_strategy(struct buf *bp)
{
	int card = b2l_disk_of(buf_device(bp)) == &b2l_disks[B2L_DISK_SD];
	if (card && b2l_ra_eligible(buf_flags(bp)) && b2l_ra_submit(&b2l_sd_queue, bp)) return;
	if (card) b2l_ra_demand_begin(&b2l_sd_queue);
	b2l_strategy_now(bp, 0);
	if (card) b2l_ra_demand_end(&b2l_sd_queue);
}

static int
b2l_read(dev_t dev, struct uio *uio, __unused int flags)
{
	struct b2l_disk *d = b2l_disk_of(dev);
	struct b2l_ufs_view *v = b2l_view(dev);
	if (!v) return ENXIO;
	if (uio_rw(uio) != UIO_READ) return EROFS;
	if (uio_offset(uio) < 0 || uio_resid(uio) < 0) return EINVAL;
	unsigned char scratch[B2L_UFS_MAX_BLOCK_SIZE];
	int error = 0;
	while (uio_resid(uio) > 0) {
		size_t n = (size_t)uio_resid(uio) > sizeof(scratch) ?
		    sizeof(scratch) : (size_t)uio_resid(uio);
		size_t done = 0;
		lck_mtx_lock(&b2l_ufs_disk_lock);
		error = b2l_ufs_read_view(&d->reader, v->base, v->size,
		    (uint64_t)uio_offset(uio), n, 0, scratch, &done);
		lck_mtx_unlock(&b2l_ufs_disk_lock);
		/* Preserve completed bytes even if the next physical read failed. */
		if (done) {
			/* No disk mutex across copyout/user faults. */
			int move_error = uiomove((caddr_t)scratch, (int)done, uio);
			if (move_error) { error = move_error; break; }
		}
		if (error || !done) break;
	}
	return error;
}

static int
b2l_write(dev_t dev, struct uio *uio, __unused int flags)
{
	struct b2l_disk *d = b2l_disk_of(dev);
	struct b2l_ufs_view *v = b2l_view(dev);
	if (!v) return ENXIO;
	if (!v->writable) return EROFS;
	if (!uio || uio_rw(uio) != UIO_WRITE || uio_offset(uio) < 0 ||
	    uio_resid(uio) < 0) return EINVAL;
	lck_mtx_lock(&b2l_ufs_disk_lock);
	int error = b2l_ufs_write_bounds(&d->reader, v->base, v->size,
	    (uint64_t)uio_offset(uio), (size_t)uio_resid(uio));
	lck_mtx_unlock(&b2l_ufs_disk_lock);
	if (error || !uio_resid(uio)) return error;
	struct uio *copy = uio_duplicate(uio);
	if (!copy) return ENOMEM;
	unsigned char scratch[B2L_UFS_MAX_BLOCK_SIZE];
	while (uio_resid(uio) > 0) {
		/* uio_update advances one iovec, not an arbitrary writev span. */
		uio_update(uio, 0);
		size_t current = (size_t)uio_curriovlen(uio);
		if (!current) { error = EINVAL; break; }
		size_t n = (size_t)uio_resid(uio) > sizeof(scratch) ? sizeof(scratch) : (size_t)uio_resid(uio);
		if (n > current) n = current;
		size_t done = 0;
		/* copyin and user faults must never run while holding the disk mutex. */
		error = uiomove((caddr_t)scratch, (int)n, copy);
		if (error) break;
		lck_mtx_lock(&b2l_ufs_disk_lock);
		error = b2l_ufs_write_view(&d->reader, v->base, v->size,
		    (uint64_t)uio_offset(uio), n, scratch, &done);
		lck_mtx_unlock(&b2l_ufs_disk_lock);
		if (done) uio_update(uio, done);
		if (error || !done) break;
	}
	uio_free(copy);
	return error;
}

static int
b2l_ioctl_common(dev_t dev, u_long cmd, caddr_t data, int is_char)
{
	struct b2l_disk *d = b2l_disk_of(dev);
	struct b2l_ufs_view *v = b2l_view(dev);
	if (!v) return ENXIO;
	int error = 0;
	lck_mtx_lock(&b2l_ufs_disk_lock);
	/* The no-argument SYNCHRONIZECACHE form legitimately passes NULL. */
	if (cmd == DKIOCSYNCHRONIZE || cmd == DKIOCSYNCHRONIZECACHE) {
		error = v->writable ? d->sync() : EROFS;
		lck_mtx_unlock(&b2l_ufs_disk_lock);
		return error;
	}
	if (!data) {
		lck_mtx_unlock(&b2l_ufs_disk_lock);
		return EINVAL;
	}
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = v->sector_size; break;
	case DKIOCGETPHYSICALBLOCKSIZE:
		/* Minimum native I/O granule, not the NAND erase-page geometry. */
		*(uint32_t *)data = d->reader.block_size; break;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = v->size / v->sector_size; break;
	case DKIOCSETBLOCKSIZE:
		if (is_char) error = ENODEV;
		else if (*(uint32_t *)data != 512 && *(uint32_t *)data != d->reader.block_size)
			error = EINVAL;
		else v->sector_size = *(uint32_t *)data;
		break;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = v->writable ? 1 : 0; break;
	case DKIOCISSOLIDSTATE:
		*(uint32_t *)data = 1; break;
	case DKIOCGETBASE:
		*(uint64_t *)data = v->base; break;
	case DKIOCGETFEATURES:
		*(uint32_t *)data = 0; break;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*(uint64_t *)data = b2l_ufs_io_limit(&d->reader) / v->sector_size; break;
	case DKIOCGETMAXBYTECOUNTREAD:
		*(uint64_t *)data = b2l_ufs_io_limit(&d->reader); break;
	case DKIOCGETMAXSEGMENTCOUNTREAD:
		*(uint64_t *)data = 1; break;
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*(uint64_t *)data = v->writable ? b2l_ufs_io_limit(&d->reader) / v->sector_size : 0; break;
	case DKIOCGETMAXBYTECOUNTWRITE:
		*(uint64_t *)data = v->writable ? b2l_ufs_io_limit(&d->reader) : 0; break;
	case DKIOCGETMAXSEGMENTCOUNTWRITE:
		*(uint64_t *)data = v->writable ? 1 : 0; break;
	default:
		/* Unknown controls include all media modification operations. */
		error = ENOTTY; break;
	}
	lck_mtx_unlock(&b2l_ufs_disk_lock);
	return error;
}

static int
b2l_bioctl(dev_t dev, u_long cmd, caddr_t data, __unused int flags,
    __unused struct proc *p)
{
	return b2l_ioctl_common(dev, cmd, data, 0);
}

static int
b2l_cioctl(dev_t dev, u_long cmd, caddr_t data, __unused int flags,
    __unused struct proc *p)
{
	return b2l_ioctl_common(dev, cmd, data, 1);
}

static const struct bdevsw b2l_bdevsw = {
	.d_open = b2l_open, .d_close = b2l_close, .d_strategy = b2l_strategy,
	.d_ioctl = b2l_bioctl, .d_dump = eno_dump, .d_psize = eno_psize,
	.d_type = D_DISK,
};
static const struct cdevsw b2l_cdevsw = {
	.d_open = b2l_open, .d_close = b2l_close, .d_read = b2l_read,
	.d_write = b2l_write, .d_ioctl = b2l_cioctl, .d_stop = eno_stop,
	.d_reset = eno_reset, .d_ttys = NULL, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc, .d_type = D_DISK,
};

static int
b2l_publish(struct b2l_disk *d, unsigned index, uint64_t base, uint64_t size)
{
	struct b2l_ufs_view *v = &d->views[index];
	unsigned unit_minor = b2l_minor(d, index);
	if (index && index == d->aux_cache_index) size = d->aux_cache_size;
	v->base = base; v->size = size; v->sector_size = 512;
	v->writable = index && index == d->root_index;
	if (!index) {
		v->block_node = devfs_make_node(makedev(b2l_block_major, unit_minor), DEVFS_BLOCK,
		    UID_ROOT, GID_OPERATOR, 0400, "%s", d->node);
		v->char_node = devfs_make_node(makedev(b2l_char_major, unit_minor), DEVFS_CHAR,
		    UID_ROOT, GID_OPERATOR, 0400, "r%s", d->node);
	} else {
		v->block_node = devfs_make_node(makedev(b2l_block_major, unit_minor), DEVFS_BLOCK,
		    UID_ROOT, GID_OPERATOR, v->writable ? 0600 : 0400, "%sp%u", d->node, index);
		v->char_node = devfs_make_node(makedev(b2l_char_major, unit_minor), DEVFS_CHAR,
		    UID_ROOT, GID_OPERATOR, v->writable ? 0600 : 0400, "r%sp%u", d->node, index);
	}
	if (!v->block_node || !v->char_node) {
		if (v->block_node) devfs_remove(v->block_node);
		if (v->char_node) devfs_remove(v->char_node);
		memset(v, 0, sizeof(*v));
		return ENOMEM;
	}
	v->ready = 1;
	return 0;
}

/* The root argument names exactly one disk. "b2l-sd" and "b2lsd0pN" put the
 * root on the card and leave every UFS partition read-only; anything else
 * keeps the UFS policy and leaves the whole card read-only. */
static int
b2l_root_on_sd(const char *root_arg)
{
	return !strcmp(root_arg, "b2l-sd") ||
	       !strncmp(root_arg, "b2lsd0p", sizeof("b2lsd0p") - 1);
}

static void
b2l_probe_selected(struct b2l_disk *d)
{
	const struct b2l_gpt_partition *selected = NULL;
	unsigned matches = 0;
	int container = 0;
	d->root_index = 0;
	d->reader.writable_base = d->reader.writable_size = 0;
	char root_arg[64] = { 0 };
	(void)PE_parse_boot_argn("rd", root_arg, sizeof(root_arg));
	root_arg[sizeof(root_arg) - 1] = '\0';
	const int sd = d == &b2l_disks[B2L_DISK_SD];
	if (sd != b2l_root_on_sd(root_arg)) {
		printf("%s: rd=%s keeps the root off this disk; every partition stays read-only\n",
		    d->tag, root_arg[0] ? root_arg : "(none)");
		return;
	}
	const int userdata = !sd && !strcmp(root_arg, "b2l-userdata");
	const char *root_label = sd ? "b2lroot" : userdata ? "USERDATA" : "SYSTEM";
	const int single = sd || userdata;
	/* USERDATA and the card's b2lroot are explicit and never fall back. */
	for (unsigned pass = 0; pass < (single ? 1U : 2U) && !matches; pass++) {
		for (unsigned i = 0; i < d->partitions.partition_count; i++) {
			const struct b2l_gpt_partition *p = &d->partitions.partitions[i];
			if (b2l_gpt_label_equal(p->name, sd ? "b2lroot" :
			    userdata ? "userdata" : (pass ? "super" : "SYSTEM"))) {
				selected = p; matches++;
			}
		}
	}
	if (matches != 1) {
		printf("%s: %s%s probe unavailable (matches=%u)\n",
		    d->tag, root_label, single ? "" : "/super", matches);
		return;
	}
	unsigned char signature[4096];
	size_t done = 0;
	uint64_t base = selected->first_lba * d->reader.block_size;
	uint64_t size = selected->block_count * d->reader.block_size;
	int error = b2l_ufs_read_view(&d->reader, base, size, 0,
	    sizeof(signature), 0, signature, &done);
	if (error || done != sizeof(signature)) {
		printf("%s: partition probe read failed error=%d\n", d->tag, error ? error : EIO);
		return;
	}
	const char *kind = "unrecognized";
	if (signature[1024] == 'H' && (signature[1025] == '+' || signature[1025] == 'X')) {
		kind = "HFS+/HFSX";
		const unsigned char *vh = signature + 1024;
		unsigned version = (unsigned)vh[2] << 8 | vh[3];
		uint32_t block_size = (uint32_t)vh[40] << 24 | (uint32_t)vh[41] << 16 |
		    (uint32_t)vh[42] << 8 | vh[43];
		uint32_t blocks = (uint32_t)vh[44] << 24 | (uint32_t)vh[45] << 16 |
		    (uint32_t)vh[46] << 8 | vh[47];
		uint32_t free_blocks = (uint32_t)vh[48] << 24 | (uint32_t)vh[49] << 16 |
		    (uint32_t)vh[50] << 8 | vh[51];
		if (((vh[1] == '+' && version == 4) || (vh[1] == 'X' && version == 5)) &&
		    block_size >= 512 && !(block_size & (block_size - 1)) && blocks >= 2 &&
		    blocks <= size / block_size && free_blocks <= blocks && d->reader.write) {
			d->root_index = selected->index;
			d->reader.writable_base = base;
			d->reader.writable_size = size;
		} else {
			printf("%s: HFS %s write authorization denied: invalid volume geometry\n",
			    d->tag, root_label);
		}
	} else if (signature[1080] == 0x53 && signature[1081] == 0xef) kind = "ext4-family";
	else {
		unsigned char magic[4];
		error = b2l_ufs_read_view(&d->reader, base, size, 4096, 4, 0, magic, &done);
		if (!error && done == 4 && magic[0] == 0x67 && magic[1] == 0x44 &&
		    magic[2] == 0x6c && magic[3] == 0x61) {
			kind = "Android LP geometry";
			container = 1;
		}
	}
	printf("%s: GPT %s p%u first=%llu blocks=%llu %s signature=%s %s\n", d->tag,
	    selected->name, selected->index, selected->first_lba, selected->block_count,
	    container ? "container" : "partition", kind,
	    !d->root_index ? "read-only" : sd ? "b2lroot read-write authorized" :
	    userdata ? "USERDATA read-write authorized" : "SYSTEM read-write authorized");
}

/* At most one disk holds the selected root; see b2l_probe_selected. The
 * holder is known after the probe, the device only once its node exists. */
static struct b2l_disk *
b2l_root_holder(void)
{
	for (unsigned unit = 0; unit < B2L_DISK_UNITS; unit++) {
		struct b2l_disk *d = &b2l_disks[unit];
		if (d->root_index && d->reader.writable_size) return d;
	}
	return NULL;
}

static int
b2l_root_on_card(void)
{
	return b2l_root_holder() == &b2l_disks[B2L_DISK_SD];
}

static struct b2l_disk *
b2l_root_disk(void)
{
	for (unsigned unit = 0; unit < B2L_DISK_UNITS; unit++) {
		struct b2l_disk *d = &b2l_disks[unit];
		if (d->root_index && d->views[d->root_index].ready &&
		    d->views[d->root_index].writable) return d;
	}
	return NULL;
}

int
b2l_ufs_root_device(dev_t *dev)
{
	if (!dev) return EINVAL;
	int error = ENXIO;
	lck_mtx_lock(&b2l_ufs_disk_lock);
	struct b2l_disk *d = b2l_block_major >= 0 ? b2l_root_disk() : NULL;
	if (d) {
		*dev = makedev(b2l_block_major, b2l_minor(d, d->root_index));
		error = 0;
	}
	lck_mtx_unlock(&b2l_ufs_disk_lock);
	return error;
}

int
b2l_ufs_root_name(dev_t dev, char *name, size_t size)
{
	struct b2l_disk *d = b2l_disk_of(dev);
	unsigned index = (unsigned)minor(dev) & B2L_DISK_MINOR_MASK;
	if (!name || !size || !d || !index || index > B2L_GPT_MAX_ENTRIES) return EINVAL;
	snprintf(name, size, "%sp%u", d->node, index);
	return 0;
}

/* The auxiliary logger has its own exact tail view. It never changes the BSD
 * root/whole-disk write authorization or exposes a writable raw-tail node.
 * SYSTEM, its log tail and the cache file always live on UFS, also when the
 * root is on the card. */
static struct b2l_ufs_reader b2l_aux_log_reader;
static int b2l_aux_log_read(void *context,uint64_t off,void*out,size_t count)
{
 struct b2l_ufs_reader*r=context;size_t done=0;
 if(off>r->writable_size||count>r->writable_size-off)return EINVAL;
 lck_mtx_lock(&b2l_ufs_disk_lock);
 int error=b2l_ufs_read_view(r,r->writable_base,r->writable_size,off,count,0,out,&done);
 lck_mtx_unlock(&b2l_ufs_disk_lock);
 return error?error:(done==count?0:EIO);
}
static int b2l_aux_log_write(void *context,uint64_t off,const void*in,size_t count)
{
 struct b2l_ufs_reader*r=context;size_t done=0;
 lck_mtx_lock(&b2l_ufs_disk_lock);
 int error=b2l_ufs_write_view(r,r->writable_base,r->writable_size,off,count,in,&done);
 lck_mtx_unlock(&b2l_ufs_disk_lock);
 return error?error:(done==count?0:EIO);
}
static int b2l_aux_log_sync(void *context __unused)
{
 lck_mtx_lock(&b2l_ufs_disk_lock);int error=b2l_ufs_transport_sync();
 lck_mtx_unlock(&b2l_ufs_disk_lock);return error;
}
/* With the root on the card there is no USERDATA volume to anchor SYSTEM to;
 * the unique SYSTEM partition and its two HFS headers are checked instead. */
static int b2l_aux_layout(struct b2l_ufs_aux_layout *layout)
{
 struct b2l_disk *d=&b2l_disks[B2L_DISK_UFS];uint64_t capacity;
 if(!d->reader.read)return ENXIO;
 int error=b2l_ufs_capacity(&d->reader,&capacity);
 if(error)return error;
 if(b2l_root_on_card())return b2l_ufs_aux_layout_detached(&d->partitions,d->reader.block_size,capacity,layout);
 return b2l_ufs_aux_layout(&d->partitions,d->root_index,d->reader.block_size,capacity,layout);
}
/* elsewhere: the console is already being written to the card's b2llog. The
 * SYSTEM layout is still checked so that its node keeps hiding the tail. */
static int b2l_start_system_log(int elsewhere)
{
 int enabled=0;
 if(!PE_parse_boot_argn("b2l_system_log",&enabled,sizeof(enabled))||enabled!=1)return 0;
 struct b2l_disk *d=&b2l_disks[B2L_DISK_UFS];
 struct b2l_ufs_aux_layout layout;unsigned char first[512],last[512];size_t done=0;
 int error=b2l_aux_layout(&layout);
 if(!error){
  lck_mtx_lock(&b2l_ufs_disk_lock);
  error=b2l_ufs_read_view(&d->reader,layout.partition_base,layout.hfs_size,1024,sizeof(first),0,first,&done);
  if(!error&&done!=sizeof(first))error=EIO;
  if(!error)error=b2l_ufs_read_view(&d->reader,layout.partition_base,layout.hfs_size,layout.hfs_size-1024,sizeof(last),0,last,&done);
  if(!error&&done!=sizeof(last))error=EIO;
  lck_mtx_unlock(&b2l_ufs_disk_lock);
 }
 if(!error)error=b2l_ufs_aux_hfs(first,last,layout.hfs_size);
 if(error){printf("B2L LOG: SYSTEM auxiliary layout rejected error=%d\n",error);return 0;}
 if(elsewhere){
  d->aux_cache_index=layout.index;d->aux_cache_size=layout.hfs_size;
  printf("B2L LOG: SYSTEM p%u log tail left alone, the console is on the card; HFS cache bytes=%llu\n",layout.index,layout.hfs_size);
  return 0;
 }
 b2l_aux_log_reader=d->reader;
 b2l_aux_log_reader.writable_base=layout.log_base;
 b2l_aux_log_reader.writable_size=layout.log_size;
 const struct b2l_log_sink sink={b2l_aux_log_read,b2l_aux_log_write,b2l_aux_log_sync,&b2l_aux_log_reader,layout.log_size};
 error=b2l_log_start(&sink);
 if(error)printf("B2L LOG: provisioned region rejected error=%d\n",error);
 else {
  d->aux_cache_index=layout.index;d->aux_cache_size=layout.hfs_size;
  printf("B2L LOG: SYSTEM p%u persistent console enabled; HFS cache bytes=%llu; log bytes=%llu\n",layout.index,layout.hfs_size,layout.log_size);
 }
 return !error;
}

/* The console on the card: its own partition b2llog, nothing else on the card
 * (b2l_sd_log.h). The private reader's write window is the whole partition
 * while it is validated and this boot's slot is taken, then exactly that
 * 16 MiB slot. No BSD node of the card becomes writable by this. */
static struct b2l_ufs_reader b2l_sd_log_reader;
static uint8_t b2l_sd_log_scratch[B2L_UFS_MAX_IO_BYTES];
static int b2l_sd_log_sync(void *context __unused)
{
 lck_mtx_lock(&b2l_ufs_disk_lock);int error=b2l_sd_transport_sync();
 lck_mtx_unlock(&b2l_ufs_disk_lock);return error;
}
static int b2l_start_sd_log(void)
{
 int enabled=0,card=1;
 if(!PE_parse_boot_argn("b2l_system_log",&enabled,sizeof(enabled))||enabled!=1)return 0;
 if(PE_parse_boot_argn("b2l_sd_log",&card,sizeof(card))&&card!=1)return 0;
 struct b2l_disk *d=&b2l_disks[B2L_DISK_SD];
 struct b2l_sd_log_layout layout;struct b2l_sd_log_state state;uint64_t capacity;
 if(!d->reader.read||!d->reader.write||b2l_ufs_capacity(&d->reader,&capacity))return 0;
 int error=b2l_sd_log_partition(&d->partitions,d->reader.block_size,capacity,&layout);
 if(error==ENOENT){printf("B2L LOG: the card has no b2llog partition\n");return 0;}
 if(error){printf("B2L LOG: SD b2llog partition rejected error=%d (%s)\n",error,
  error==EEXIST?"more than one":"size, alignment or overlap");return 0;}
 /* Never the extent the root was authorized for. */
 if(d->reader.writable_size&&layout.base<d->reader.writable_base+d->reader.writable_size&&
  d->reader.writable_base<layout.base+layout.size){
  printf("B2L LOG: SD b2llog p%u overlaps the root; refused\n",layout.index);return 0;
 }
 b2l_sd_log_reader=d->reader;
 b2l_sd_log_reader.writable_base=layout.base;b2l_sd_log_reader.writable_size=layout.size;
 struct b2l_log_sink sink={b2l_aux_log_read,b2l_aux_log_write,b2l_sd_log_sync,&b2l_sd_log_reader,layout.size};
 error=b2l_sd_log_open(&sink,b2l_sd_log_scratch,sizeof(b2l_sd_log_scratch),&state);
 if(error){
  b2l_sd_log_reader.writable_base=b2l_sd_log_reader.writable_size=0;
  printf("B2L LOG: SD b2llog p%u rejected error=%d (%s)\n",layout.index,error,
   error==ENOTEMPTY?"holds foreign data, nothing written; zero it to use it":"I/O error, not used");
  return 0;
 }
 b2l_sd_log_reader.writable_base=layout.base+state.slot_offset;
 b2l_sd_log_reader.writable_size=B2L_SD_LOG_SLOT_BYTES;
 sink.region_bytes=B2L_SD_LOG_SLOT_BYTES;
 error=b2l_log_start(&sink);
 if(error){
  b2l_sd_log_reader.writable_base=b2l_sd_log_reader.writable_size=0;
  printf("B2L LOG: SD b2llog p%u slot %u rejected error=%d\n",layout.index,state.slot,error);
  return 0;
 }
 printf("B2L LOG: SD b2llog p%u persistent console enabled; boot %llu slot %u of %u%s; log bytes=%llu\n",
  layout.index,state.boot,state.slot,state.slots,state.formatted?" (blank partition initialized)":"",B2L_SD_LOG_SLOT_BYTES);
 return 1;
}

/* Private cache writer: only the validated, fully allocated data fork of the
 * provisioned cache file. SYSTEM BSD devices stay read-only. */
static struct b2l_ufs_reader b2l_cache_reader;
static struct b2l_hfs b2l_cache_hfs;
static struct b2l_cache_fork b2l_cache_fork;
static void b2l_start_native_cache(void)
{
 int enabled=0;if(!PE_parse_boot_argn("b2l_native_cache",&enabled,sizeof(enabled))||enabled!=1)return;
 struct b2l_disk *d=&b2l_disks[B2L_DISK_UFS],*root=b2l_root_holder();
 struct b2l_ufs_aux_layout layout;
 if(!root||b2l_aux_layout(&layout))return;
 b2l_cache_reader=d->reader;b2l_cache_reader.writable_base=layout.partition_base;b2l_cache_reader.writable_size=layout.hfs_size;
 struct b2l_io disk={b2l_aux_log_read,b2l_aux_log_write,b2l_aux_log_sync,&b2l_cache_reader,layout.hfs_size},sink;
 struct b2l_hfs_file file;
 int error=b2l_hfs_open(&b2l_cache_hfs,&disk);
 if(!error&&b2l_cache_hfs.bytes!=layout.hfs_size)error=EINVAL;
 if(!error)error=b2l_hfs_find(&b2l_cache_hfs,"b2l-cache.bin",&file);
 if(!error)error=b2l_hfs_cache_view(&b2l_cache_hfs,&file,&b2l_cache_fork,&sink);
 uint8_t vh[512],id[12];size_t done=0;
 /* The cache is keyed to the root volume, whichever disk holds it. */
 if(!error){lck_mtx_lock(&b2l_ufs_disk_lock);
  error=b2l_ufs_read_view(&root->reader,root->reader.writable_base,root->reader.writable_size,1024,sizeof(vh),0,vh,&done);
  lck_mtx_unlock(&b2l_ufs_disk_lock);if(!error&&done!=sizeof(vh))error=EIO;
 }
 if(error){printf("B2L NCACHE: provisioned file unavailable error=%d; emulation retained\n",error);return;}
 memcpy(id,vh+104,8);memcpy(id+8,vh+16,4);
 b2l_native_cache_storage(&sink,id);
 printf("B2L NCACHE: bounded SYSTEM file storage ready (%llu MiB); log tail unchanged\n",file.data.size/(1024*1024));
}

/* Test-plan capture region: raw USERDATA space after the HFS volume, never
 * inside it (b2l_plan.h). The volume's own header bounds it on every boot, so
 * a grown volume makes the region move or disappear rather than overlap.
 * UFS USERDATA only: a root on the card has no capture region. */
static struct b2l_ufs_reader b2l_capture_reader;
static int b2l_capture_ready;
static void b2l_start_capture(void)
{
 struct b2l_disk *d=&b2l_disks[B2L_DISK_UFS];
 const struct b2l_gpt_partition *user=NULL;
 for(unsigned i=0;i<d->partitions.partition_count;i++)
  if(d->partitions.partitions[i].index==d->root_index)user=&d->partitions.partitions[i];
 if(!d->root_index||!user||!b2l_gpt_label_equal(user->name,"userdata"))return;
 uint64_t bs=d->reader.block_size,base=user->first_lba*bs,size=user->block_count*bs;
 unsigned char vh[512];size_t done=0;
 lck_mtx_lock(&b2l_ufs_disk_lock);
 int error=b2l_ufs_read_view(&d->reader,base,size,1024,sizeof(vh),0,vh,&done);
 lck_mtx_unlock(&b2l_ufs_disk_lock);
 if(error||done!=sizeof(vh)||vh[0]!='H'||(vh[1]!='+'&&vh[1]!='X')){printf("B2L CAPTURE: USERDATA volume header unreadable\n");return;}
 uint64_t hfs=(uint64_t)((uint32_t)vh[40]<<24|(uint32_t)vh[41]<<16|(uint32_t)vh[42]<<8|vh[43])*
  ((uint32_t)vh[44]<<24|(uint32_t)vh[45]<<16|(uint32_t)vh[46]<<8|vh[47]);
 uint64_t off=b2l_capture_offset(hfs,size);
 if(!off||hfs>size){printf("B2L CAPTURE: no room after the %llu-byte volume\n",hfs);return;}
 b2l_capture_reader=d->reader;
 b2l_capture_reader.writable_base=base+off;b2l_capture_reader.writable_size=B2L_CAP_BYTES;
 b2l_capture_ready=1;
 printf("B2L CAPTURE: USERDATA +%llu, %llu MiB after a %llu-byte volume\n",off,B2L_CAP_BYTES>>20,hfs);
}
/* 1 MiB at a time so HFS I/O on the same disk is not held off for a whole frame. */
int b2l_capture_io(int write,uint64_t off,void *buf,size_t count)
{
 if(!b2l_capture_ready)return ENXIO;
 if(off>B2L_CAP_BYTES||count>B2L_CAP_BYTES-off)return EINVAL;
 for(size_t at=0;at<count;){
  size_t n=count-at<(1u<<20)?count-at:(1u<<20);
  int error=write?b2l_aux_log_write(&b2l_capture_reader,off+at,(const char*)buf+at,n):
   b2l_aux_log_read(&b2l_capture_reader,off+at,(char*)buf+at,n);
  if(error)return error;
  at+=n;
 }
 return 0;
}
int b2l_capture_sync(void){return b2l_capture_ready?b2l_aux_log_sync(NULL):ENXIO;}

/*
 * Opt-in batched reads (boot argument b2l_ufs_read_batch=1; it has to be on
 * the loader's command line, a test plan is read from this disk). Without it
 * every read stays one block per command. With it, the start of each
 * partition is read both ways until one populated region agrees; only then
 * are whole-block reads sent as up to 64 KiB commands. Any difference or
 * read error leaves batching off for the boot. Called with the disk lock, for UFS only.
 */
static void
b2l_enable_read_batch(struct b2l_disk *d)
{
	int enabled = 0;
	if (!PE_parse_boot_argn("b2l_ufs_read_batch", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
	uint32_t blocks = B2L_UFS_MAX_IO_BYTES / d->reader.block_size;
	unsigned tried = 0;
	int error = EAGAIN;
	for (unsigned i = 0; i < d->partitions.partition_count && tried < 24 && error == EAGAIN; i++) {
		const struct b2l_gpt_partition *p = &d->partitions.partitions[i];
		if (p->block_count < blocks) continue;
		tried++;
		error = b2l_ufs_read_batch_check(&d->reader, p->first_lba, blocks, b2l_batch_probe);
		if (error != EAGAIN) {
			printf("B2L UFS: batched read check p%u blocks=%u error=%d\n", p->index, blocks, error);
		}
	}
	if (!error) {
		d->reader.read_batch_bytes = B2L_UFS_MAX_IO_BYTES;
	}
	printf("B2L UFS: batched reads %s (regions tried=%u, result=%d)\n", error ? "off" : "on, 64 KiB", tried, error);
}

/* Whole-disk node, GPT and root probe for one transport that is already up. */
static int
b2l_disk_start(struct b2l_disk *d, uint64_t block_count, uint32_t block_size)
{
	uint64_t capacity;
	int error;
	d->reader.block_count = block_count;
	d->reader.block_size = block_size;
	if ((error = b2l_ufs_capacity(&d->reader, &capacity))) {
		printf("%s: invalid geometry error=%d\n", d->tag, error);
		d->reader.read = NULL; return error;
	}
	printf("%s: geometry blocks=%llu block-size=%u; read-only\n",
	    d->tag, block_count, block_size);
	if (b2l_block_major < 0) {
		b2l_block_major = bdevsw_add(-1, &b2l_bdevsw);
		if (b2l_block_major < 0) {
			printf("%s: no block device slot\n", d->tag);
			d->reader.read = NULL; return ENXIO;
		}
		b2l_char_major = cdevsw_add_with_bdev(-1, &b2l_cdevsw, b2l_block_major);
		if (b2l_char_major < 0) {
			bdevsw_remove(b2l_block_major, &b2l_bdevsw);
			b2l_block_major = -1;
			printf("%s: no character device slot\n", d->tag);
			d->reader.read = NULL; return ENXIO;
		}
	}
	if ((error = b2l_publish(d, 0, 0, capacity))) {
		/* The switch entries stay: the other disk may already use them. */
		printf("%s: device node failed error=%d\n", d->tag, error);
		d->reader.read = NULL; return error;
	}
	printf("%s: /dev/%s and /dev/r%s ready (read-only)\n", d->tag, d->node, d->node);
	lck_mtx_lock(&b2l_ufs_disk_lock);
	error = b2l_gpt_read(&d->reader, &d->partitions);
	lck_mtx_unlock(&b2l_ufs_disk_lock);
	if (error) {
		printf("%s: GPT validation failed error=%d; no partition nodes\n", d->tag, error);
		d->partitions.partition_count = 0;
		return error;
	}
	printf("%s: primary+backup GPT CRC verified entries=%u partitions=%u\n",
	    d->tag, d->partitions.entry_count, d->partitions.partition_count);
	lck_mtx_lock(&b2l_ufs_disk_lock);
	if (d == &b2l_disks[B2L_DISK_UFS]) {
		b2l_enable_read_batch(d);
	}
	b2l_probe_selected(d);
	lck_mtx_unlock(&b2l_ufs_disk_lock);
	return 0;
}

static void
b2l_disk_partitions(struct b2l_disk *d)
{
	for (unsigned i = 0; i < d->partitions.partition_count; i++) {
		const struct b2l_gpt_partition *p = &d->partitions.partitions[i];
		int error = b2l_publish(d, p->index, p->first_lba * d->reader.block_size,
		    p->block_count * d->reader.block_size);
		if (error) printf("%s: partition node p%u failed error=%d\n", d->tag, p->index, error);
	}
}

/* flashboot (iokit/Kernel/arm/B2LFlash.cpp): the card's partition table as
 * read at start, raw reads of the card, and writes that are confined, here
 * and independently of the caller's own checks, to the one partition whose
 * name is exactly BOOT. Never the root, the log, the arguments, a partition
 * table, or anything on UFS. */
static const struct b2l_gpt_partition *
b2l_sd_boot_partition(const struct b2l_disk *d)
{
	const struct b2l_gpt_partition *boot = NULL;
	for (unsigned i = 0; i < d->partitions.partition_count; i++) {
		const struct b2l_gpt_partition *p = &d->partitions.partitions[i];
		if (strcmp(p->name, "BOOT")) continue;
		if (boot) return NULL;
		boot = p;
	}
	return boot;
}

int
b2l_sd_flash_blocks(uint64_t *blocks)
{
	struct b2l_disk *d = &b2l_disks[B2L_DISK_SD];
	uint64_t capacity;
	if (!blocks || !d->reader.read || d->reader.block_size != 512 || b2l_ufs_capacity(&d->reader, &capacity)) return ENXIO;
	*blocks = capacity / 512;
	return 0;
}

int
b2l_sd_flash_partition(unsigned i, uint64_t *first_lba, uint64_t *blocks, unsigned *index, char *name, size_t cap)
{
	struct b2l_disk *d = &b2l_disks[B2L_DISK_SD];
	if (!d->reader.read || !first_lba || !blocks || !index || !name || !cap) return ENXIO;
	if (i >= d->partitions.partition_count) return ENOENT;
	const struct b2l_gpt_partition *p = &d->partitions.partitions[i];
	*first_lba = p->first_lba; *blocks = p->block_count; *index = p->index;
	strlcpy(name, p->name, cap);
	return 0;
}

int
b2l_sd_flash_read(uint64_t lba, uint32_t blocks, void *out)
{
	struct b2l_disk *d = &b2l_disks[B2L_DISK_SD];
	if (!d->reader.read) return ENXIO;
	lck_mtx_lock(&b2l_ufs_disk_lock);
	int error = b2l_sd_transport_read(lba, blocks, out);
	lck_mtx_unlock(&b2l_ufs_disk_lock);
	return error;
}

int
b2l_sd_flash_write(uint64_t lba, uint32_t blocks, const void *in)
{
	struct b2l_disk *d = &b2l_disks[B2L_DISK_SD];
	uint64_t capacity;
	if (!d->reader.read || d->reader.block_size != 512 || b2l_ufs_capacity(&d->reader, &capacity)) return ENXIO;
	const struct b2l_gpt_partition *boot = b2l_sd_boot_partition(d);
	int inside = boot && blocks && lba >= boot->first_lba && blocks <= boot->block_count &&
	    lba - boot->first_lba <= boot->block_count - blocks &&
	    boot->first_lba >= 34 && boot->block_count <= capacity / 512 && boot->first_lba <= capacity / 512 - boot->block_count;
	/* Not the extent the root may write, and no other partition's blocks. */
	if (inside && d->reader.writable_size && lba * 512 < d->reader.writable_base + d->reader.writable_size &&
	    d->reader.writable_base < (lba + blocks) * 512) inside = 0;
	for (unsigned i = 0; inside && i < d->partitions.partition_count; i++) {
		const struct b2l_gpt_partition *p = &d->partitions.partitions[i];
		if (p != boot && p->first_lba < lba + blocks && lba < p->first_lba + p->block_count) inside = 0;
	}
	if (!inside) {
		printf("B2L FLASH: write lba=%llu blocks=%u is not inside the card's one BOOT partition; refused\n", lba, blocks);
		return EPERM;
	}
	lck_mtx_lock(&b2l_ufs_disk_lock);
	int error = b2l_sd_transport_write(lba, blocks, in);
	lck_mtx_unlock(&b2l_ufs_disk_lock);
	return error;
}

int
b2l_sd_flash_sync(void)
{
	if (!b2l_disks[B2L_DISK_SD].reader.read) return ENXIO;
	lck_mtx_lock(&b2l_ufs_disk_lock);
	int error = b2l_sd_transport_sync();
	lck_mtx_unlock(&b2l_ufs_disk_lock);
	return error;
}

static uint64_t
b2l_sd_ms(uint64_t ticks)
{
	return b2l_sd_us(ticks) / 1000;
}

/* One line on what the card did since the last one: per kind, transfers, KiB,
 * ms spent waiting for the disk and ms in the transfer. waits= is how often
 * the transport put a thread to sleep or polled again. */
static void
b2l_sd_report(void)
{
	static struct b2l_ra_stats last;
	static uint64_t last_waits;
	struct b2l_ra_stats s;
	unsigned deepest;
	uint64_t longest;
	if (!b2l_ra_delta(&b2l_sd_queue, &last, &s, &deepest, &longest)) return;
	uint64_t waits = b2l_sd_transport_waits();
	const struct b2l_ra_count *r = &s.kind[B2L_RA_DEMAND], *a = &s.kind[B2L_RA_AHEAD], *w = &s.kind[B2L_RA_WRITE];
	b2l_diag_record("B2L SD PERF: ms=%llu read=%llu/%lluK wait=%llu busy=%llu max=%llu ahead=%llu/%lluK wait=%llu busy=%llu write=%llu/%lluK wait=%llu busy=%llu sizes=%llu/%llu/%llu/%llu deep=%u full=%llu held=%llu waits=%llu\n",
	    b2l_early_ms(), r->ops, r->bytes >> 10, b2l_sd_ms(r->wait), b2l_sd_ms(r->busy), b2l_sd_ms(longest),
	    a->ops, a->bytes >> 10, b2l_sd_ms(a->wait), b2l_sd_ms(a->busy),
	    w->ops, w->bytes >> 10, b2l_sd_ms(w->wait), b2l_sd_ms(w->busy),
	    s.size[0], s.size[1], s.size[2], s.size[3], deepest, s.full, s.held, waits - last_waits);
	last_waits = waits;
}

/* Does the queued reads and, in between, reports: every 2 s while the system
 * starts, every 10 s until ten minutes, then once a minute. */
static void
b2l_sd_worker(__unused void *arg, __unused wait_result_t result)
{
	uint64_t reported = 0;
	for (;;) {
		struct buf *bp = b2l_ra_next(&b2l_sd_queue, 2);
		if (bp) b2l_strategy_now(bp, 1);
		uint64_t now = b2l_sd_ms(mach_absolute_time());
		if (now - reported >= (now < 180000 ? 2000 : now < 600000 ? 10000 : 60000)) {
			reported = now;
			b2l_sd_report();
		}
	}
}

/* Boot argument b2l_sd_async=0: every read in its caller, as before; the
 * thread then only reports. */
static void
b2l_sd_worker_start(void)
{
	thread_t thread;
	int on = 1;
	(void)PE_parse_boot_argn("b2l_sd_async", &on, sizeof(on));
	if (kernel_thread_start(b2l_sd_worker, NULL, &thread) != KERN_SUCCESS) {
		printf("B2L SD: no read-ahead thread; reads stay in their callers\n");
		return;
	}
	thread_deallocate(thread);
	lck_mtx_lock(&b2l_sd_queue_lock);
	b2l_sd_queue.enabled = on != 0;
	lck_mtx_unlock(&b2l_sd_queue_lock);
	printf("B2L SD: read-ahead %s\n", on ? "in the background" : "in its caller (b2l_sd_async=0)");
}

/* Three minutes of trace, then its text at about 10 KB/s: the log keeps up,
 * and the system has started by then. */
#define B2L_SD_TRACE_ENTRIES 100000U
#define B2L_SD_TRACE_MS 180000U
extern void IOSleep(unsigned int milliseconds);
extern kern_return_t thread_terminate(thread_t);
static void
b2l_sd_trace_worker(__unused void *arg, __unused wait_result_t result)
{
	static char line[1000];
	unsigned at = 0;
	size_t n;
	while (b2l_sd_ms(mach_absolute_time()) < B2L_SD_TRACE_MS) IOSleep(1000);
	lck_mtx_lock(&b2l_ufs_disk_lock);
	b2l_sd_trace.open = 0;
	lck_mtx_unlock(&b2l_ufs_disk_lock);
	b2l_diag_record("B2L SD TRACE begin: entries=%u lost=%u until_ms=%u\n", b2l_sd_trace.count, b2l_sd_trace.lost, B2L_SD_TRACE_MS);
	while ((n = b2l_sd_trace_line(&b2l_sd_trace, &at, line, sizeof(line)))) {
		b2l_log_append_bytes(line, n);
		IOSleep(100);
	}
	b2l_diag_record("B2L SD TRACE end: entries=%u\n", at);
	kfree_data(b2l_sd_trace.entry, B2L_SD_TRACE_ENTRIES * sizeof(struct b2l_sd_trace_entry));
	b2l_sd_trace.entry = NULL;
	thread_terminate(current_thread());
}

/* Boot argument b2l_sd_trace=1. Off otherwise: its text was two thirds of a boot's log. */
static void
b2l_sd_trace_start(void)
{
	thread_t thread;
	int on = 0;
	(void)PE_parse_boot_argn("b2l_sd_trace", &on, sizeof(on));
	if (!on) return;
	b2l_sd_trace.entry = kalloc_data(B2L_SD_TRACE_ENTRIES * sizeof(struct b2l_sd_trace_entry), Z_WAITOK | Z_ZERO);
	if (!b2l_sd_trace.entry) return;
	b2l_sd_trace.capacity = B2L_SD_TRACE_ENTRIES;
	if (kernel_thread_start(b2l_sd_trace_worker, NULL, &thread) != KERN_SUCCESS) return;
	thread_deallocate(thread);
	lck_mtx_lock(&b2l_ufs_disk_lock);
	b2l_sd_trace.open = 1;
	lck_mtx_unlock(&b2l_ufs_disk_lock);
}

/* The least the system reads around a missing page. XNU's 32 KiB suit
 * internal storage; a command to the card costs about 0.45 ms before any data
 * comes, as much as 45 KiB take on the bus. From there XNU goes up to 512 KiB
 * by itself for files whose extra pages get used. Boot argument
 * b2l_pagein_kb=N: 16 to 512, 32 as XNU has it. */
#define B2L_PAGEIN_KB 128U
extern unsigned int preheat_min_bytes, preheat_max_bytes;
static unsigned
b2l_pagein_bytes(unsigned kb, unsigned page, unsigned most)
{
	unsigned bytes = kb * 1024;
	if (kb < 16 || kb > 512 || bytes > most || bytes < page || bytes % page) return 0;
	return bytes;
}

static void
b2l_pagein_size(void)
{
	unsigned kb = B2L_PAGEIN_KB, before = preheat_min_bytes;
	(void)PE_parse_boot_argn("b2l_pagein_kb", &kb, sizeof(kb));
	unsigned bytes = b2l_pagein_bytes(kb, PAGE_SIZE, preheat_max_bytes);
	if (bytes) preheat_min_bytes = bytes;
	printf("B2L SD: page-ins read %u KiB at least (was %u, at most %u)%s\n", preheat_min_bytes / 1024,
	    before / 1024, preheat_max_bytes / 1024, bytes ? "" : "; b2l_pagein_kb refused");
}

void
b2l_ufs_disk_init(void)
{
	struct b2l_disk *ufs = &b2l_disks[B2L_DISK_UFS], *sd = &b2l_disks[B2L_DISK_SD];
	struct b2l_ufs_geometry geometry;
	struct b2l_sd_geometry card;
	int ufs_ready = 0, sd_ready = 0;
	b2l_diag_record("B2L TIME: storage begins ms=%llu\n", b2l_early_ms());
	int error = b2l_ufs_transport_init(&geometry);
	if (error) {
		printf("B2L UFS: transport unavailable error=%d; root search unchanged\n", error);
	} else {
		ufs->reader.read = b2l_ufs_transport_read;
		ufs->reader.scratch = b2l_read_scratch[B2L_DISK_UFS];
		ufs->reader.write = b2l_ufs_transport_write;
		ufs->sync = b2l_ufs_transport_sync;
		ufs_ready = !b2l_disk_start(ufs, geometry.block_count, geometry.block_size);
	}
	/* ENOENT: the loader handed no card over. Nothing to say, nothing changes. */
	b2l_diag_record("B2L TIME: UFS done, card begins ms=%llu\n", b2l_early_ms());
	error = b2l_sd_transport_init(&card);
	if (error) {
		if (error != ENOENT) printf("B2L SD: transport unavailable error=%d; card ignored\n", error);
	} else {
		sd->reader.read = b2l_sd_transport_read;
		sd->reader.scratch = b2l_read_scratch[B2L_DISK_SD];
		sd->reader.write = b2l_sd_transport_write;
		sd->reader.read_batch_bytes = B2L_SD_MAX_TRANSFER_BYTES;
		sd->reader.max_io_bytes = B2L_SD_MAX_TRANSFER_BYTES;
		sd->sync = b2l_sd_transport_sync;
		sd_ready = !b2l_disk_start(sd, card.block_count, card.block_size);
		if (sd_ready) {
			b2l_sd_worker_start();
			b2l_sd_trace_start();
			/* Only with the root on the card: UFS keeps XNU's. */
			if (b2l_root_on_card()) b2l_pagein_size();
		}
	}
	b2l_diag_record("B2L TIME: card done ms=%llu\n", b2l_early_ms());
	/* One console log a boot. With the root on the card it goes to the card's
	 * b2llog when that is usable; a UFS root keeps the SYSTEM tail. Either
	 * falls back to the other. */
	int card_first = sd_ready && b2l_root_on_card();
	int log_on_card = card_first && b2l_start_sd_log();
	int log_started = log_on_card;
	if (ufs_ready) {
		log_started |= b2l_start_system_log(log_on_card);
		b2l_start_native_cache();
		b2l_start_capture();
		if (b2l_capture_ready) {
			b2l_plan_start();
		}
		b2l_disk_partitions(ufs);
		printf("B2L UFS: native BSD devices ready; only the selected validated HFS partition can be a writable root\n");
	}
	if (sd_ready && !card_first && !log_started) {
		(void)b2l_start_sd_log();
	}
	if (sd_ready) {
		b2l_disk_partitions(sd);
		printf("B2L SD: native BSD devices ready; only a validated HFS b2lroot partition can be a writable root\n");
	}
	b2l_diag_record("B2L TIME: storage ready ms=%llu\n", b2l_early_ms());
}
