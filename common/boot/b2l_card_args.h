/* SPDX-License-Identifier: BSD-2-Clause
 * Extra boot arguments from the SD card.
 *
 * The loader's command line is compiled in, and a boot from the card runs no
 * test plan, so an experiment that needs one more argument needed a firmware
 * rebuild. The card may carry a small GPT partition named b2largs whose first
 * 1024 bytes hold a block of text that the loader checks and appends:
 *
 *      0  "B2LARGS1"
 *      8  u32 length of the text, 1..B2L_CARD_ARGS_MAX   (little endian)
 *     12  u32 CRC-32 (IEEE, as zlib) of the text
 *     16  16 zero bytes
 *     32  the text; every byte after it, up to 1024, is zero
 *
 * A block of 1024 zero bytes means "no arguments". The text is one line:
 * arguments separated by single spaces, each `name` or `name=value`.
 *   name   b2l_ followed by a-z, 0-9 and _ (so nothing of XNU's own)
 *   value  one or more of A-Z a-z 0-9 _ . , : + -
 * Refused names: those the loader owns and those that decide where the root
 * is, what is written to UFS or how code is trusted (the table below), any
 * name already on the compiled-in line (XNU takes the first match, so the
 * card could not change it anyway), and a name given twice.
 *
 * Nothing here writes to the card; scripts/b2l-bootargs.py writes the block
 * from another system. The loader always appends ` b2l_card_args=<status>`
 * when a card was handed over, then the text if the status is 0, so the
 * kernel can say in its log what happened (b2l_card_args_describe).
 *
 * Shared by the loader, the kernel and tests/card_args_test.c: no library
 * calls, no kernel or firmware types.
 */
#ifndef B2L_CARD_ARGS_H
#define B2L_CARD_ARGS_H

#define B2L_CARD_ARGS_BLOCK   1024U
#define B2L_CARD_ARGS_HEADER  32U
#define B2L_CARD_ARGS_MAX     400U
#define B2L_CARD_ARGS_MARKER  "b2l_card_args"

enum {
	B2L_CARD_ARGS_APPLIED = 0,
	B2L_CARD_ARGS_EMPTY = 1,        /* the block is all zero */
	B2L_CARD_ARGS_E_MAGIC = 2,
	B2L_CARD_ARGS_E_LENGTH = 3,
	B2L_CARD_ARGS_E_CRC = 4,
	B2L_CARD_ARGS_E_PADDING = 5,    /* reserved or trailing bytes not zero */
	B2L_CARD_ARGS_E_CHARACTER = 6,
	B2L_CARD_ARGS_E_FORMAT = 7,     /* spacing, empty name or value */
	B2L_CARD_ARGS_E_NAME = 8,       /* not b2l_*, or a refused name */
	B2L_CARD_ARGS_E_TWICE = 9,
	B2L_CARD_ARGS_E_FIXED = 10,     /* already on the compiled-in line */
	B2L_CARD_ARGS_E_SPACE = 11,     /* does not fit the command line */
	/* Set by the loader's storage code, not by the block. */
	B2L_CARD_ARGS_NO_PARTITION = 20,
	B2L_CARD_ARGS_E_PARTITIONS = 21, /* more than one b2largs, or too small */
	B2L_CARD_ARGS_E_READ = 22,
};

static inline const char *
b2l_card_args_status_text(int status)
{
	switch (status) {
	case B2L_CARD_ARGS_APPLIED:      return "applied";
	case B2L_CARD_ARGS_EMPTY:        return "none set (block is blank)";
	case B2L_CARD_ARGS_E_MAGIC:      return "rejected: no B2LARGS1 block";
	case B2L_CARD_ARGS_E_LENGTH:     return "rejected: length";
	case B2L_CARD_ARGS_E_CRC:        return "rejected: checksum";
	case B2L_CARD_ARGS_E_PADDING:    return "rejected: bytes outside the text are not zero";
	case B2L_CARD_ARGS_E_CHARACTER:  return "rejected: character not allowed";
	case B2L_CARD_ARGS_E_FORMAT:     return "rejected: not single-spaced name[=value] words";
	case B2L_CARD_ARGS_E_NAME:       return "rejected: a name is not b2l_* or is reserved";
	case B2L_CARD_ARGS_E_TWICE:      return "rejected: a name is given twice";
	case B2L_CARD_ARGS_E_FIXED:      return "rejected: a name is already on the loader's line";
	case B2L_CARD_ARGS_E_SPACE:      return "rejected: the command line is full";
	case B2L_CARD_ARGS_NO_PARTITION: return "the card has no b2largs partition";
	case B2L_CARD_ARGS_E_PARTITIONS: return "rejected: more than one b2largs partition, or one under 4 KiB";
	case B2L_CARD_ARGS_E_READ:       return "rejected: the partition could not be read";
	default:                         return "unknown status";
	}
}

static inline unsigned
b2l_card_args_crc(const unsigned char *data, unsigned length)
{
	unsigned crc = 0xffffffffU;

	for (unsigned i = 0; i < length; i++) {
		crc ^= data[i];
		for (unsigned bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
		}
	}
	return ~crc & 0xffffffffU;
}

static inline unsigned
b2l_card_args_strlen(const char *text)
{
	unsigned n = 0;

	while (text[n]) {
		n++;
	}
	return n;
}

/* Does [name, name + length) start with the whole of prefix? */
static inline int
b2l_card_args_prefix(const char *name, unsigned length, const char *prefix)
{
	unsigned n = b2l_card_args_strlen(prefix);

	if (length < n) {
		return 0;
	}
	for (unsigned i = 0; i < n; i++) {
		if (name[i] != prefix[i]) {
			return 0;
		}
	}
	return 1;
}

/* Names the card may not set, by prefix. The root, UFS contents and code
 * trust stay what the firmware image says; the last three are the loader's. */
static inline int
b2l_card_args_reserved(const char *name, unsigned length)
{
	static const char *const prefixes[] = {
		"b2l_root", "b2l_unsealed", "b2l_native_cache", "b2l_cache_", "b2l_ufs_",
		"b2l_pacga", "b2l_arm64e", "b2l_precompiled", "b2l_userspace_bootstrap",
		"b2l_system_log", "b2l_sd_log",
		"b2l_wdt_", "b2l_run", B2L_CARD_ARGS_MARKER,
	};

	for (unsigned i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		if (b2l_card_args_prefix(name, length, prefixes[i])) {
			return 1;
		}
	}
	return 0;
}

static inline int
b2l_card_args_name_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

static inline int
b2l_card_args_value_char(char c)
{
	return b2l_card_args_name_char(c) || (c >= 'A' && c <= 'Z') || c == '.' || c == ',' ||
	       c == ':' || c == '+' || c == '-';
}

/* Is the name [name, name + length) the name of a word on line? A word of
 * the line is anything between separators; its name ends at '='. */
static inline int
b2l_card_args_on_line(const char *line, unsigned line_length, const char *name, unsigned length)
{
	unsigned at = 0;

	while (at < line_length) {
		unsigned start, end;

		while (at < line_length && (line[at] == ' ' || line[at] == '\t')) {
			at++;
		}
		start = at;
		while (at < line_length && line[at] != ' ' && line[at] != '\t') {
			at++;
		}
		end = start;
		while (end < at && line[end] != '=') {
			end++;
		}
		if (end - start == length && length) {
			unsigned i = 0;

			while (i < length && line[start + i] == name[i]) {
				i++;
			}
			if (i == length) {
				return 1;
			}
		}
	}
	return 0;
}

/* The rules for the text alone. 0 or a B2L_CARD_ARGS_E_ code. */
static inline int
b2l_card_args_check_text(const char *text, unsigned length)
{
	unsigned at = 0;

	if (length == 0 || length > B2L_CARD_ARGS_MAX) {
		return B2L_CARD_ARGS_E_LENGTH;
	}
	for (unsigned i = 0; i < length; i++) {
		if (text[i] != ' ' && text[i] != '=' && !b2l_card_args_value_char(text[i])) {
			return B2L_CARD_ARGS_E_CHARACTER;
		}
	}
	while (at < length) {
		unsigned start = at, name_end, end;

		while (at < length && text[at] != ' ') {
			at++;
		}
		end = at;
		name_end = start;
		while (name_end < end && text[name_end] != '=') {
			name_end++;
		}
		if (end == start || name_end == start) {
			return B2L_CARD_ARGS_E_FORMAT;          /* two spaces, a leading space, "=x" */
		}
		for (unsigned i = start; i < name_end; i++) {
			if (!b2l_card_args_name_char(text[i])) {
				return B2L_CARD_ARGS_E_NAME;
			}
		}
		if (!b2l_card_args_prefix(text + start, name_end - start, "b2l_") || name_end - start < 5 ||
		    b2l_card_args_reserved(text + start, name_end - start)) {
			return B2L_CARD_ARGS_E_NAME;
		}
		if (name_end < end) {
			if (name_end + 1 == end) {
				return B2L_CARD_ARGS_E_FORMAT;  /* "name=" */
			}
			for (unsigned i = name_end + 1; i < end; i++) {
				if (text[i] == '=') {
					return B2L_CARD_ARGS_E_FORMAT;
				}
			}
		}
		if (b2l_card_args_on_line(text, start, text + start, name_end - start)) {
			return B2L_CARD_ARGS_E_TWICE;
		}
		if (at < length) {
			at++;                                   /* the one space */
			if (at == length) {
				return B2L_CARD_ARGS_E_FORMAT;  /* trailing space */
			}
		}
	}
	return 0;
}

/* Check a block as read from the partition. On B2L_CARD_ARGS_APPLIED, *text
 * points into the block and *length is its size (not terminated). */
static inline int
b2l_card_args_decode(const unsigned char block[B2L_CARD_ARGS_BLOCK], const char **text, unsigned *length)
{
	static const char magic[8] = { 'B', '2', 'L', 'A', 'R', 'G', 'S', '1' };
	unsigned any = 0, n, crc;

	*text = (const char *)0;
	*length = 0;
	for (unsigned i = 0; i < B2L_CARD_ARGS_BLOCK; i++) {
		any |= block[i];
	}
	if (!any) {
		return B2L_CARD_ARGS_EMPTY;
	}
	for (unsigned i = 0; i < 8; i++) {
		if (block[i] != (unsigned char)magic[i]) {
			return B2L_CARD_ARGS_E_MAGIC;
		}
	}
	n = (unsigned)block[8] | (unsigned)block[9] << 8 | (unsigned)block[10] << 16 | (unsigned)block[11] << 24;
	crc = (unsigned)block[12] | (unsigned)block[13] << 8 | (unsigned)block[14] << 16 | (unsigned)block[15] << 24;
	if (n == 0 || n > B2L_CARD_ARGS_MAX) {
		return B2L_CARD_ARGS_E_LENGTH;
	}
	for (unsigned i = 16; i < B2L_CARD_ARGS_HEADER; i++) {
		if (block[i]) {
			return B2L_CARD_ARGS_E_PADDING;
		}
	}
	for (unsigned i = B2L_CARD_ARGS_HEADER + n; i < B2L_CARD_ARGS_BLOCK; i++) {
		if (block[i]) {
			return B2L_CARD_ARGS_E_PADDING;
		}
	}
	if (b2l_card_args_crc(block + B2L_CARD_ARGS_HEADER, n) != crc) {
		return B2L_CARD_ARGS_E_CRC;
	}
	crc = (unsigned)b2l_card_args_check_text((const char *)block + B2L_CARD_ARGS_HEADER, n);
	if (crc) {
		return (int)crc;
	}
	*text = (const char *)block + B2L_CARD_ARGS_HEADER;
	*length = n;
	return B2L_CARD_ARGS_APPLIED;
}

/*
 * Finish the command line. storage is 0 when block holds the partition's
 * first 1024 bytes, else one of the loader's storage codes (block unused).
 * Appends " b2l_card_args=<status>" and, for status 0, " <text>". Returns
 * the status that was written, or -1 if not even the marker fitted (line
 * unchanged). The line is terminated on every path.
 */
static inline int
b2l_card_args_apply(char *line, unsigned capacity, int storage, const unsigned char *block)
{
	static const char marker[] = " " B2L_CARD_ARGS_MARKER "=";
	const char *text = (const char *)0;
	unsigned length = 0, used = b2l_card_args_strlen(line), at;
	int status = storage ? storage : b2l_card_args_decode(block, &text, &length);

	if (status == B2L_CARD_ARGS_APPLIED) {
		/* A name on the fixed line would not take effect: say so. */
		for (unsigned start = 0; start < length;) {
			unsigned end = start, name_end;

			while (end < length && text[end] != ' ') {
				end++;
			}
			name_end = start;
			while (name_end < end && text[name_end] != '=') {
				name_end++;
			}
			if (b2l_card_args_on_line(line, used, text + start, name_end - start)) {
				status = B2L_CARD_ARGS_E_FIXED;
				break;
			}
			start = end + 1;
		}
	}
	/* marker, up to two digits, a space, the text, the terminator */
	if (status == B2L_CARD_ARGS_APPLIED && used + sizeof(marker) - 1 + 2 + 1 + length + 1 > capacity) {
		status = B2L_CARD_ARGS_E_SPACE;
	}
	if (status < 0 || status > 99 || used + sizeof(marker) - 1 + 2 + 1 > capacity) {
		return -1;
	}
	at = used;
	for (unsigned i = 0; i < sizeof(marker) - 1; i++) {
		line[at++] = marker[i];
	}
	if (status >= 10) {
		line[at++] = (char)('0' + status / 10);
	}
	line[at++] = (char)('0' + status % 10);
	if (status == B2L_CARD_ARGS_APPLIED) {
		line[at++] = ' ';
		for (unsigned i = 0; i < length; i++) {
			line[at++] = text[i];
		}
	}
	line[at] = 0;
	return status;
}

/*
 * For the kernel log: find the marker on a command line. Returns the status,
 * or -1 if the loader left no marker (no card, or an older loader). For
 * status 0, *text and *length give what followed the marker: the card's
 * arguments, which the loader appends last.
 */
static inline int
b2l_card_args_find(const char *line, const char **text, unsigned *length)
{
	static const char marker[] = B2L_CARD_ARGS_MARKER "=";
	unsigned n = b2l_card_args_strlen(line), at = 0;

	*text = line + n;
	*length = 0;
	while (at < n) {
		unsigned start;

		while (at < n && (line[at] == ' ' || line[at] == '\t')) {
			at++;
		}
		start = at;
		while (at < n && line[at] != ' ' && line[at] != '\t') {
			at++;
		}
		if (b2l_card_args_prefix(line + start, at - start, marker)) {
			unsigned digits = start + sizeof(marker) - 1;
			int status = 0;

			if (digits == at || at - digits > 2) {
				return -1;
			}
			for (unsigned i = digits; i < at; i++) {
				if (line[i] < '0' || line[i] > '9') {
					return -1;
				}
				status = status * 10 + (line[i] - '0');
			}
			if (status == B2L_CARD_ARGS_APPLIED && at < n) {
				*text = line + at + 1;
				*length = n - at - 1;
			}
			return status;
		}
	}
	return -1;
}

#endif /* B2L_CARD_ARGS_H */
