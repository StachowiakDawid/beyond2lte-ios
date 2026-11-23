#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""common/boot/b2l_flashboot.h against a model of the card: the image checks,
the choice of the BOOT partition, the write with its read-back, and above
all that no block outside that partition is ever written. The SHA-256 is
checked against hashlib."""
from pathlib import Path
import hashlib, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
TEST = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "b2l_flashboot.h"

#define CARD_BLOCKS 400000u                       /* a small card: 195 MiB */
#define BOOT_LBA 2048u
#define BOOT_BLOCKS 131072u                       /* 64 MiB */
static uint8_t *card, *before;
static struct { int writes, reads, syncs, outside, fail_write_at, fail_read_at, fail_sync, corrupt_at; char log[8192]; size_t n; } m;
static int rd(void *c, uint64_t lba, uint32_t n, void *out) {
 (void)c; m.reads++; assert(lba + n <= CARD_BLOCKS && n <= 1024);
 if (m.fail_read_at && m.reads == m.fail_read_at) return 5;
 memcpy(out, card + lba * 512, (size_t)n * 512); return 0;
}
static int wr(void *c, uint64_t lba, uint32_t n, const void *in) {
 (void)c; m.writes++; assert(lba + n <= CARD_BLOCKS && n <= 1024);
 if (lba < BOOT_LBA || lba + n > BOOT_LBA + BOOT_BLOCKS) m.outside++;
 if (m.fail_write_at && m.writes == m.fail_write_at) return 5;
 memcpy(card + lba * 512, in, (size_t)n * 512);
 if (m.corrupt_at && m.writes == m.corrupt_at) card[lba * 512 + 100] ^= 0x40;   /* a bit the card got wrong */
 return 0;
}
static int sync_(void *c) { (void)c; m.syncs++; return m.fail_sync ? 5 : 0; }
static void logf_(void *c, const char *fmt, ...) {
 (void)c; va_list ap; va_start(ap, fmt); int n = vsnprintf(m.log + m.n, sizeof m.log - m.n, fmt, ap); va_end(ap);
 assert(n > 0 && fmt[strlen(fmt) - 1] == '\n'); m.n += (size_t)n; assert(m.n < sizeof m.log);
}
static const struct b2l_flash_io io = { NULL, rd, wr, sync_, logf_, 1024 };

static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
/* An image as package-boot.py makes it: Android v1 header, a "kernel" of two pages, the trailer, a Mach-O. */
static uint64_t make_image(uint8_t *img, uint32_t macho_bytes, int with_wifi) {
 uint64_t trailer = 2048 + 4096, at;
 memset(img, 0, trailer + 320); memcpy(img, "ANDROID!", 8); put32(img + 8, 4000); put32(img + 36, 2048); put32(img + 40, 1);
 memcpy(img + trailer, "B2LXNU02", 8); put32(img + trailer + 8, 2); put32(img + trailer + 12, 320);
 put32(img + trailer + 16, macho_bytes); put32(img + trailer + 24, 320);
 for (uint32_t i = 0; i < macho_bytes; i++) img[trailer + 320 + i] = (uint8_t)(i * 13 + (i >> 9));
 put32(img + trailer + 320, 0xfeedfacf); put32(img + trailer + 324, 0x0100000c);
 at = trailer + 320 + macho_bytes;
 if (with_wifi) {
  uint32_t code = 5001, nvram = 16, words = nvram / 4 - 1;
  while (at & 15) img[at++] = 0;
  uint8_t *b = img + at; memset(b, 0, 32 + 5004 + nvram); memcpy(b, "B2LWFW01", 8); put32(b + 8, 1); put32(b + 12, 32); put32(b + 16, code); put32(b + 20, nvram);
  for (uint32_t i = 0; i < code; i++) b[32 + i] = (uint8_t)(i ^ 0x5a);
  memcpy(b + 32 + 5004, "a=1\0b=22\0\0\0", 12); put32(b + 32 + 5004 + 12, (~words << 16) | words);
  put32(b + 24, b2l_wifi_fw_crc(b + 32, 5004 + nvram)); at += 32 + 5004 + nvram;
 }
 return at;
}
static void sha_of(const uint8_t *p, uint64_t n, uint8_t out[32]) { struct b2l_sha256 s; b2l_sha256_init(&s); b2l_sha256_update(&s, p, n); b2l_sha256_final(&s, out); }
static struct b2l_flash_part parts[5] = {
 { BOOT_LBA, BOOT_BLOCKS, 1, "BOOT" }, { 133120, 200000, 2, "b2lroot" }, { 333120, 40000, 3, "b2llog" }, { 373120, 2048, 4, "b2largs" },
};
static void fresh(void) { memset(&m, 0, sizeof m); for (size_t i = 0; i < (size_t)CARD_BLOCKS * 512; i++) card[i] = (uint8_t)(i * 31 + (i >> 12)); memcpy(before, card, (size_t)CARD_BLOCKS * 512); }
/* Everything outside [lba, lba + blocks) is as it was. */
static void untouched_outside(uint64_t lba, uint64_t blocks) {
 assert(!memcmp(card, before, lba * 512)); assert(!memcmp(card + (lba + blocks) * 512, before + (lba + blocks) * 512, (CARD_BLOCKS - lba - blocks) * 512));
 assert(m.outside == 0);
}
static void all_untouched(void) { assert(m.writes == 0 && !memcmp(card, before, (size_t)CARD_BLOCKS * 512)); }

int main(int argc, char **argv) {
 static uint8_t img[3u << 20], scratch[1024 * 512];
 struct b2l_flash_result r; struct b2l_flash_image info; uint8_t sha[32], other[32]; char hex[65];
 card = malloc((size_t)CARD_BLOCKS * 512); before = malloc((size_t)CARD_BLOCKS * 512); assert(card && before && argc == 3);

 /* SHA-256 against hashlib: the empty string and a megabyte fed in odd pieces. */
 sha_of(img, 0, sha); b2l_flash_hex(sha, hex); assert(!strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
 { static uint8_t big[1000003]; struct b2l_sha256 s; for (size_t i = 0; i < sizeof big; i++) big[i] = (uint8_t)(i * 7 + i / 255);
   b2l_sha256_init(&s); for (size_t at = 0, step = 1; at < sizeof big; at += step, step = step * 3 % 1021 + 1) b2l_sha256_update(&s, big + at, at + step > sizeof big ? sizeof big - at : step);
   b2l_sha256_final(&s, sha); b2l_flash_hex(sha, hex); assert(!strcmp(hex, argv[1]));
   for (size_t n = 54; n < 58; n++) { sha_of(big, n, sha); b2l_flash_hex(sha, hex); assert(!strncmp(hex, argv[2] + (n - 54) * 64, 64)); } }
 assert(!b2l_flash_parse_hex(hex, other) && !memcmp(other, sha, 32));
 hex[10] = 'g'; assert(b2l_flash_parse_hex(hex, other) == -1); assert(b2l_flash_parse_hex("abc", other) == -1);
 { char longer[80]; b2l_flash_hex(sha, longer); longer[64] = '0'; longer[65] = 0; assert(b2l_flash_parse_hex(longer, other) == -1);
   b2l_flash_hex(sha, longer); longer[3] = 'F'; assert(b2l_flash_parse_hex(longer, other) == 0); }

 /* A good image, with and without the Wi-Fi block, of a size that is not a multiple of 512. */
 for (int wifi = 0; wifi <= 1; wifi++) {
  uint64_t n = make_image(img, 2000001, wifi); fresh(); sha_of(img, n, sha); assert(n % 512);
  memset(img + n, 0xee, 600);                       /* stale bytes after the image must not reach the card */
  b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, n, sizeof img, sha, scratch, &r);
  if (r.fail) fprintf(stderr, "%s\n%s", r.fail, m.log);
  assert(!r.fail && r.wrote && r.first_lba == BOOT_LBA && r.blocks_written == (n + 511) / 512 && !memcmp(r.sha, sha, 32));
  assert(!memcmp(card + BOOT_LBA * 512, img, n) && m.syncs == 1 && m.writes == 4 && m.reads == 4);
  for (uint64_t i = n; i < r.blocks_written * 512; i++) assert(card[BOOT_LBA * 512 + i] == 0);
  untouched_outside(BOOT_LBA, r.blocks_written);
  assert(strstr(m.log, "target: card partition 1 \"BOOT\", lba 2048, 131072 blocks") && strstr(m.log, "ok: ") && strstr(m.log, wifi ? "Wi-Fi firmware 5001 bytes" : "Wi-Fi firmware 0 bytes"));
 }

 /* The wrong sha256: nothing written. */
 uint64_t n = make_image(img, 2000001, 1); sha_of(img, n, sha);
 fresh(); memcpy(other, sha, 32); other[31] ^= 1; b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, n, sizeof img, other, scratch, &r);
 assert(r.fail && strstr(r.fail, "sha256 is not the one given") && !r.wrote); all_untouched();
 /* One byte of the transfer damaged: the same refusal. */
 fresh(); img[777777] ^= 4; b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, n, sizeof img, sha, scratch, &r); img[777777] ^= 4;
 assert(r.fail && strstr(r.fail, "sha256") && !r.wrote); all_untouched();

 /* Images the loader would not boot, each with its own correct sha256: nothing written. */
 struct { uint64_t at; uint8_t xor; const char *why; uint64_t cut; } bad[] = {
  { 0, 1, "no ANDROID! header", 0 }, { 40, 3, "not an Android v1 image", 0 }, { 16, 1, "empty ramdisk", 0 },
  { 2048 + 4096, 1, "no B2LXNU02 trailer", 0 }, { 2048 + 4096 + 8, 1, "trailer header not valid", 0 },
  { 2048 + 4096 + 320, 1, "ARM64 Mach-O", 0 }, { 0, 0, "Wi-Fi firmware block after the kernel is damaged", 100 }, { 0, 0, "trailer header not valid", 5916 + 1000 }, { 0, 0, "size is not that of a boot image", n - 1000 },
  { n - 20, 1, "Wi-Fi firmware block after the kernel is damaged", 0 }, { 2048 + 4096 + 320 + 2000001 + 20, 0x10, "Wi-Fi firmware block", 0 },
 };
 for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
  uint64_t len = n - bad[i].cut; fresh(); img[bad[i].at] ^= bad[i].xor; sha_of(img, len, sha);
  b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, len, sizeof img, sha, scratch, &r); img[bad[i].at] ^= bad[i].xor;
  if (!r.fail || !strstr(r.fail, bad[i].why)) fprintf(stderr, "case %u: %s\n", i, r.fail ? r.fail : "(accepted)");
  assert(r.fail && strstr(r.fail, bad[i].why) && !r.wrote); all_untouched();
 }
 /* Bytes appended after a complete image are refused as well. */
 n = make_image(img, 2000001, 0); memset(img + n, 0, 64); fresh(); sha_of(img, n + 48, sha);
 b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, n + 48, sizeof img, sha, scratch, &r); assert(r.fail && strstr(r.fail, "after the kernel") && !r.wrote);
 n = make_image(img, 2000001, 1); sha_of(img, n, sha); assert(!b2l_flash_check_image(img, n, &info) && info.kernel_bytes == 2000001 && info.trailer == 6144);

 /* The partition table: no BOOT, two of them, another name or case, out of the card, over a table, overlapping, too small. */
 struct { struct b2l_flash_part p[5]; unsigned count; uint64_t disk; const char *why; } tables[] = {
  { { { 133120, 200000, 2, "b2lroot" }, { 333120, 40000, 3, "b2llog" } }, 2, CARD_BLOCKS, "no partition named BOOT" },
  { { { 2048, 131072, 1, "BOOT" }, { 133120, 131072, 2, "BOOT" } }, 2, CARD_BLOCKS, "more than one" },
  { { { 2048, 131072, 1, "boot" }, { 133120, 200000, 2, "b2lroot" } }, 2, CARD_BLOCKS, "no partition named BOOT" },
  { { { 2048, 131072, 1, "BOOT2" }, { 133120, 200000, 2, "BOOTX" } }, 2, CARD_BLOCKS, "no partition named BOOT" },
  { { { 2048, 131072, 1, "BOOT" } }, 1, 100000, "not inside the card" },
  { { { 300000, 100000, 1, "BOOT" } }, 1, CARD_BLOCKS, "not inside the card" },
  { { { 33, 8192, 1, "BOOT" } }, 1, CARD_BLOCKS, "not inside the card" },
  { { { 2048, 0, 1, "BOOT" } }, 1, CARD_BLOCKS, "not inside the card" },
  { { { 2048, 131072, 1, "BOOT" }, { 100000, 200000, 2, "b2lroot" } }, 2, CARD_BLOCKS, "overlaps another partition" },
  { { { 2048, 131072, 3, "BOOT" }, { 1024, 1025, 2, "b2largs" } }, 2, CARD_BLOCKS, "overlaps another partition" },
  { { { 2048, 131072, 1, "BOOT" }, { 4096, 16, 2, "b2llog" } }, 2, CARD_BLOCKS, "overlaps another partition" },
  { { { 2048, 3900, 1, "BOOT" }, { 133120, 200000, 2, "b2lroot" } }, 2, CARD_BLOCKS, "larger than the BOOT partition" },
  { { { 2048, 3000000, 1, "BOOT" } }, 1, 4000000, "implausibly large" },
 };
 for (unsigned i = 0; i < sizeof tables / sizeof tables[0]; i++) {
  fresh(); b2l_flash_run(&io, tables[i].p, tables[i].count, tables[i].disk, img, n, sizeof img, sha, scratch, &r);
  if (!r.fail || !strstr(r.fail, tables[i].why)) fprintf(stderr, "table %u: %s\n", i, r.fail ? r.fail : "(accepted)");
  assert(r.fail && strstr(r.fail, tables[i].why) && !r.wrote); all_untouched();
 }
 /* A BOOT partition elsewhere on the card, just large enough: written there and only there. */
 { struct b2l_flash_part moved[2] = { { 133120, 200000, 2, "b2lroot" }, { 340000, (n + 511) / 512, 7, "BOOT" } };
   fresh(); b2l_flash_run(&io, moved, 2, CARD_BLOCKS, img, n, sizeof img, sha, scratch, &r);
   assert(!r.fail && r.first_lba == 340000 && !memcmp(card + 340000ull * 512, img, n));
   assert(!memcmp(card, before, 340000ull * 512) && !memcmp(card + (340000ull + r.blocks_written) * 512, before + (340000ull + r.blocks_written) * 512, 1000)); }

 /* Card trouble: a write error, a sync error, a read error, a block that reads back wrong. Reported, and still nothing outside BOOT. */
 fresh(); m.fail_write_at = 3; b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, n, sizeof img, sha, scratch, &r);
 assert(r.fail && strstr(r.fail, "partial image") && r.wrote && r.error == 5 && r.blocks_written == 2048 && m.reads == 0); untouched_outside(BOOT_LBA, BOOT_BLOCKS);
 assert(strstr(m.log, "WRITE ERROR 5 at lba 4096"));
 fresh(); m.fail_sync = 1; b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, n, sizeof img, sha, scratch, &r);
 assert(r.fail && strstr(r.fail, "after the last write") && m.reads == 0); untouched_outside(BOOT_LBA, BOOT_BLOCKS);
 fresh(); m.fail_read_at = 2; b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, n, sizeof img, sha, scratch, &r);
 assert(r.fail && strstr(r.fail, "read-back error")); untouched_outside(BOOT_LBA, BOOT_BLOCKS);
 fresh(); m.corrupt_at = 2; b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, n, sizeof img, sha, scratch, &r);
 assert(r.fail && strstr(r.fail, "does not hold what was written") && r.differs_at == 1024 * 512 + 100); untouched_outside(BOOT_LBA, BOOT_BLOCKS);
 assert(strstr(m.log, "READ-BACK DIFFERS at byte 524388 (lba 3072)"));

 /* Nothing staged, or a buffer that cannot hold the padded image. */
 fresh(); b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, 0, sizeof img, sha, scratch, &r); assert(r.fail && !r.wrote);
 b2l_flash_run(&io, parts, 4, CARD_BLOCKS, img, n, n, sha, scratch, &r); assert(r.fail && !r.wrote); all_untouched();
 puts("flashboot: ok");
 return 0;
}
'''

def test_flashboot():
    big = bytes((i * 7 + i // 255) & 0xff for i in range(1000003))
    small = ''.join(hashlib.sha256(big[:n]).hexdigest() for n in range(54, 58))
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'flash_test.c'; exe = Path(tmp) / 'flash_test'
        src.write_text(TEST)
        subprocess.run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
                        '-I', str(ROOT / 'common/boot'), str(src), '-o', str(exe)], check=True)
        out = subprocess.run([str(exe), hashlib.sha256(big).hexdigest(), small], check=True, capture_output=True, text=True).stdout
        assert out.strip() == 'flashboot: ok', out

def test_header_is_cxx_clean():
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'flash_cxx.cpp'
        src.write_text('#include "b2l_flashboot.h"\nint main() { struct b2l_flash_result r; (void)r; (void)&b2l_flash_run; return 0; }\n')
        subprocess.run(['c++', '-std=gnu++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-pedantic-errors', '-fsyntax-only',
                        '-I', str(ROOT / 'common/boot'), str(src)], check=True)

def test_wired_into_the_kernel():
    assert '+iokit/Kernel/arm/B2LFlash.cpp optional iokitcpp b2l' in (ROOT / 'patches/0073-b2l-flashboot.patch').read_text()
    assert '0073-b2l-flashboot.patch' in (ROOT / 'scripts/prepare-xnu.sh').read_text()
    glue = (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LFlash.cpp').read_text()
    assert 'b2l_flash_run(&io, parts, count, disk_blocks, staged' in glue and 'b2l_ufs_transport' not in glue
    disk = (ROOT / 'xnu-overlay/bsd/dev/b2l_ufs_disk.c').read_text()
    write = disk[disk.index('b2l_sd_flash_write(uint64_t lba'):disk.index('b2l_sd_flash_sync(void)')]
    # The disk layer's own confinement: the one BOOT partition of the card, checked before the transport is called.
    assert 'b2l_sd_boot_partition(d)' in write and write.index('return EPERM') < write.index('b2l_sd_transport_write')
    assert 'b2l_ufs_transport_write' not in write and 'strcmp(p->name, "BOOT")' in disk
    assert 'b2l_flash_command(line, out, cap)' in (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LTestPlan.cpp').read_text()
    assert 'adb_upload' in (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LUSB.cpp').read_text()

if __name__ == '__main__':
    test_flashboot(); test_header_is_cxx_clean(); test_wired_into_the_kernel(); print('ok')
