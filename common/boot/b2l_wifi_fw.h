/* SPDX-License-Identifier: BSD-2-Clause
 * The Wi-Fi chip's firmware on its way from the packaging host to the
 * kernel. Broadcom's files are never in the repository; package-boot.py
 * takes them from local paths and appends one block to the BOOT image,
 * after the kernel, at the next multiple of 16 bytes:
 *
 *      0  "B2LWFW01"
 *      8  u32 version 1                 12  u32 header bytes 32
 *     16  u32 firmware bytes            20  u32 NVRAM bytes (a multiple of 4)
 *     24  u32 CRC-32 (IEEE, as zlib) of everything after the header
 *     28  u32 zero
 *     32  firmware, zero padding to a multiple of 4, NVRAM
 *
 * The regulatory blob (CLM), when packaged, rides at the end of the
 * "firmware" bytes, so that the block keeps the one shape every reader of
 * it knows (the flashboot check of an older kernel included):
 *
 *     firmware, zero padding to a multiple of 4,
 *     CLM blob, zero padding to a multiple of 4,
 *     "B2LCLM01", u32 firmware bytes, u32 CLM bytes
 *
 * b2l_wifi_fw_parse() separates the two again.
 *
 * The NVRAM is already what the chip takes at the end of its RAM: the
 * settings of the text file without comments and blank lines, each ended
 * by a NUL, padded with NULs to a multiple of four (at least one), then a
 * word holding the count of 32-bit words before it and, in the upper half,
 * that count's complement.
 *
 * The loader copies the block as it is into kernel-owned memory and names
 * it in /chosen "b2l,wifi-firmware" (physical base, bytes); the kernel
 * checks all of it again before use. An image without the block boots the
 * same; only the firmware stage of `wifi` then has nothing to load.
 *
 * Shared by the loader, the kernel and the tests: no library calls, no
 * kernel or firmware types.
 */
#ifndef B2L_WIFI_FW_H
#define B2L_WIFI_FW_H

#define B2L_WIFI_FW_HEADER     32U
#define B2L_WIFI_FW_ALIGN      16U
#define B2L_WIFI_FW_CODE_MIN   4096U
#define B2L_WIFI_FW_CODE_MAX   (8U * 1024U * 1024U)
#define B2L_WIFI_FW_NVRAM_MAX  65536U

struct b2l_wifi_fw {
	const unsigned char *code, *nvram;
	unsigned code_bytes, nvram_bytes;
	const unsigned char *clm;            /* 0: none packaged */
	unsigned clm_bytes;
};
#define B2L_WIFI_CLM_FOOTER    16U
#define B2L_WIFI_CLM_MAX       (1024U * 1024U)

enum {
	B2L_WIFI_FW_OK = 0,
	B2L_WIFI_FW_ABSENT,      /* no block: not our magic */
	B2L_WIFI_FW_HEADER_BAD,  /* version, sizes */
	B2L_WIFI_FW_SHORT,       /* the block is longer than what was handed in */
	B2L_WIFI_FW_CRC,
	B2L_WIFI_FW_NVRAM_BAD,   /* the NVRAM's length word does not fit it */
};

static inline unsigned
b2l_wifi_fw_le32(const unsigned char *p)
{
	return (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
}

/* Bytes of the whole block, from its 32-byte header; 0 with *status set
 * when the header is not a usable one. */
static inline unsigned
b2l_wifi_fw_total(const unsigned char *header, int *status)
{
	static const char magic[8] = { 'B', '2', 'L', 'W', 'F', 'W', '0', '1' };

	for (unsigned i = 0; i < 8; i++) {
		if (header[i] != (unsigned char)magic[i]) {
			*status = B2L_WIFI_FW_ABSENT;
			return 0;
		}
	}
	unsigned code = b2l_wifi_fw_le32(header + 16), nvram = b2l_wifi_fw_le32(header + 20);
	if (b2l_wifi_fw_le32(header + 8) != 1 || b2l_wifi_fw_le32(header + 12) != B2L_WIFI_FW_HEADER ||
	    b2l_wifi_fw_le32(header + 28) != 0 || code < B2L_WIFI_FW_CODE_MIN || code > B2L_WIFI_FW_CODE_MAX || nvram < 8 ||
	    nvram > B2L_WIFI_FW_NVRAM_MAX || (nvram & 3)) {
		*status = B2L_WIFI_FW_HEADER_BAD;
		return 0;
	}
	*status = B2L_WIFI_FW_OK;
	return B2L_WIFI_FW_HEADER + ((code + 3) & ~3U) + nvram;
}

static inline unsigned
b2l_wifi_fw_crc(const unsigned char *p, unsigned long long n)
{
	unsigned crc = 0xffffffffU;

	for (unsigned long long i = 0; i < n; i++) {
		crc ^= p[i];
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
		}
	}
	return ~crc;
}

static inline int
b2l_wifi_fw_parse(const unsigned char *blob, unsigned long long bytes, struct b2l_wifi_fw *out)
{
	int status = B2L_WIFI_FW_ABSENT;

	out->code = out->nvram = out->clm = 0;
	out->code_bytes = out->nvram_bytes = out->clm_bytes = 0;
	if (blob == 0 || bytes < B2L_WIFI_FW_HEADER) {
		return B2L_WIFI_FW_ABSENT;
	}
	unsigned total = b2l_wifi_fw_total(blob, &status);
	if (total == 0) {
		return status;
	}
	if (total > bytes) {
		return B2L_WIFI_FW_SHORT;
	}
	if (b2l_wifi_fw_crc(blob + B2L_WIFI_FW_HEADER, total - B2L_WIFI_FW_HEADER) != b2l_wifi_fw_le32(blob + 24)) {
		return B2L_WIFI_FW_CRC;
	}
	unsigned code = b2l_wifi_fw_le32(blob + 16), nvram = b2l_wifi_fw_le32(blob + 20), words = nvram / 4 - 1;
	const unsigned char *settings = blob + B2L_WIFI_FW_HEADER + ((code + 3) & ~3U);
	if (b2l_wifi_fw_le32(settings + nvram - 4) != ((~words << 16) | (words & 0xffffU)) || settings[nvram - 5] != 0) {
		return B2L_WIFI_FW_NVRAM_BAD;
	}
	out->code = blob + B2L_WIFI_FW_HEADER;
	if (code >= B2L_WIFI_FW_CODE_MIN + B2L_WIFI_CLM_FOOTER && (code & 3) == 0) {
		static const char tag[8] = { 'B', '2', 'L', 'C', 'L', 'M', '0', '1' };
		const unsigned char *footer = out->code + code - B2L_WIFI_CLM_FOOTER;
		int tagged = 1;
		for (unsigned i = 0; i < 8; i++) {
			tagged = tagged && footer[i] == (unsigned char)tag[i];
		}
		if (tagged) {
			unsigned fw = b2l_wifi_fw_le32(footer + 8), clm = b2l_wifi_fw_le32(footer + 12);
			unsigned room = code - B2L_WIFI_CLM_FOOTER;
			if (fw < B2L_WIFI_FW_CODE_MIN || fw > room || clm == 0 || clm > B2L_WIFI_CLM_MAX || ((fw + 3) & ~3U) > room ||
			    ((clm + 3) & ~3U) != room - ((fw + 3) & ~3U)) {
				out->code = 0;
				return B2L_WIFI_FW_HEADER_BAD;
			}
			out->clm = out->code + ((fw + 3) & ~3U);
			out->clm_bytes = clm;
			code = fw;
		}
	}
	out->code_bytes = code;
	out->nvram = settings;
	out->nvram_bytes = nvram;
	return B2L_WIFI_FW_OK;
}

static inline const char *
b2l_wifi_fw_status_text(int status)
{
	static const char *const text[] = {
		"ok", "no firmware block in the boot image", "firmware block header not valid", "firmware block cut short",
		"firmware block CRC mismatch", "NVRAM length word does not match",
	};
	return status >= 0 && status < 6 ? text[status] : "?";
}
#endif
