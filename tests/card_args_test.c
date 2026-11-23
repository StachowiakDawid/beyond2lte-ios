/* SPDX-License-Identifier: BSD-2-Clause
 * The SD card boot-argument block: every rule of common/boot/b2l_card_args.h.
 * With a file argument: decode that 1024-byte block onto the line given as
 * the second argument and print "<status>\n<line>\n" (tests/test_card_args.py
 * checks the Python writer against this).
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../common/boot/b2l_card_args.h"

static unsigned char block[B2L_CARD_ARGS_BLOCK];

static void make(const char *text)
{
	unsigned n = (unsigned)strlen(text), crc;

	memset(block, 0, sizeof(block));
	memcpy(block, "B2LARGS1", 8);
	block[8] = n & 255; block[9] = (n >> 8) & 255; block[10] = (n >> 16) & 255; block[11] = (n >> 24) & 255;
	if (n <= sizeof(block) - B2L_CARD_ARGS_HEADER) {
		memcpy(block + B2L_CARD_ARGS_HEADER, text, n);
	}
	crc = b2l_card_args_crc((const unsigned char *)text, n);
	block[12] = crc & 255; block[13] = (crc >> 8) & 255; block[14] = (crc >> 16) & 255; block[15] = (crc >> 24) & 255;
}

static int decode(const char *text)
{
	const char *out; unsigned length;
	int status;

	make(text);
	status = b2l_card_args_decode(block, &out, &length);
	if (status == B2L_CARD_ARGS_APPLIED) {
		assert(length == strlen(text) && !memcmp(out, text, length));
	} else {
		assert(out == NULL && length == 0);
	}
	return status;
}

int main(int argc, char **argv)
{
	const char *out; unsigned length;
	char line[1024];

	if (argc == 3) {
		FILE *f = fopen(argv[1], "rb");
		assert(f && fread(block, 1, sizeof(block), f) == sizeof(block));
		fclose(f);
		assert(strlen(argv[2]) < sizeof(line));
		strcpy(line, argv[2]);
		printf("%d\n", b2l_card_args_apply(line, sizeof(line), 0, block));
		printf("%s\n", line);
		return 0;
	}
	/* zlib's check value. */
	assert(b2l_card_args_crc((const unsigned char *)"123456789", 9) == 0xcbf43926U);

	/* Blank, and things that are not a block. */
	memset(block, 0, sizeof(block));
	assert(b2l_card_args_decode(block, &out, &length) == B2L_CARD_ARGS_EMPTY);
	block[1023] = 1;
	assert(b2l_card_args_decode(block, &out, &length) == B2L_CARD_ARGS_E_MAGIC);
	memset(block, 0xff, sizeof(block));
	assert(b2l_card_args_decode(block, &out, &length) == B2L_CARD_ARGS_E_MAGIC);

	/* What the port needs to say. */
	assert(decode("b2l_gles=1") == 0);
	assert(decode("b2l_gles=1 b2l_gles_flags=256") == 0);
	assert(decode("b2l_gpu_coherency=31 b2l_gpu_pt_sh=3 b2l_gpu_idle_ms=500") == 0);
	assert(decode("b2l_diag") == 0);                        /* a bare name */
	assert(decode("b2l_x=A-b_c.d,e:f+1") == 0);

	/* Every header and padding byte is covered. */
	make("b2l_gles=1");
	for (unsigned i = 0; i < sizeof(block); i++) {
		int status;

		block[i] ^= 0x20;
		status = b2l_card_args_decode(block, &out, &length);
		assert(status != B2L_CARD_ARGS_APPLIED && status != B2L_CARD_ARGS_EMPTY);
		if (i < 8) assert(status == B2L_CARD_ARGS_E_MAGIC);
		else if (i >= 16 && i < 32) assert(status == B2L_CARD_ARGS_E_PADDING);
		else if (i >= 32 + 10) assert(status == B2L_CARD_ARGS_E_PADDING);
		else if (i >= 12 && i < 16) assert(status == B2L_CARD_ARGS_E_CRC);
		block[i] ^= 0x20;
	}
	assert(b2l_card_args_decode(block, &out, &length) == 0);
	/* Length: zero, one too many, and a length that would run off the block. */
	make("b2l_gles=1"); block[8] = 0;
	assert(b2l_card_args_decode(block, &out, &length) == B2L_CARD_ARGS_E_LENGTH);
	block[8] = (B2L_CARD_ARGS_MAX + 1) & 255; block[9] = (B2L_CARD_ARGS_MAX + 1) >> 8;
	assert(b2l_card_args_decode(block, &out, &length) == B2L_CARD_ARGS_E_LENGTH);
	block[8] = 0xff; block[9] = 0xff; block[10] = 0xff; block[11] = 0xff;
	assert(b2l_card_args_decode(block, &out, &length) == B2L_CARD_ARGS_E_LENGTH);
	assert(B2L_CARD_ARGS_HEADER + B2L_CARD_ARGS_MAX < B2L_CARD_ARGS_BLOCK);
	{
		/* Exactly the maximum is accepted. */
		char big[B2L_CARD_ARGS_MAX + 2];
		memcpy(big, "b2l_x=", 6);
		memset(big + 6, 'a', sizeof(big) - 6);
		big[B2L_CARD_ARGS_MAX] = 0;
		assert(decode(big) == 0);
		big[B2L_CARD_ARGS_MAX] = 'a'; big[B2L_CARD_ARGS_MAX + 1] = 0;
		assert(decode(big) == B2L_CARD_ARGS_E_LENGTH);
	}

	/* Characters. */
	assert(decode("b2l_gles=1\n") == B2L_CARD_ARGS_E_CHARACTER);
	assert(decode("b2l_gles=1\tb2l_x=2") == B2L_CARD_ARGS_E_CHARACTER);
	assert(decode("b2l_x=\"1\"") == B2L_CARD_ARGS_E_CHARACTER);
	assert(decode("b2l_x=a/b") == B2L_CARD_ARGS_E_CHARACTER);
	assert(decode("b2l_x=1;b2l_y=2") == B2L_CARD_ARGS_E_CHARACTER);
	assert(decode("b2l_x=\xc3\xa9") == B2L_CARD_ARGS_E_CHARACTER);
	/* Form. */
	assert(decode(" b2l_gles=1") == B2L_CARD_ARGS_E_FORMAT);
	assert(decode("b2l_gles=1 ") == B2L_CARD_ARGS_E_FORMAT);
	assert(decode("b2l_gles=1  b2l_x=2") == B2L_CARD_ARGS_E_FORMAT);
	assert(decode("b2l_gles=") == B2L_CARD_ARGS_E_FORMAT);
	assert(decode("=1") == B2L_CARD_ARGS_E_FORMAT);
	assert(decode("b2l_x=1=2") == B2L_CARD_ARGS_E_FORMAT);
	/* Names: only b2l_*, lower case, and none of XNU's own. */
	assert(decode("debug=0x14e") == B2L_CARD_ARGS_E_NAME);
	assert(decode("-v") == B2L_CARD_ARGS_E_NAME);
	assert(decode("rd=md0") == B2L_CARD_ARGS_E_NAME);
	assert(decode("cs_enforcement_disable=1") == B2L_CARD_ARGS_E_NAME);
	assert(decode("B2L_gles=1") == B2L_CARD_ARGS_E_NAME);
	assert(decode("b2l_=1") == B2L_CARD_ARGS_E_NAME);
	assert(decode("b2l=1") == B2L_CARD_ARGS_E_NAME);
	assert(decode("xb2l_gles=1") == B2L_CARD_ARGS_E_NAME);
	assert(decode("b2l_gles=1 amfi=1") == B2L_CARD_ARGS_E_NAME);
	/* Reserved: root, UFS contents, code trust, the loader's own. */
	{
		static const char *const refused[] = {
			"b2l_root_rw=0", "b2l_unsealed_root=0", "b2l_native_cache=0", "b2l_cache_reclaim=1",
			"b2l_cache_restore=1", "b2l_cache_workers=2", "b2l_ufs_read_batch=1", "b2l_pacga_keyless=0",
			"b2l_pacga_siphash=0", "b2l_arm64e_compat=0", "b2l_precompiled=0", "b2l_userspace_bootstrap=0",
			"b2l_system_log=0", "b2l_sd_log=0", "b2l_wdt_count=5", "b2l_wdt_cal=1", "b2l_run=5",
			"b2l_run_flags=1", "b2l_card_args=0", "b2l_card_args_x=1",
		};
		for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
			char two[96];
			assert(decode(refused[i]) == B2L_CARD_ARGS_E_NAME);
			snprintf(two, sizeof(two), "b2l_gles=1 %s", refused[i]);
			assert(decode(two) == B2L_CARD_ARGS_E_NAME);
		}
	}
	/* Twice: the same name, with or without a value; a longer name is another name. */
	assert(decode("b2l_gles=1 b2l_gles=0") == B2L_CARD_ARGS_E_TWICE);
	assert(decode("b2l_diag b2l_x=1 b2l_diag=1") == B2L_CARD_ARGS_E_TWICE);
	assert(decode("b2l_gles=1 b2l_gles_flags=256 b2l_gles_retry=1") == 0);

	/* Onto a command line. */
	strcpy(line, "-v rd=b2l-sd b2l_root_rw=1 b2l_run=0");
	make("b2l_gles=1 b2l_gles_flags=256");
	assert(b2l_card_args_apply(line, sizeof(line), 0, block) == 0);
	assert(!strcmp(line, "-v rd=b2l-sd b2l_root_rw=1 b2l_run=0 b2l_card_args=0 b2l_gles=1 b2l_gles_flags=256"));
	assert(b2l_card_args_find(line, &out, &length) == 0 && length == 29 && !strcmp(out, "b2l_gles=1 b2l_gles_flags=256"));
	/* A rejected or absent block leaves only the status. */
	strcpy(line, "-v b2l_gpu_ui=1");
	make("b2l_gles=1"); block[40] ^= 1;
	assert(b2l_card_args_apply(line, sizeof(line), 0, block) == B2L_CARD_ARGS_E_CRC);
	assert(!strcmp(line, "-v b2l_gpu_ui=1 b2l_card_args=4"));
	assert(b2l_card_args_find(line, &out, &length) == B2L_CARD_ARGS_E_CRC && length == 0);
	strcpy(line, "-v");
	memset(block, 0, sizeof(block));
	assert(b2l_card_args_apply(line, sizeof(line), 0, block) == B2L_CARD_ARGS_EMPTY && !strcmp(line, "-v b2l_card_args=1"));
	strcpy(line, "-v");
	assert(b2l_card_args_apply(line, sizeof(line), B2L_CARD_ARGS_NO_PARTITION, NULL) == 20 && !strcmp(line, "-v b2l_card_args=20"));
	assert(b2l_card_args_find(line, &out, &length) == 20);
	strcpy(line, "-v");
	make("b2l_gles=1");     /* a storage error wins over whatever the buffer holds */
	assert(b2l_card_args_apply(line, sizeof(line), B2L_CARD_ARGS_E_READ, block) == 22 && !strcmp(line, "-v b2l_card_args=22"));
	/* A name the fixed line already has would be ignored by XNU: refused whole. */
	strcpy(line, "-v b2l_gpu_ui=1 cpus=8");
	make("b2l_gles=1 b2l_gpu_ui=0");
	assert(b2l_card_args_apply(line, sizeof(line), 0, block) == B2L_CARD_ARGS_E_FIXED);
	assert(!strcmp(line, "-v b2l_gpu_ui=1 cpus=8 b2l_card_args=10"));
	strcpy(line, "-v b2l_gpu_ui_mode=1");   /* a longer fixed name is not the same name */
	make("b2l_gpu_ui=0");
	assert(b2l_card_args_apply(line, sizeof(line), 0, block) == 0);
	strcpy(line, "-v b2l_diag");            /* a bare fixed name counts */
	make("b2l_diag=1");
	assert(b2l_card_args_apply(line, sizeof(line), 0, block) == B2L_CARD_ARGS_E_FIXED);
	/* Room: text that does not fit is dropped with status 11; a line with no
	 * room for the status is left exactly as it was. Never past the buffer. */
	{
		char tight[64], guard[80];
		memset(guard, 0x55, sizeof(guard));
		make("b2l_gles=1 b2l_gles_flags=256");                  /* 29 characters */
		for (unsigned used = 0; used < sizeof(tight); used++) {
			int status;
			memset(guard, 0x55, sizeof(guard));
			memset(guard, 'a', used); guard[used] = 0;
			status = b2l_card_args_apply(guard, sizeof(tight), 0, block);
			for (unsigned i = sizeof(tight); i < sizeof(guard); i++) assert(guard[i] == 0x55);
			assert(strlen(guard) < sizeof(tight));
			if (used + 15 + 2 + 1 + 29 + 1 <= sizeof(tight)) assert(status == 0);
			else if (used + 15 + 2 + 1 <= sizeof(tight)) {
				assert(status == B2L_CARD_ARGS_E_SPACE && strlen(guard) == used + 17);
				assert(!strcmp(guard + used, " b2l_card_args=11"));
			} else assert(status == -1 && strlen(guard) == used);
		}
	}
	/* The marker is found only as a whole word with one or two digits. */
	assert(b2l_card_args_find("-v", &out, &length) == -1);
	assert(b2l_card_args_find("", &out, &length) == -1);
	assert(b2l_card_args_find("xb2l_card_args=0 b2l_gles=1", &out, &length) == -1);
	assert(b2l_card_args_find("b2l_card_args= x", &out, &length) == -1);
	assert(b2l_card_args_find("b2l_card_args=123", &out, &length) == -1);
	assert(b2l_card_args_find("b2l_card_args=x", &out, &length) == -1);
	assert(b2l_card_args_find("b2l_card_args=0", &out, &length) == 0 && length == 0);
	for (int status = 0; status < 30; status++) assert(b2l_card_args_status_text(status)[0]);
	puts("card arguments: PASS");
	return 0;
}
