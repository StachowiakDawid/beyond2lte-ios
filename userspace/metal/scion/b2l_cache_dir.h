/* SPDX-License-Identifier: BSD-2-Clause
 * Where a process keeps the shaders compiled for the Mali, beyond2lte.
 *
 * iOS's dirs_cleaner empties /private/var/tmp at every boot, so what is there
 * never outlives one. mobile's cache is in its Library/Caches. Every other user
 * (iconservicesagent runs as _iconservices, whose home is /var/empty) has a
 * directory of its own in one that mobile's processes keep for all, writable by
 * everybody and sticky, like /tmp. That one is in Library: Library/Caches is
 * 0700, so nobody else gets through it. backboardd is mobile's and draws
 * first, so it is there in time; if not, or if a sandbox forbids it, the user
 * gets one in the temporary directory. */
#ifndef B2L_CACHE_DIR_H
#define B2L_CACHE_DIR_H
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

/* a directory of this user's own, not a link and not somebody else's */
static bool
b2l_own_dir(const char *dir, uid_t uid)
{
	struct stat st;

	if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
		return false;
	}
	return lstat(dir, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == uid && access(dir, W_OK) == 0;
}

static bool
b2l_cache_dir(const char *library, const char *temporary, const char *name, uid_t uid, uid_t owner, char *dir, size_t size)
{
	char all[128];

	snprintf(all, sizeof(all), "%s/%s-users", library, name);
	if (uid == owner) {
		struct stat st;

		if ((mkdir(all, 0700) == 0 || errno == EEXIST) && lstat(all, &st) == 0 && S_ISDIR(st.st_mode) &&
		    st.st_uid == uid && (st.st_mode & 07777) != 01777) {
			(void)chmod(all, 01777);   /* mkdir's mode is cut by the umask */
		}
		snprintf(dir, size, "%s/Caches/%s", library, name);
		if (b2l_own_dir(dir, uid)) {
			return true;
		}
	} else {
		snprintf(dir, size, "%s/%u", all, (unsigned)uid);
		if (b2l_own_dir(dir, uid)) {
			return true;
		}
	}
	snprintf(dir, size, "%s/%s-%u", temporary, name, (unsigned)uid);
	return b2l_own_dir(dir, uid);
}
#endif
