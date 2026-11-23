/* SPDX-License-Identifier: BSD-2-Clause
 * A new boot image from the host, over ADB, onto the SD card's BOOT
 * partition, so that the next image needs neither recovery nor another
 * system:
 *
 *   adb exec-in bootimg < boot.img     the image, whole, into kernel memory
 *   adb shell flashboot                what is staged, its sha256, the target
 *   adb shell flashboot SHA256         check, write, read back, compare
 *   adb shell flashboot drop           forget the staged image
 *   adb reboot                         when the answer was "ok"
 *
 * All the checks and the write loop are b2l_flashboot.h (host-tested). The
 * card is reached through three functions of the disk layer
 * (bsd/dev/b2l_ufs_disk.c) which, a second time and on their own, refuse
 * any write outside the one GPT partition named BOOT. Nothing here touches
 * UFS, and nothing restarts the phone. The running system does not use the
 * BOOT partition after the loader has read it, so a flash, good or failed,
 * changes nothing until the next start.
 *
 * Everything runs on the ADB thread: while `flashboot SHA256` writes and
 * reads back (some tens of seconds), no other ADB command is served.
 */
#include <IOKit/IOLib.h>
#include <stdarg.h>
#include <arm64/b2l_diag.h>
#include "b2l_adb.h"
#include "b2l_flashboot.h"

extern "C" {
int b2l_sd_flash_blocks(uint64_t *blocks);
int b2l_sd_flash_partition(unsigned i, uint64_t *first_lba, uint64_t *blocks, unsigned *index, char *name, size_t cap);
int b2l_sd_flash_read(uint64_t lba, uint32_t blocks, void *out);
int b2l_sd_flash_write(uint64_t lba, uint32_t blocks, const void *in);
int b2l_sd_flash_sync(void);
int b2l_flash_upload(int what, const void *data, size_t n);
size_t b2l_flash_command(const char *line, char *out, size_t cap);
}

#define FLASH_CHUNK_BLOCKS 1024u            /* 512 KiB, the card's ceiling per command */
#define FLASH_MAX_PARTS    256u

static uint8_t *staged;                     /* B2L_FLASH_MAX_BYTES once allocated */
static size_t staged_bytes;
static bool receiving, complete, overflow, no_memory;

struct flash_out {
	char *out;
	size_t cap, len;
};

static void
flash_say(void *ctx, const char *fmt, ...)
{
	struct flash_out *o = (struct flash_out *)ctx;
	char line[360];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	b2l_diag_record("B2L FLASH: %s", line);
	if (o != NULL && o->out != NULL && o->len + 1 < o->cap) {
		o->len += strlcpy(o->out + o->len, line, o->cap - o->len);
		if (o->len >= o->cap) {
			o->len = o->cap - 1;
		}
	}
}

static int flash_read(void *ctx __unused, uint64_t lba, uint32_t blocks, void *out) { return b2l_sd_flash_read(lba, blocks, out); }
static int flash_write(void *ctx __unused, uint64_t lba, uint32_t blocks, const void *in) { return b2l_sd_flash_write(lba, blocks, in); }
static int flash_sync(void *ctx __unused) { return b2l_sd_flash_sync(); }

/* The stream of `adb exec-in bootimg` (b2l_adb.h): claim it, take its bytes. */
extern "C" int
b2l_flash_upload(int what, const void *data, size_t n)
{
	switch (what) {
	case B2L_ADB_UPLOAD_BEGIN:
		if (n != 7 || memcmp(data, "bootimg", 7) != 0) {
			return 0;
		}
		if (staged == NULL) {
			staged = (uint8_t *)IOMallocData(B2L_FLASH_MAX_BYTES);
		}
		no_memory = staged == NULL;
		staged_bytes = 0;
		complete = overflow = false;
		receiving = true;
		b2l_diag_record("B2L FLASH: upload started%s\n", no_memory ? "; NO MEMORY for it, the data is dropped" : "");
		return 1;
	case B2L_ADB_UPLOAD_DATA:
		if (staged != NULL && !overflow && n <= B2L_FLASH_MAX_BYTES - staged_bytes) {
			memcpy(staged + staged_bytes, data, n);
			staged_bytes += n;
		} else {
			overflow = true;
		}
		return 0;
	case B2L_ADB_UPLOAD_END:
		receiving = false;
		complete = staged != NULL && !overflow && staged_bytes != 0;
		b2l_diag_record("B2L FLASH: upload ended: %lu bytes%s\n", (unsigned long)staged_bytes,
		    complete ? "" : overflow ? "; too large or no memory, not usable" : "; nothing usable");
		return 0;
	default:
		receiving = complete = false;
		b2l_diag_record("B2L FLASH: upload lost with the connection after %lu bytes\n", (unsigned long)staged_bytes);
		return 0;
	}
}

static unsigned
flash_partitions(struct b2l_flash_part *parts, uint64_t *disk_blocks)
{
	unsigned count = 0;

	*disk_blocks = 0;
	if (b2l_sd_flash_blocks(disk_blocks) != 0) {
		return 0;
	}
	while (count < FLASH_MAX_PARTS &&
	    b2l_sd_flash_partition(count, &parts[count].first_lba, &parts[count].blocks, &parts[count].index, parts[count].name,
	    sizeof(parts[count].name)) == 0) {
		count++;
	}
	return count;
}

static void
flash_status(struct flash_out *o, const struct b2l_flash_part *parts, unsigned count, uint64_t disk_blocks)
{
	struct b2l_flash_part target;
	const char *why = disk_blocks ? b2l_flash_pick(parts, count, disk_blocks, &target) : "no SD card was handed over to this kernel";

	if (why != NULL) {
		flash_say(o, "target: none: %s\n", why);
	} else {
		flash_say(o, "target: card partition %u \"%s\", lba %llu, %llu bytes\n", target.index, target.name, target.first_lba,
		    target.blocks * B2L_FLASH_BLOCK);
	}
	if (receiving) {
		flash_say(o, "staged: an upload is in progress, %lu bytes so far\n", (unsigned long)staged_bytes);
	} else if (!complete) {
		flash_say(o, "staged: nothing%s (adb exec-in bootimg < boot.img)\n",
		    no_memory ? "; the last upload found no memory" : overflow ? "; the last upload was larger than 64 MiB" : "");
	} else {
		struct b2l_flash_image info;
		struct b2l_sha256 sha;
		uint8_t digest[32];
		char hex[65];
		const char *bad = b2l_flash_check_image(staged, staged_bytes, &info);

		b2l_sha256_init(&sha);
		b2l_sha256_update(&sha, staged, staged_bytes);
		b2l_sha256_final(&sha, digest);
		b2l_flash_hex(digest, hex);
		flash_say(o, "staged: %lu bytes, sha256 %s\n", (unsigned long)staged_bytes, hex);
		if (bad != NULL) {
			flash_say(o, "staged: NOT a bootable image: %s\n", bad);
		} else {
			flash_say(o, "staged: Android v1, B2LXNU02 kernel %llu bytes, Wi-Fi firmware %u bytes\n", info.kernel_bytes,
			    info.wifi_firmware_bytes);
		}
	}
}

/* "flashboot", "flashboot drop" or "flashboot SHA256"; runs on the ADB thread. */
extern "C" size_t
b2l_flash_command(const char *line, char *out, size_t cap)
{
	static const struct b2l_flash_io ops = { NULL, flash_read, flash_write, flash_sync, flash_say, FLASH_CHUNK_BLOCKS };
	struct flash_out o = { out, cap, 0 };
	struct b2l_flash_io io = ops;
	struct b2l_flash_result r;
	uint8_t expect[32];
	uint64_t disk_blocks = 0;

	if (cap == 0) {
		return 0;
	}
	out[0] = 0;
	io.ctx = &o;
	const char *arg = line[9] == ' ' ? line + 10 : "";
	if (line[9] != 0 && line[9] != ' ') {
		return strlcpy(out, "flashboot [SHA256 | drop]\n", cap);
	}
	if (!strcmp(arg, "drop")) {
		if (receiving) {
			return strlcpy(out, "flashboot: an upload is in progress\n", cap);
		}
		if (staged != NULL) {
			IOFreeData(staged, B2L_FLASH_MAX_BYTES);
			staged = NULL;
		}
		staged_bytes = 0;
		complete = overflow = no_memory = false;
		flash_say(&o, "staged image dropped\n");
		return o.len;
	}
	struct b2l_flash_part *parts = (struct b2l_flash_part *)IOMallocZeroData(sizeof(*parts) * FLASH_MAX_PARTS);
	if (parts == NULL) {
		return strlcpy(out, "flashboot: FAILED: no memory\n", cap);
	}
	unsigned count = flash_partitions(parts, &disk_blocks);
	if (arg[0] == 0) {
		flash_status(&o, parts, count, disk_blocks);
		strlcat(out, "flashboot SHA256 writes the staged image to BOOT; nothing was written now\n", cap);
		o.len = strlen(out);
	} else if (b2l_flash_parse_hex(arg, expect) != 0) {
		flash_say(&o, "FAILED: the argument is not a sha256 (64 hexadecimal digits); nothing written\n");
	} else if (receiving || !complete) {
		flash_say(&o, "FAILED: %s; nothing written\n", receiving ? "an upload is in progress" : "no complete image is staged (adb exec-in bootimg < boot.img)");
	} else if (disk_blocks == 0) {
		flash_say(&o, "FAILED: no SD card was handed over to this kernel; nothing written\n");
	} else {
		uint8_t *scratch = (uint8_t *)IOMallocData(FLASH_CHUNK_BLOCKS * B2L_FLASH_BLOCK);
		if (scratch == NULL) {
			flash_say(&o, "FAILED: no memory; nothing written\n");
		} else {
			b2l_flash_run(&io, parts, count, disk_blocks, staged, staged_bytes, B2L_FLASH_MAX_BYTES, expect, scratch, &r);
			IOFreeData(scratch, FLASH_CHUNK_BLOCKS * B2L_FLASH_BLOCK);
			if (r.fail == NULL) {
				flash_say(&o, "result: ok; BOOT holds the new image, the running system is unchanged; `adb reboot` starts it\n");
				IOFreeData(staged, B2L_FLASH_MAX_BYTES);
				staged = NULL;
				staged_bytes = 0;
				complete = false;
			} else {
				flash_say(&o, "result: FAILED: %s%s\n", r.fail,
				    r.wrote ? " (BOOT WAS WRITTEN TO; the image stays staged, run flashboot again)" : "; nothing written");
			}
		}
	}
	IOFreeData(parts, sizeof(*parts) * FLASH_MAX_PARTS);
	return o.len;
}
