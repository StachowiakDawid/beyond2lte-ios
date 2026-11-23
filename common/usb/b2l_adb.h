/* SPDX-License-Identifier: BSD-2-Clause
 * ADB device-side protocol for XNU on the S10+, free of kernel and USB types
 * so the host test runs it. The transport hands in whole bulk-OUT transfers
 * (a 24-byte header, then its payload in the next transfer) and sends replies
 * through a callback; commands run through another callback.
 *
 * Behaves like an Android device with ro.adb.secure=0: no AUTH. Services:
 *   shell:CMD        run CMD, stream its output, close
 *   shell:           line-based interactive shell: "b2l$ " prompt, one
 *                    command per line, "exit" closes
 *   reboot: / reboot:recovery / reboot:bootloader
 *   exec:CMD         as shell:CMD (adb exec-out)
 * A command the kernel claims as an upload (ops->upload, used by
 * `adb exec-in bootimg < boot.img`) is not run: every byte the host writes
 * to its stream is handed over, and the host's close ends it.
 * Command words themselves are the kernel's business (B2LADB.cpp).
 */
#ifndef _B2L_ADB_H
#define _B2L_ADB_H

#include <stdint.h>
#include <stddef.h>

#define B2L_ADB_CNXN 0x4e584e43u
#define B2L_ADB_OPEN 0x4e45504fu
#define B2L_ADB_OKAY 0x59414b4fu
#define B2L_ADB_CLSE 0x45534c43u
#define B2L_ADB_WRTE 0x45545257u
#define B2L_ADB_AUTH 0x48545541u

#define B2L_ADB_VERSION   0x01000001u
#define B2L_ADB_MAXDATA   4096u         /* what we send per WRTE */
#define B2L_ADB_MAXDATA_IN 16384u       /* what the host may send per WRTE: one bulk-OUT buffer */
#define B2L_ADB_STREAMS   4u
#define B2L_ADB_LINE      256u
#define B2L_ADB_OUT       16384u        /* one command's output */
#define B2L_ADB_BANNER    "device::ro.product.name=beyond2lte;ro.product.model=SM-G975F;ro.product.device=beyond2lte;"

struct b2l_adb_msg {
	uint32_t command, arg0, arg1, length, check, magic;
};

enum b2l_adb_reboot { B2L_ADB_REBOOT_NORMAL, B2L_ADB_REBOOT_RECOVERY, B2L_ADB_REBOOT_BOOTLOADER };

struct b2l_adb_ops {
	void *ctx;
	/* Send one message: header, then payload (may be NULL/0). 0 on success. */
	int (*send)(void *ctx, const struct b2l_adb_msg *msg, const void *payload);
	/* Run one command line; write at most cap bytes of output; return length. */
	size_t (*run)(void *ctx, const char *line, char *out, size_t cap);
	void (*reboot)(void *ctx, enum b2l_adb_reboot how);
	/* Optional. BEGIN with the command line: nonzero claims the stream as an
	 * upload. DATA: bytes from the host, in order. END: the host closed the
	 * stream, or the link went away (then the upload is not complete). */
	int (*upload)(void *ctx, int what, const void *data, size_t n);
};
enum { B2L_ADB_UPLOAD_BEGIN, B2L_ADB_UPLOAD_DATA, B2L_ADB_UPLOAD_END, B2L_ADB_UPLOAD_LOST };

struct b2l_adb_stream {
	uint32_t local, remote;
	int open, interactive, upload, awaiting_okay, close_after;
	size_t pending, sent;            /* output not yet acknowledged */
	char line[B2L_ADB_LINE];
	size_t line_len;
	char out[B2L_ADB_OUT];
};

struct b2l_adb {
	const struct b2l_adb_ops *ops;
	int connected;
	uint32_t next_local, host_maxdata;
	struct b2l_adb_msg header;       /* header waiting for its payload */
	int need_payload;
	struct b2l_adb_stream stream[B2L_ADB_STREAMS];
};

static inline uint32_t
b2l_adb_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint32_t
b2l_adb_checksum(const void *data, size_t n)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t sum = 0;

	for (size_t i = 0; i < n; i++) sum += p[i];
	return sum;
}

static inline int
b2l_adb_send(struct b2l_adb *a, uint32_t command, uint32_t arg0, uint32_t arg1, const void *data, size_t n)
{
	struct b2l_adb_msg m = { command, arg0, arg1, (uint32_t)n, b2l_adb_checksum(data, n), command ^ 0xffffffffu };

	return a->ops->send(a->ops->ctx, &m, n ? data : NULL);
}

static inline void
b2l_adb_init(struct b2l_adb *a, const struct b2l_adb_ops *ops)
{
	uint8_t *p = (uint8_t *)a;

	for (size_t i = 0; i < sizeof(*a); i++) p[i] = 0;
	a->ops = ops;
	a->next_local = 1;
	a->host_maxdata = B2L_ADB_MAXDATA;
}

/* Called when the USB link goes away: forget every stream. */
static inline void
b2l_adb_reset(struct b2l_adb *a)
{
	const struct b2l_adb_ops *ops = a->ops;
	for (unsigned i = 0; i < B2L_ADB_STREAMS; i++) {
		if (a->stream[i].open && a->stream[i].upload && ops->upload) ops->upload(ops->ctx, B2L_ADB_UPLOAD_LOST, NULL, 0);
	}
	b2l_adb_init(a, ops);
}

static inline struct b2l_adb_stream *
b2l_adb_find(struct b2l_adb *a, uint32_t local)
{
	for (unsigned i = 0; i < B2L_ADB_STREAMS; i++) {
		if (a->stream[i].open && a->stream[i].local == local) return &a->stream[i];
	}
	return NULL;
}

/* Send the next chunk of pending output, or the close if it is all out. */
static inline void
b2l_adb_pump(struct b2l_adb *a, struct b2l_adb_stream *s)
{
	if (s->awaiting_okay) return;
	if (s->sent < s->pending) {
		size_t chunk = s->pending - s->sent, max = a->host_maxdata < B2L_ADB_MAXDATA ? a->host_maxdata : B2L_ADB_MAXDATA;
		if (chunk > max) chunk = max;
		b2l_adb_send(a, B2L_ADB_WRTE, s->local, s->remote, s->out + s->sent, chunk);
		s->sent += chunk;
		s->awaiting_okay = 1;
		return;
	}
	s->pending = s->sent = 0;
	if (s->close_after) {
		b2l_adb_send(a, B2L_ADB_CLSE, s->local, s->remote, NULL, 0);
		s->open = 0;
	}
}

static inline void
b2l_adb_output(struct b2l_adb *a, struct b2l_adb_stream *s, const char *text, size_t n)
{
	if (n > B2L_ADB_OUT - s->pending) n = B2L_ADB_OUT - s->pending;
	for (size_t i = 0; i < n; i++) s->out[s->pending + i] = text[i];
	s->pending += n;
	b2l_adb_pump(a, s);
}

static inline size_t
b2l_adb_strlen(const char *s, size_t cap)
{
	size_t n = 0;
	while (n < cap && s[n]) n++;
	return n;
}

static inline int
b2l_adb_prefix(const char *s, size_t n, const char *p)
{
	size_t i = 0;
	for (; p[i]; i++) if (i >= n || s[i] != p[i]) return 0;
	return 1;
}

/* Run a command into the stream's output buffer (pending output must be empty). */
static inline void
b2l_adb_run(struct b2l_adb *a, struct b2l_adb_stream *s, const char *line)
{
	size_t n = a->ops->run(a->ops->ctx, line, s->out + s->pending, B2L_ADB_OUT - s->pending);
	if (n > B2L_ADB_OUT - s->pending) n = B2L_ADB_OUT - s->pending;
	s->pending += n;
}

static inline void
b2l_adb_open(struct b2l_adb *a, uint32_t remote, const char *dest, size_t n)
{
	struct b2l_adb_stream *s = NULL;
	char cmd[B2L_ADB_LINE];
	enum b2l_adb_reboot how = B2L_ADB_REBOOT_NORMAL;
	int reboot = 0;

	n = b2l_adb_strlen(dest, n);
	if (b2l_adb_prefix(dest, n, "reboot:")) {
		reboot = 1;
		if (b2l_adb_prefix(dest, n, "reboot:recovery")) how = B2L_ADB_REBOOT_RECOVERY;
		else if (b2l_adb_prefix(dest, n, "reboot:bootloader")) how = B2L_ADB_REBOOT_BOOTLOADER;
	} else if (!b2l_adb_prefix(dest, n, "shell:") && !b2l_adb_prefix(dest, n, "exec:")) {
		b2l_adb_send(a, B2L_ADB_CLSE, 0, remote, NULL, 0);       /* unknown service */
		return;
	}
	for (unsigned i = 0; i < B2L_ADB_STREAMS; i++) {
		if (!a->stream[i].open) { s = &a->stream[i]; break; }
	}
	if (s == NULL) {
		b2l_adb_send(a, B2L_ADB_CLSE, 0, remote, NULL, 0);
		return;
	}
	uint8_t *z = (uint8_t *)s;
	for (size_t i = 0; i < sizeof(*s); i++) z[i] = 0;
	s->open = 1;
	s->local = a->next_local++;
	if (!a->next_local) a->next_local = 1;
	s->remote = remote;
	b2l_adb_send(a, B2L_ADB_OKAY, s->local, s->remote, NULL, 0);
	if (reboot) {
		b2l_adb_send(a, B2L_ADB_CLSE, s->local, s->remote, NULL, 0);
		s->open = 0;
		a->ops->reboot(a->ops->ctx, how);
		return;
	}
	size_t skip = b2l_adb_prefix(dest, n, "shell:") ? 6 : 5, len = n - skip;
	if (len == 0) {
		s->interactive = 1;
		b2l_adb_output(a, s, "b2l$ ", 5);
		return;
	}
	if (len >= sizeof(cmd)) len = sizeof(cmd) - 1;
	for (size_t i = 0; i < len; i++) cmd[i] = dest[skip + i];
	cmd[len] = 0;
	if (a->ops->upload && a->ops->upload(a->ops->ctx, B2L_ADB_UPLOAD_BEGIN, cmd, len)) {
		s->upload = 1;                   /* the host writes, then closes */
		return;
	}
	s->close_after = 1;
	b2l_adb_run(a, s, cmd);
	b2l_adb_pump(a, s);
}

/* Bytes typed into an interactive shell: run each complete line. */
static inline void
b2l_adb_typed(struct b2l_adb *a, struct b2l_adb_stream *s, const uint8_t *data, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		char c = (char)data[i];
		if (c == '\r') continue;
		if (c != '\n') {
			if (s->line_len + 1 < B2L_ADB_LINE) s->line[s->line_len++] = c;
			continue;
		}
		s->line[s->line_len] = 0;
		s->line_len = 0;
		if (b2l_adb_prefix(s->line, B2L_ADB_LINE, "exit") && (s->line[4] == 0 || s->line[4] == ' ')) {
			s->close_after = 1;
		} else if (s->line[0]) {
			b2l_adb_run(a, s, s->line);
		}
		if (!s->close_after) {
			size_t room = B2L_ADB_OUT - s->pending;
			const char *prompt = "b2l$ ";
			for (size_t k = 0; k < 5 && k < room; k++) s->out[s->pending++] = prompt[k];
		}
	}
	b2l_adb_pump(a, s);
}

/*
 * Feed one bulk-OUT transfer. A header announcing a payload makes the next
 * transfer that payload. Returns 0, or -1 for a malformed transfer (dropped).
 */
static inline int
b2l_adb_receive(struct b2l_adb *a, const uint8_t *data, size_t n)
{
	const uint8_t *payload = NULL;
	struct b2l_adb_msg m;

	if (a->need_payload) {
		m = a->header;
		a->need_payload = 0;
		if (n != m.length) return -1;
		payload = data;
	} else {
		if (n < 24) return -1;
		m.command = b2l_adb_le32(data); m.arg0 = b2l_adb_le32(data + 4); m.arg1 = b2l_adb_le32(data + 8);
		m.length = b2l_adb_le32(data + 12); m.check = b2l_adb_le32(data + 16); m.magic = b2l_adb_le32(data + 20);
		if (m.magic != (m.command ^ 0xffffffffu) || m.length > 1024u * 1024u) return -1;
		if (m.length) {
			if (n >= 24 + m.length) {
				payload = data + 24;     /* header and payload in one transfer */
			} else {
				a->header = m;
				a->need_payload = 1;
				return 0;
			}
		}
	}
	switch (m.command) {
	case B2L_ADB_CNXN:
		b2l_adb_reset(a);
		a->connected = 1;
		a->host_maxdata = m.arg1 ? m.arg1 : B2L_ADB_MAXDATA;
		b2l_adb_send(a, B2L_ADB_CNXN, B2L_ADB_VERSION, B2L_ADB_MAXDATA_IN, B2L_ADB_BANNER, sizeof(B2L_ADB_BANNER) - 1);
		return 0;
	case B2L_ADB_OPEN:
		if (!a->connected || !payload) return -1;
		b2l_adb_open(a, m.arg0, (const char *)payload, m.length);
		return 0;
	case B2L_ADB_OKAY: {
		struct b2l_adb_stream *s = b2l_adb_find(a, m.arg1);
		if (s) { s->awaiting_okay = 0; b2l_adb_pump(a, s); }
		return 0;
	}
	case B2L_ADB_WRTE: {
		struct b2l_adb_stream *s = b2l_adb_find(a, m.arg1);
		if (!s) return 0;
		b2l_adb_send(a, B2L_ADB_OKAY, s->local, s->remote, NULL, 0);
		if (s->upload && payload) a->ops->upload(a->ops->ctx, B2L_ADB_UPLOAD_DATA, payload, m.length);
		else if (s->interactive && payload) b2l_adb_typed(a, s, payload, m.length);
		return 0;
	}
	case B2L_ADB_CLSE: {
		struct b2l_adb_stream *s = b2l_adb_find(a, m.arg1);
		if (s) {
			if (s->upload) a->ops->upload(a->ops->ctx, B2L_ADB_UPLOAD_END, NULL, 0);
			if (!s->close_after) b2l_adb_send(a, B2L_ADB_CLSE, s->local, s->remote, NULL, 0);
			s->open = 0;
		}
		return 0;
	}
	default:
		return 0;                                 /* AUTH and others: ignored */
	}
}

#endif /* _B2L_ADB_H */
