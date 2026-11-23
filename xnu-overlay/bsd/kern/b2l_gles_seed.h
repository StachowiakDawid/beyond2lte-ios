/* SPDX-License-Identifier: BSD-2-Clause
 * The GLES compositor library for backboardd (docs/gpu-compositor.md).
 * Included by b2l_userspace_seed.h after the translator's library.
 *
 * Where the library comes from, first match:
 *   - this kernel carries it (scripts/build-gles.py --payload wrote
 *     b2l_gles_payload.h into the tree): it is published under a name that
 *     includes its hash, like the translator's;
 *   - the root has /usr/local/lib/libb2l-gles.dylib, put there by
 *     scripts/prepare-ios-root.py --gles-library: owned by root, not writable
 *     by anyone else, a regular file.
 * Either way backboardd gets it only with boot argument b2l_gles=1, and only
 * the first backboardd of a boot does unless b2l_gles_retry=1: if the GLES
 * path takes the window server down, the restarted one runs as before.
 */
#ifndef B2L_GLES_SEED_H
#define B2L_GLES_SEED_H

#if __has_include("b2l_gles_payload.h")
#include "b2l_gles_payload.h"   /* B2L_GLES_LIBRARY, B2L_GLES_STAGING, b2l_gles_library[] */
#define B2L_GLES_HAS_PAYLOAD 1
#else
#define B2L_GLES_HAS_PAYLOAD 0
#endif
#define B2L_GLES_ROOT_LIBRARY   "/usr/local/lib/libb2l-gles.dylib"
#define B2L_GLES_PAYLOAD_LIMIT  (48u * 1024 * 1024)
#ifndef B2L_GLES_WRITE_CHUNK    /* the host test uses small ones */
#define B2L_GLES_WRITE_CHUNK    (1024u * 1024)
#define B2L_GLES_READ_CHUNK     (64u * 1024)
#endif

/*
 * The translator's writer goes 4 KiB at a time, each write synchronous, and
 * stops at 4 MiB. This library is several times that, so it is written in
 * 1 MiB pieces and synced once. The rules are the same: an existing file is
 * extended only if what is there is a prefix of the payload, and nothing
 * counts as written until all of it has been read back and compared.
 */
static int
b2l_gles_sync_payload(vnode_t vp, const unsigned char *data, size_t bytes, bool writing,
    unsigned char *scratch, vfs_context_t ctx)
{
	struct vnode_attr va;

	if (!bytes || bytes > B2L_GLES_PAYLOAD_LIMIT || !root_type(vp, VREG)) {
		return EINVAL;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_uid);
	VATTR_WANTED(&va, va_mode);
	VATTR_WANTED(&va, va_nlink);
	VATTR_WANTED(&va, va_data_size);
	int error = vnode_getattr(vp, &va, ctx);
	if (error) {
		return error;
	}
	if (!VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode) ||
	    !VATTR_IS_SUPPORTED(&va, va_nlink) || !VATTR_IS_SUPPORTED(&va, va_data_size) ||
	    va.va_uid || (va.va_mode & 0777) != 0755 || va.va_nlink < 1 || va.va_nlink > (writing ? 1 : 2) ||
	    va.va_data_size < 0 || (uint64_t)va.va_data_size > bytes ||
	    (!writing && (uint64_t)va.va_data_size != bytes)) {
		return EINVAL;
	}
	size_t size = (size_t)va.va_data_size;
	for (size_t offset = 0; offset < size;) {
		size_t n = size - offset;
		int resid = 0;

		if (n > B2L_GLES_READ_CHUNK) {
			n = B2L_GLES_READ_CHUNK;
		}
		error = vn_rdwr(UIO_READ, vp, (caddr_t)scratch, (int)n, (off_t)offset, UIO_SYSSPACE, 0,
		    kauth_cred_get(), &resid, current_proc());
		if (error || resid || memcmp(data + offset, scratch, n)) {
			return error ? error : EIO;
		}
		offset += n;
	}
	if (!writing) {
		return 0;
	}
	for (size_t offset = size; offset < bytes;) {
		size_t n = bytes - offset;
		int resid = 0;

		if (n > B2L_GLES_WRITE_CHUNK) {
			n = B2L_GLES_WRITE_CHUNK;
		}
		error = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)(data + offset), (int)n, (off_t)offset,
		    UIO_SYSSPACE, 0, kauth_cred_get(), &resid, current_proc());
		if (error || resid) {
			return error ? error : EIO;
		}
		offset += n;
	}
	error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
	if (error) {
		return error;
	}
	return b2l_gles_sync_payload(vp, data, bytes, false, scratch, ctx);
}

#if !defined(B2L_GLES_SEED_TEST)
static int b2l_gles_ready;      /* 1: published from this kernel; 2: found in the root */
static int32_t b2l_gles_given;  /* backboardd starts that got it */
#if B2L_GLES_HAS_PAYLOAD
static const char b2l_gles_setting[] = "DYLD_INSERT_LIBRARIES=" B2L_GPU_UI_LIBRARY ":" B2L_GLES_LIBRARY;
#else
static const char b2l_gles_setting[] = "DYLD_INSERT_LIBRARIES=" B2L_GPU_UI_LIBRARY ":" B2L_GLES_ROOT_LIBRARY;
#endif

#if B2L_GLES_HAS_PAYLOAD
/* As b2l_apps_publish(): a complete, verified file is linked into place. */
static int
b2l_gles_publish_payload(vfs_context_t ctx)
{
	unsigned char *scratch = (unsigned char *)kalloc_data(B2L_GLES_READ_CHUNK, Z_WAITOK);
	vnode_t vp = NULL;

	if (scratch == NULL) {
		return ENOMEM;
	}
	int error = vnode_lookup(B2L_GLES_LIBRARY, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
	if (!error) {
		error = b2l_gles_sync_payload(vp, b2l_gles_library, sizeof(b2l_gles_library), false, scratch, ctx);
		vnode_put(vp);
		goto out;
	}
	if (error != ENOENT) {
		goto out;
	}
	error = vnode_open(B2L_GLES_STAGING, FREAD | FWRITE | O_CREAT, 0755, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);
	if (error) {
		goto out;
	}
	error = b2l_gles_sync_payload(vp, b2l_gles_library, sizeof(b2l_gles_library), true, scratch, ctx);
	if (!error) {
		struct nameidata nd;

		NDINIT(&nd, CREATE, OP_LINK, LOCKPARENT, UIO_SYSSPACE, CAST_USER_ADDR_T(B2L_GLES_LIBRARY), ctx);
		nd.ni_flag |= NAMEI_NOFOLLOW_ANY;
		error = namei(&nd);
		if (!error) {
			if (nd.ni_vp) {
				error = EEXIST;
			} else if (!root_type(nd.ni_dvp, VDIR)) {
				error = EXDEV;
			} else {
				error = VNOP_LINK(vp, nd.ni_dvp, &nd.ni_cnd, ctx);
				if (!error) {
					error = VNOP_FSYNC(nd.ni_dvp, MNT_WAIT, ctx);
				}
			}
			lookup_done(&nd);
		}
	}
	int close_error = vnode_close(vp, FREAD | FWRITE, ctx);
	error = error ? error : close_error;
out:
	kfree_data(scratch, B2L_GLES_READ_CHUNK);
	return error;
}
#endif

/* A library somebody put in the root: root's own regular file, or nothing. */
static int
b2l_gles_root_library(vfs_context_t ctx)
{
	struct vnode_attr va;
	vnode_t vp = NULL;
	int error = vnode_lookup(B2L_GLES_ROOT_LIBRARY, VNODE_LOOKUP_NOFOLLOW_ANY, &vp, ctx);

	if (error) {
		return error;
	}
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_uid);
	VATTR_WANTED(&va, va_mode);
	error = root_type(vp, VREG) ? vnode_getattr(vp, &va, ctx) : EFTYPE;
	if (!error && (!VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode) ||
	    va.va_uid || (va.va_mode & 0022))) {
		error = EPERM;
	}
	vnode_put(vp);
	return error;
}

/* Called once the translator's library is in place. Failing here costs only
 * the GLES path. */
static void
b2l_gles_publish(vfs_context_t ctx)
{
	int error;

#if B2L_GLES_HAS_PAYLOAD
	error = b2l_gles_publish_payload(ctx);
	if (!error) {
		error = VFS_SYNC(vnode_mount(rootvnode), MNT_WAIT, ctx);
	}
	if (!error) {
		b2l_gles_ready = 1;
	}
	printf("B2L GLES: library publication error=%d bytes=%lu\n", error, (unsigned long)sizeof(b2l_gles_library));
#else
	error = b2l_gles_root_library(ctx);
	if (!error) {
		b2l_gles_ready = 2;
	}
	printf("B2L GLES: no library in this kernel; root copy error=%d\n", error);
#endif
}

/* The DYLD_INSERT_LIBRARIES setting for a backboardd about to start, or NULL
 * for the translator's own. Read at each start, so a test plan can set the
 * arguments. */
const char *
b2l_gles_exec_setting(void)
{
	uint32_t enabled = 0, retry = 0;

	PE_parse_boot_argn("b2l_gles", &enabled, sizeof(enabled));
	if (enabled != 1 || !b2l_gles_ready) {
		return NULL;
	}
	PE_parse_boot_argn("b2l_gles_retry", &retry, sizeof(retry));
	int32_t before = OSIncrementAtomic(&b2l_gles_given);
	if (before > 0 && retry != 1) {
		if (before == 1) {
			printf("B2L GLES: backboardd started again, library not offered a second time\n");
		}
		return NULL;
	}
	printf("B2L GLES: library offered to backboardd, start %d, source %d\n", before + 1, b2l_gles_ready);
	return b2l_gles_setting;
}
#endif /* !B2L_GLES_SEED_TEST */

#endif /* B2L_GLES_SEED_H */
