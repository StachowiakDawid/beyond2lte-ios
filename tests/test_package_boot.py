#!/usr/bin/env python3
"""Regression coverage for nested GenFv section streams in the real FD check."""
import importlib.util
import lzma
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
import uuid

spec = importlib.util.spec_from_file_location("package_boot", Path(__file__).resolve().parents[1] / "scripts/package-boot.py")
pack = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pack)


def section(kind, payload):
    length = 4 + len(payload)
    return length.to_bytes(3, "little") + bytes([kind]) + payload


def volume(loader):
    data = bytearray(256)
    struct.pack_into("<Q", data, 32, len(data))
    data[40:44] = b"_FVH"
    struct.pack_into("<H", data, 48, 56)
    data[128:128 + len(loader)] = loader
    return bytes(data)


def guided_lzma(stream):
    payload = lzma.compress(stream, format=lzma.FORMAT_ALONE)
    header = uuid.UUID("EE4E5898-3914-4259-9D6E-DC7BD79403CF").bytes_le + struct.pack("<HH", 24, 1)
    return section(2, header + payload)


class FirmwarePayloadTests(unittest.TestCase):
    loader = b"MZ-B2L-XNU-LOADER-REGRESSION"

    def test_real_genfv_shape_raw_then_fv_image(self):
        # Actual built stream: 04 00 00 19 (empty RAW), then FV_IMAGE header.
        stream = section(0x19, b"") + section(0x17, volume(self.loader))
        self.assertEqual(stream[:4], b"\x04\x00\x00\x19")
        self.assertTrue(pack.firmware_contains_loader(guided_lzma(stream), self.loader))

    def test_direct_fv_supported(self):
        self.assertTrue(pack.firmware_contains_loader(guided_lzma(volume(self.loader)), self.loader))

    def test_loader_outside_fv_rejected(self):
        stream = section(0x17, volume(b"")) + self.loader
        self.assertFalse(pack.firmware_contains_loader(guided_lzma(stream), self.loader))

    def test_truncated_fv_rejected(self):
        stream = section(0x17, volume(self.loader)[:-1])
        self.assertFalse(pack.firmware_contains_loader(guided_lzma(stream), self.loader))

    def test_truncated_section_rejected(self):
        stream = section(0x19, b"") + section(0x17, volume(self.loader))[:-1]
        self.assertFalse(pack.firmware_contains_loader(guided_lzma(stream), self.loader))

    def test_missing_loader_rejected(self):
        self.assertFalse(pack.firmware_contains_loader(guided_lzma(section(0x17, volume(b""))), self.loader))


class BootTrailerTests(unittest.TestCase):
    def kernel(self):
        image = bytearray(4096)
        struct.pack_into("<III", image, 0, 0xfeedfacf, 0x0100000c, 0)
        return bytes(image)

    def android_prefix(self):
        prefix = bytearray(pack.PAGE + pack.align(4096))
        prefix[:8] = b"ANDROID!"
        struct.pack_into("<I", prefix, 8, 4096)
        struct.pack_into("<II", prefix, 36, pack.PAGE, 1)
        struct.pack_into("<I", prefix, 1644, 1648)
        return prefix

    def verify(self, data):
        with tempfile.NamedTemporaryFile() as image:
            image.write(data)
            image.flush()
            return pack.check_boot(Path(image.name))

    def test_seed_uses_all_256_host_bytes_once(self):
        seed = bytes(range(256))
        with patch.object(pack.os, "urandom", return_value=seed) as random:
            header = pack.make_payload_header(4096)
        random.assert_called_once_with(256)
        self.assertEqual(len(header), 320)
        self.assertEqual(header[32:288], seed)
        self.assertEqual(header[288:320], bytes(32))
        result = self.verify(self.android_prefix() + header + self.kernel())
        self.assertEqual(result["payload_version"], 2)
        self.assertEqual(result["seed_bytes"], 256)

    def test_wifi_nvram_is_what_the_chip_takes(self):
        text = (b"# a comment\r\n\r\nboardrev=0x1300\r\n  sromrev=11 \n#ccode=XX\nRAW1=80 32 fe\n"
                b"no equals sign\nbad key=1\nmuxenab=0x10 # trailing\nlast=1")
        out = pack.wifi_nvram(text)
        body = b"boardrev=0x1300\0sromrev=11 \0muxenab=0x10 \0last=1\0"
        padded = body + bytes(-(len(body) + 1) % 4 + 1)
        words = len(padded) // 4
        self.assertEqual(out, padded + struct.pack("<HH", words, ~words & 0xffff))
        self.assertEqual(len(out) % 4, 0)
        # Already a multiple of four: one more word of NULs, never none.
        exact = pack.wifi_nvram(b"boardrev=1\nxy=1\n")
        self.assertEqual(exact, b"boardrev=1\0xy=1\0" + bytes(4) + struct.pack("<HH", 5, 0xfffa))
        self.assertEqual(pack.wifi_nvram(b"a=1\n")[:18], b"a=1\0boardrev=0xff\0")
        for bad in (b"# only comments\n", b"devpath0=pcie/1/4/\n0:a=1\n"):
            with self.assertRaises(ValueError):
                pack.wifi_nvram(bad)

    def test_wifi_firmware_block_follows_the_kernel(self):
        header = pack.make_payload_header(4096)
        code = bytes(range(256)) * 17 + b"xyz"              # not a multiple of four
        block = pack.wifi_firmware_block(code, pack.wifi_nvram(b"boardrev=0x1300\nccode=0\n"))
        plain = self.android_prefix() + header + self.kernel()
        self.assertIsNone(self.verify(plain)["wifi_firmware"])
        result = self.verify(plain + block)["wifi_firmware"]
        self.assertEqual(result["firmware_bytes"], len(code))
        self.assertEqual(result["block_bytes"], len(block))
        self.assertEqual(result["file_offset"], len(plain))
        self.assertEqual(block[:8], b"B2LWFW01")
        self.assertEqual(block[32:32 + len(code)], code)
        damaged = bytearray(plain + block)
        damaged[len(plain) + 40] ^= 1
        for bad in (bytes(damaged), plain + block + b"\0", plain + block[:-4], plain + b"\0" * 16, plain + b"B2LWFW01"):
            with self.assertRaises(ValueError):
                self.verify(bad)
        with self.assertRaises(ValueError):
            pack.wifi_firmware_block(b"tiny", pack.wifi_nvram(b"a=1\n"))
        self.assertEqual(result["clm_bytes"], 0)
        # With a regulatory blob: behind the firmware, inside the same block shape.
        clm = bytes(range(7, 250)) * 3 + b"z"
        both = pack.wifi_firmware_block(code, pack.wifi_nvram(b"boardrev=0x1300\nccode=0\n"), clm)
        result = self.verify(plain + both)["wifi_firmware"]
        self.assertEqual((result["firmware_bytes"], result["clm_bytes"]), (len(code), len(clm)))
        area = both[32:32 + struct.unpack_from("<I", both, 16)[0]]
        self.assertEqual(area[:len(code)], code)
        self.assertEqual(area[pack.align(len(code), 4):][:len(clm)], clm)
        self.assertEqual(area[-16:], b"B2LCLM01" + struct.pack("<II", len(code), len(clm)))
        self.assertEqual(struct.unpack_from("<II", both, 8), (1, 32))
        self.assertEqual(struct.unpack_from("<I", both, 28)[0], 0)
        # The kernel's and the loader's reader (common/boot/b2l_wifi_fw.h) takes both apart the same way.
        import subprocess
        source = r"""
#include <stdio.h>
#include <string.h>
#include "b2l_wifi_fw.h"
int main(int c, char **v) { static unsigned char b[1 << 16]; struct b2l_wifi_fw f; FILE *in = fopen(v[1], "rb"); size_t n = fread(b, 1, sizeof b, in);
 int s = b2l_wifi_fw_parse(b, n, &f); (void)c;
 printf("%d %u %u %u %ld %ld\n", s, f.code_bytes, f.nvram_bytes, f.clm_bytes, f.code ? (long)(f.code - b) : -1, f.clm ? (long)(f.clm - b) : -1);
 b[n - 40] ^= 1; printf("%d\n", b2l_wifi_fw_parse(b, n, &f)); return 0; }
"""
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "p.c").write_text(source)
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(root / "common/boot"),
                            str(Path(tmp) / "p.c"), "-o", str(Path(tmp) / "p")], check=True)
            for blob, clm_len in ((both, len(clm)), (block, 0)):
                (Path(tmp) / "blob").write_bytes(blob)
                out = subprocess.run([str(Path(tmp) / "p"), str(Path(tmp) / "blob")], check=True, capture_output=True, text=True).stdout.split()
                self.assertEqual(out[:5], ["0", str(len(code)), str(len(pack.wifi_nvram(b"boardrev=0x1300\nccode=0\n"))), str(clm_len), "32"])
                self.assertEqual(out[5], str(32 + pack.align(len(code), 4)) if clm_len else "-1")
                self.assertEqual(out[6], "4")      # a flipped bit: the CRC says so

    def test_run_control_is_independent_and_bounded(self):
        mac = bytes([2, 0, 0, 0, 0, 1])  # synthetic local fixture
        header = pack.make_payload_header(4096, mac, 60, 900, pack.RUN_FLAG_WDT_TEST)
        self.assertEqual(header[304:320], b"B2LR" + bytes([60, 0, 1, 0]) + (900).to_bytes(4, "little") + bytes(4))
        result = self.verify(self.android_prefix() + header + self.kernel())
        self.assertTrue(result["wifi_mac_present"])
        self.assertEqual(result["run_control"], {"wdt_seconds": 60, "run_seconds": 900, "flags": 1})
        self.assertEqual(result["run_control_file_offset"], result["trailer_file_offset"] + 304)
        plain = pack.make_payload_header(4096, None, 60)
        self.assertEqual(plain[288:304], bytes(16))
        self.assertFalse(self.verify(self.android_prefix() + plain + self.kernel())["wifi_mac_present"])
        for offset in (305, 310, 316):
            bad = bytearray(header)
            bad[offset] ^= 0x40
            with self.assertRaises(ValueError):
                self.verify(self.android_prefix() + bad + self.kernel())
        for args in ((19, 0, 0), (81, 0, 0), (60, 0, 1), (0, 60, 1), (60, 60, 2)):
            with self.assertRaises(ValueError):
                pack.make_payload_header(4096, None, *args)

    def test_private_wifi_metadata_is_validated_and_not_disclosed(self):
        mac = bytes([2, 0, 0, 0, 0, 1])  # synthetic local fixture
        header = pack.make_payload_header(4096, mac)
        self.assertEqual(header[288:302], b"B2LWIFI1" + mac)
        result = self.verify(self.android_prefix() + header + self.kernel())
        self.assertTrue(result["wifi_mac_present"])
        self.assertNotIn("02:00:00:00:00:01", str(result))
        for offset in (288, 302, 319):
            bad = bytearray(header)
            bad[offset] ^= 1
            with self.assertRaises(ValueError):
                self.verify(self.android_prefix() + bad + self.kernel())
        for invalid in (bytes(6), bytes([1,0,0,0,0,1]), bytes(5), bytes(7)):
            with self.assertRaises(ValueError):
                pack.make_payload_header(4096, invalid)
        with tempfile.TemporaryDirectory() as directory:
            private = Path(directory) / "mac.txt"
            private.write_text("02:00:00:00:00:01\n")
            self.assertEqual(pack.read_wifi_mac(private), mac)
            private.write_text("untrusted-file-content")
            with self.assertRaisesRegex(ValueError, "exactly six") as error:
                pack.read_wifi_mac(private)
            self.assertNotIn("untrusted-file-content", str(error.exception))

    def test_legacy_64_byte_seed_requires_repackaging(self):
        header = struct.pack("<8sIIQQ", b"B2LXNU01", 1, 128, 4096, 128) + bytes(range(64)) + bytes(32)
        with self.assertRaisesRegex(ValueError, "legacy.*64.*256"):
            self.verify(self.android_prefix() + header + self.kernel())

    def test_truncated_v2_seed_rejected(self):
        with self.assertRaisesRegex(ValueError, "truncated"):
            self.verify(self.android_prefix() + pack.make_payload_header(4096)[:200])

    def test_wrong_v2_offset_rejected(self):
        header = bytearray(pack.make_payload_header(4096))
        struct.pack_into("<Q", header, 24, 128)
        with self.assertRaisesRegex(ValueError, "invalid BOOT trailer header"):
            self.verify(self.android_prefix() + header + self.kernel())

    def test_declared_kernel_length_overflow_rejected(self):
        header = bytearray(pack.make_payload_header(4096))
        struct.pack_into("<Q", header, 16, 2**64 - 1)
        with self.assertRaisesRegex(ValueError, "invalid BOOT trailer size"):
            self.verify(self.android_prefix() + header + self.kernel())


if __name__ == "__main__":
    unittest.main()
