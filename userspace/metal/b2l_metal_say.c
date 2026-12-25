/* SPDX-License-Identifier: BSD-2-Clause
 * Where ios-b1lte's Metal driver logs (docs/gpu-metal.md).
 *
 * Its plug-in, Scion's device and its Mesa patches write their lines to a
 * sysctl of their kernel, kern.hakios.say, and read a few counters beside it.
 * Our kernel has none of them. This file is linked into each of the three
 * images (libhakiosair, libhakiosmetal, the plug-in) with hidden visibility,
 * so their own calls to sysctlbyname() bind here and no other image's do:
 *   - kern.hakios.say goes to the kernel's log through the B2LMali
 *     buffer-object client's log call, which does not start the GPU;
 *   - kern.hakios.say_kept is the same with an allowance of its own, for what
 *     must not go unsaid after the ordinary lines have used up theirs;
 *   - any other kern.hakios.* name does not exist (ENOENT), as before;
 *   - everything else is the system's sysctlbyname().
 * At most B2L_SAY_LINES lines a process and image: the driver can dump whole
 * shaders this way. Off the phone (no B2LMali) lines are dropped, or written
 * to standard error when B2L_METAL_SAY=stderr.
 */
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>

#include "b2l_mali_uapi.h"

typedef mach_port_t io_object_t, io_service_t, io_connect_t;
extern const mach_port_t kIOMainPortDefault;
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t task, uint32_t type, io_connect_t *connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallMethod(io_connect_t c, uint32_t selector, const uint64_t *in, uint32_t in_count,
    const void *struct_in, size_t struct_in_size, uint64_t *out, uint32_t *out_count, void *struct_out, size_t *struct_out_size);

#ifdef B2L_TRACE_PROG            /* scripts/build-metal.py --trace: every draw of one process */
#define B2L_SAY_LINES   6000u
#else
#define B2L_SAY_LINES   400u
#endif
#define B2L_SAY_KEPT    200u
#define B2L_SAY_PREFIX  "kern.hakios."

typedef int (*sysctlbyname_fn)(const char *, void *, size_t *, void *, size_t);

static pthread_once_t say_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t say_lock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t say_connection = MACH_PORT_NULL;
static int say_stderr;
static unsigned say_lines, say_kept;
static sysctlbyname_fn system_sysctlbyname;

static void
say_open(void)
{
	const char *where = getenv("B2L_METAL_SAY");

	system_sysctlbyname = (sysctlbyname_fn)dlsym(RTLD_NEXT, "sysctlbyname");
	say_stderr = where != NULL && strcmp(where, "stderr") == 0;
	io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("B2LMali"));
	if (service != MACH_PORT_NULL) {
		if (IOServiceOpen(service, mach_task_self(), B2L_MALI_CLIENT_BO, &say_connection) != KERN_SUCCESS) {
			say_connection = MACH_PORT_NULL;        /* neither b2l_metal=1 nor b2l_gles=1 */
		}
		IOObjectRelease(service);
	}
}

static void
say(const void *text, size_t length, unsigned *lines, unsigned limit)
{
	char line[B2L_MALI_MAX_LOG];

	if (text == NULL) {
		return;
	}
	if (length >= sizeof(line)) {
		length = sizeof(line) - 1;
	}
	memcpy(line, text, length);
	line[length] = 0;
	length = strlen(line);
	while (length > 0 && line[length - 1] == '\n') {
		line[--length] = 0;
	}
	pthread_mutex_lock(&say_lock);
	unsigned n = *lines;            /* this line's number: 0 .. limit */
	if (n <= limit) {
		*lines = n + 1;
	}
	pthread_mutex_unlock(&say_lock);
	if (n > limit) {
		return;
	}
	if (n == limit) {
		snprintf(line, sizeof(line), "b2l-metal: pid %d: further lines not logged", getpid());
		length = strlen(line);
	}
	if (say_stderr) {
		fprintf(stderr, "%s\n", line);
	}
	if (say_connection != MACH_PORT_NULL) {
		IOConnectCallMethod(say_connection, kB2LMaliBoLog, NULL, 0, line, length, NULL, NULL, NULL, NULL);
	}
}

__attribute__((visibility("hidden"))) int
sysctlbyname(const char *name, void *old, size_t *old_length, void *new_value, size_t new_length)
{
	pthread_once(&say_once, say_open);
	if (name != NULL && strncmp(name, B2L_SAY_PREFIX, sizeof(B2L_SAY_PREFIX) - 1) == 0) {
		if (strcmp(name, B2L_SAY_PREFIX "say") == 0 && new_value != NULL && old == NULL) {
			say(new_value, new_length, &say_lines, B2L_SAY_LINES);
			return 0;
		}
		if (strcmp(name, B2L_SAY_PREFIX "say_kept") == 0 && new_value != NULL && old == NULL) {
			say(new_value, new_length, &say_kept, B2L_SAY_KEPT);
			return 0;
		}
		errno = ENOENT;
		return -1;
	}
	if (system_sysctlbyname == NULL) {
		errno = ENOSYS;
		return -1;
	}
	return system_sysctlbyname(name, old, old_length, new_value, new_length);
}
