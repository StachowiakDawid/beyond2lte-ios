/* SPDX-License-Identifier: BSD-2-Clause
 * A new boot image written from the running system: the checks and the
 * write itself, free of kernel types so tests/test_flashboot.py runs them.
 *
 * The image is in memory, whole, before anything happens. It is written
 * only if
 *   - it is an Android v1 boot image with our B2LXNU02 trailer exactly as
 *     the loader requires it (and, when a Wi-Fi firmware block follows the
 *     kernel, that block is sound),
 *   - its SHA-256 is the one the host named,
 *   - the card has exactly one GPT partition named BOOT, inside the card,
 *     clear of both partition tables and of every other partition, and
 *     large enough.
 * Then it is written in order, the card is asked to finish, the whole range
 * is read back, compared with the memory copy and hashed again. Every write
 * is checked against the partition's bounds immediately before it is
 * issued; no other block of the card is ever addressed for writing.
 */
#ifndef B2L_FLASHBOOT_H
#define B2L_FLASHBOOT_H

#include <stdint.h>
#include <stddef.h>
#include "b2l_wifi_fw.h"

#define B2L_FLASH_BLOCK        512u
#define B2L_FLASH_MAX_BYTES    (64u * 1024u * 1024u)   /* what is staged at most */
#define B2L_FLASH_NAME         "BOOT"
#define B2L_FLASH_NAME_BYTES   40u
#define B2L_FLASH_GPT_BLOCKS   34u                     /* each table: header and entries */

/* ---- SHA-256 (FIPS 180-4) ----------------------------------------------- */

struct b2l_sha256 {
	uint32_t h[8];
	uint64_t bytes;
	uint8_t block[64];
};

static inline uint32_t
b2l_sha256_ror(uint32_t x, unsigned n)
{
	return (x >> n) | (x << (32 - n));
}

static inline void
b2l_sha256_block(struct b2l_sha256 *s, const uint8_t *p)
{
	static const uint32_t k[64] = {
		0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
		0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
		0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
		0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
		0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
		0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
		0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
		0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
	};
	uint32_t w[64], v[8];

	for (unsigned i = 0; i < 16; i++) {
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	}
	for (unsigned i = 16; i < 64; i++) {
		uint32_t a = w[i - 15], b = w[i - 2];
		w[i] = w[i - 16] + w[i - 7] + (b2l_sha256_ror(a, 7) ^ b2l_sha256_ror(a, 18) ^ (a >> 3)) +
		    (b2l_sha256_ror(b, 17) ^ b2l_sha256_ror(b, 19) ^ (b >> 10));
	}
	for (unsigned i = 0; i < 8; i++) {
		v[i] = s->h[i];
	}
	for (unsigned i = 0; i < 64; i++) {
		uint32_t t1 = v[7] + (b2l_sha256_ror(v[4], 6) ^ b2l_sha256_ror(v[4], 11) ^ b2l_sha256_ror(v[4], 25)) +
		    ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
		uint32_t t2 = (b2l_sha256_ror(v[0], 2) ^ b2l_sha256_ror(v[0], 13) ^ b2l_sha256_ror(v[0], 22)) +
		    ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
		for (unsigned j = 7; j > 0; j--) {
			v[j] = v[j - 1];
		}
		v[4] += t1;
		v[0] = t1 + t2;
	}
	for (unsigned i = 0; i < 8; i++) {
		s->h[i] += v[i];
	}
}

static inline void
b2l_sha256_init(struct b2l_sha256 *s)
{
	static const uint32_t start[8] = {
		0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
	};

	for (unsigned i = 0; i < 8; i++) {
		s->h[i] = start[i];
	}
	s->bytes = 0;
}

static inline void
b2l_sha256_update(struct b2l_sha256 *s, const uint8_t *p, uint64_t n)
{
	unsigned have = (unsigned)(s->bytes & 63);

	s->bytes += n;
	while (n) {
		if (have == 0 && n >= 64) {
			b2l_sha256_block(s, p);
			p += 64;
			n -= 64;
			continue;
		}
		s->block[have++] = *p++;
		n--;
		if (have == 64) {
			b2l_sha256_block(s, s->block);
			have = 0;
		}
	}
}

static inline void
b2l_sha256_final(struct b2l_sha256 *s, uint8_t out[32])
{
	uint64_t bits = s->bytes * 8;
	uint8_t pad[72] = { 0x80 }, length[8];
	unsigned have = (unsigned)(s->bytes & 63);

	for (unsigned i = 0; i < 8; i++) {
		length[i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	b2l_sha256_update(s, pad, (have < 56 ? 56 : 120) - have);
	b2l_sha256_update(s, length, 8);
	for (unsigned i = 0; i < 32; i++) {
		out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
	}
}

static inline void
b2l_flash_hex(const uint8_t sha[32], char out[65])
{
	static const char digits[] = "0123456789abcdef";

	for (unsigned i = 0; i < 32; i++) {
		out[2 * i] = digits[sha[i] >> 4];
		out[2 * i + 1] = digits[sha[i] & 15];
	}
	out[64] = 0;
}

/* Exactly 64 hexadecimal digits, either case. */
static inline int
b2l_flash_parse_hex(const char *text, uint8_t sha[32])
{
	for (unsigned i = 0; i < 64; i++) {
		char c = text[i];
		unsigned v = c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) :
		    c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16;
		if (v > 15) {
			return -1;
		}
		sha[i / 2] = (uint8_t)(i & 1 ? sha[i / 2] | v : v << 4);
	}
	return text[64] == 0 ? 0 : -1;
}

/* ---- the image ------------------------------------------------------------ */

static inline uint32_t
b2l_flash_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

struct b2l_flash_image {
	uint64_t trailer, kernel_bytes;      /* file offset of the B2LXNU02 header; Mach-O bytes */
	uint32_t wifi_firmware_bytes;        /* 0: no firmware block */
};

/* NULL for an image the loader would boot, else what is wrong with it. */
static inline const char *
b2l_flash_check_image(const uint8_t *image, uint64_t bytes, struct b2l_flash_image *out)
{
	static const char android[8] = { 'A', 'N', 'D', 'R', 'O', 'I', 'D', '!' };
	static const char ours[8] = { 'B', '2', 'L', 'X', 'N', 'U', '0', '2' };

	out->trailer = out->kernel_bytes = 0;
	out->wifi_firmware_bytes = 0;
	if (bytes < 4096 || bytes > B2L_FLASH_MAX_BYTES) {
		return "size is not that of a boot image";
	}
	for (unsigned i = 0; i < 8; i++) {
		if (image[i] != (uint8_t)android[i]) {
			return "no ANDROID! header";
		}
	}
	uint32_t kernel = b2l_flash_le32(image + 8), page = b2l_flash_le32(image + 36);
	if (b2l_flash_le32(image + 40) != 1 || page < 2048 || page > 65536 || (page & (page - 1)) ||
	    b2l_flash_le32(image + 16) != 0 || b2l_flash_le32(image + 24) != 0) {
		return "not an Android v1 image with an empty ramdisk";
	}
	uint64_t trailer = page + (((uint64_t)kernel + page - 1) & ~((uint64_t)page - 1));
	if (trailer > bytes || 320 > bytes - trailer) {
		return "no room for the B2LXNU02 trailer";
	}
	const uint8_t *t = image + trailer;
	for (unsigned i = 0; i < 8; i++) {
		if (t[i] != (uint8_t)ours[i]) {
			return "no B2LXNU02 trailer after the Android kernel";
		}
	}
	uint64_t length = (uint64_t)b2l_flash_le32(t + 16) | (uint64_t)b2l_flash_le32(t + 20) << 32;
	if (b2l_flash_le32(t + 8) != 2 || b2l_flash_le32(t + 12) != 320 || b2l_flash_le32(t + 24) != 320 || b2l_flash_le32(t + 28) != 0 ||
	    length < 4096 || length > 128u * 1024u * 1024u || length > bytes - trailer - 320) {
		return "B2LXNU02 trailer header not valid";
	}
	const uint8_t *macho = t + 320;
	if (b2l_flash_le32(macho) != 0xfeedfacfu || b2l_flash_le32(macho + 4) != 0x0100000cu) {
		return "the trailer does not hold an ARM64 Mach-O kernel";
	}
	uint64_t end = trailer + 320 + length;
	if (end != bytes) {
		uint64_t at = trailer + 320 + ((length + B2L_WIFI_FW_ALIGN - 1) & ~(uint64_t)(B2L_WIFI_FW_ALIGN - 1));
		struct b2l_wifi_fw fw;
		int status = B2L_WIFI_FW_ABSENT;
		if (at > bytes || bytes - at < B2L_WIFI_FW_HEADER) {
			return "unknown data after the kernel";
		}
		for (uint64_t i = end; i < at; i++) {
			if (image[i]) {
				return "unknown data after the kernel";
			}
		}
		if (b2l_wifi_fw_total(image + at, &status) != bytes - at || b2l_wifi_fw_parse(image + at, bytes - at, &fw) != B2L_WIFI_FW_OK) {
			return "the Wi-Fi firmware block after the kernel is damaged";
		}
		out->wifi_firmware_bytes = fw.code_bytes;
	}
	out->trailer = trailer;
	out->kernel_bytes = length;
	return NULL;
}

/* ---- the partition ---------------------------------------------------------- */

struct b2l_flash_part {
	uint64_t first_lba, blocks;
	unsigned index;                      /* one-based GPT entry */
	char name[B2L_FLASH_NAME_BYTES];
};

static inline int
b2l_flash_is_boot(const char *name)
{
	static const char want[] = B2L_FLASH_NAME;

	for (unsigned i = 0; i < sizeof(want); i++) {
		if (name[i] != want[i]) {
			return 0;
		}
	}
	return 1;
}

/* The one partition named BOOT, if it is safe to write: NULL and *target, or
 * the reason. disk_blocks: the whole card in 512-byte blocks. */
static inline const char *
b2l_flash_pick(const struct b2l_flash_part *parts, unsigned count, uint64_t disk_blocks, struct b2l_flash_part *target)
{
	const struct b2l_flash_part *boot = NULL;

	for (unsigned i = 0; i < count; i++) {
		if (b2l_flash_is_boot(parts[i].name)) {
			if (boot != NULL) {
				return "the card has more than one partition named BOOT";
			}
			boot = &parts[i];
		}
	}
	if (boot == NULL) {
		return "the card has no partition named BOOT";
	}
	if (disk_blocks < 4 * B2L_FLASH_GPT_BLOCKS || boot->blocks == 0 || boot->first_lba < B2L_FLASH_GPT_BLOCKS ||
	    boot->first_lba > disk_blocks - B2L_FLASH_GPT_BLOCKS || boot->blocks > disk_blocks - B2L_FLASH_GPT_BLOCKS - boot->first_lba) {
		return "the BOOT partition is not inside the card, clear of the partition tables";
	}
	if (boot->blocks > 4u * B2L_FLASH_MAX_BYTES / B2L_FLASH_BLOCK) {
		return "the BOOT partition is implausibly large";
	}
	for (unsigned i = 0; i < count; i++) {
		const struct b2l_flash_part *p = &parts[i];
		if (p == boot) {
			continue;
		}
		if (p->blocks > UINT64_MAX - p->first_lba ||
		    (p->first_lba < boot->first_lba + boot->blocks && boot->first_lba < p->first_lba + p->blocks)) {
			return "the BOOT partition overlaps another partition";
		}
	}
	*target = *boot;
	return NULL;
}

/* ---- the write ---------------------------------------------------------------- */

struct b2l_flash_io {
	void *ctx;
	int (*read)(void *ctx, uint64_t lba, uint32_t blocks, void *out);
	int (*write)(void *ctx, uint64_t lba, uint32_t blocks, const void *in);
	int (*sync)(void *ctx);
	void (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
	uint32_t max_blocks;                 /* per read or write */
};

struct b2l_flash_result {
	const char *fail;                    /* NULL: written and verified */
	int wrote;                           /* a write was issued: BOOT is no longer what it was */
	uint64_t first_lba, blocks_written, differs_at;
	int error;                           /* of the transfer that failed */
	uint8_t sha[32];                     /* of the image in memory */
};

#define b2l_flash_log(io, ...) ((io)->log((io)->ctx, __VA_ARGS__))

/* image: `bytes` of image in a buffer of at least `capacity` bytes, capacity
 * a multiple of 512 no smaller than bytes rounded up (the tail is zeroed
 * here and written with the last block). scratch: max_blocks * 512 bytes. */
static inline void
b2l_flash_run(const struct b2l_flash_io *io, const struct b2l_flash_part *parts, unsigned count, uint64_t disk_blocks,
    uint8_t *image, uint64_t bytes, uint64_t capacity, const uint8_t expect[32], uint8_t *scratch, struct b2l_flash_result *r)
{
	struct b2l_flash_image info;
	struct b2l_flash_part target;
	struct b2l_sha256 sha;
	uint8_t digest[32];
	char hex[65], want[65];
	uint64_t padded = (bytes + B2L_FLASH_BLOCK - 1) & ~(uint64_t)(B2L_FLASH_BLOCK - 1), blocks = padded / B2L_FLASH_BLOCK;

	r->fail = NULL;
	r->wrote = 0;
	r->first_lba = r->blocks_written = r->differs_at = 0;
	r->error = 0;
	for (unsigned i = 0; i < 32; i++) {
		r->sha[i] = 0;
	}
	if (io->max_blocks == 0 || image == NULL || bytes == 0 || capacity < padded || (capacity & (B2L_FLASH_BLOCK - 1))) {
		r->fail = "no image staged";
		return;
	}
	if ((r->fail = b2l_flash_check_image(image, bytes, &info)) != NULL) {
		b2l_flash_log(io, "image of %llu bytes refused: %s\n", (unsigned long long)bytes, r->fail);
		return;
	}
	b2l_sha256_init(&sha);
	b2l_sha256_update(&sha, image, bytes);
	b2l_sha256_final(&sha, r->sha);
	b2l_flash_hex(r->sha, hex);
	b2l_flash_hex(expect, want);
	b2l_flash_log(io, "image %llu bytes: Android v1, B2LXNU02 kernel %llu bytes, Wi-Fi firmware %u bytes; sha256 %s\n",
	    (unsigned long long)bytes, (unsigned long long)info.kernel_bytes, info.wifi_firmware_bytes, hex);
	for (unsigned i = 0; i < 32; i++) {
		if (r->sha[i] != expect[i]) {
			r->fail = "sha256 is not the one given; the transfer was damaged or this is another image";
			b2l_flash_log(io, "refused: the host named sha256 %s\n", want);
			return;
		}
	}
	if ((r->fail = b2l_flash_pick(parts, count, disk_blocks, &target)) != NULL) {
		b2l_flash_log(io, "refused: %s\n", r->fail);
		return;
	}
	b2l_flash_log(io, "target: card partition %u \"%s\", lba %llu, %llu blocks (%llu bytes)\n", target.index, target.name,
	    (unsigned long long)target.first_lba, (unsigned long long)target.blocks,
	    (unsigned long long)target.blocks * B2L_FLASH_BLOCK);
	r->first_lba = target.first_lba;
	if (blocks > target.blocks) {
		r->fail = "the image is larger than the BOOT partition";
		b2l_flash_log(io, "refused: %s\n", r->fail);
		return;
	}
	for (uint64_t i = bytes; i < padded; i++) {
		image[i] = 0;
	}
	for (uint64_t done = 0; done < blocks;) {
		uint32_t n = blocks - done > io->max_blocks ? io->max_blocks : (uint32_t)(blocks - done);
		uint64_t lba = target.first_lba + done;
		/* The last line of defence: never a block outside the partition. */
		if (lba < target.first_lba || n > target.blocks || lba - target.first_lba > target.blocks - n) {
			r->fail = "internal error: a write outside BOOT was about to be issued";
			return;
		}
		r->wrote = 1;
		if ((r->error = io->write(io->ctx, lba, n, image + done * B2L_FLASH_BLOCK)) != 0) {
			r->fail = "write error; BOOT now holds a partial image: flash again before restarting";
			b2l_flash_log(io, "WRITE ERROR %d at lba %llu (+%llu blocks into BOOT)\n", r->error, (unsigned long long)lba,
			    (unsigned long long)done);
			return;
		}
		done += n;
		r->blocks_written = done;
	}
	if ((r->error = io->sync(io->ctx)) != 0) {
		r->fail = "the card reported an error after the last write: flash again before restarting";
		b2l_flash_log(io, "SYNC ERROR %d after %llu blocks\n", r->error, (unsigned long long)blocks);
		return;
	}
	b2l_flash_log(io, "%llu blocks written; reading them back\n", (unsigned long long)blocks);
	b2l_sha256_init(&sha);
	for (uint64_t done = 0; done < blocks;) {
		uint32_t n = blocks - done > io->max_blocks ? io->max_blocks : (uint32_t)(blocks - done);
		if ((r->error = io->read(io->ctx, target.first_lba + done, n, scratch)) != 0) {
			r->fail = "read-back error: flash again before restarting";
			b2l_flash_log(io, "READ ERROR %d at lba %llu\n", r->error, (unsigned long long)(target.first_lba + done));
			return;
		}
		for (uint64_t i = 0; i < (uint64_t)n * B2L_FLASH_BLOCK; i++) {
			if (scratch[i] != image[done * B2L_FLASH_BLOCK + i]) {
				r->differs_at = done * B2L_FLASH_BLOCK + i;
				r->fail = "the card does not hold what was written: flash again before restarting";
				b2l_flash_log(io, "READ-BACK DIFFERS at byte %llu (lba %llu)\n", (unsigned long long)r->differs_at,
				    (unsigned long long)(target.first_lba + r->differs_at / B2L_FLASH_BLOCK));
				return;
			}
		}
		uint64_t from = done * B2L_FLASH_BLOCK, take = (uint64_t)n * B2L_FLASH_BLOCK;
		if (from + take > bytes) {
			take = bytes - from;
		}
		b2l_sha256_update(&sha, scratch, take);
		done += n;
	}
	b2l_sha256_final(&sha, digest);
	for (unsigned i = 0; i < 32; i++) {
		if (digest[i] != expect[i]) {
			r->fail = "the sha256 of the read-back is wrong: flash again before restarting";
			return;
		}
	}
	b2l_flash_log(io, "ok: %llu bytes in BOOT (partition %u, lba %llu), read back, sha256 %s\n", (unsigned long long)bytes,
	    target.index, (unsigned long long)target.first_lba, hex);
}
#endif
