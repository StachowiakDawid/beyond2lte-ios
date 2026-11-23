/* SPDX-License-Identifier: BSD-2-Clause
 * The BCM4375's firmware as a Wi-Fi station, on top of b2l_msgbuf.h: third
 * and fourth Wi-Fi milestones.
 *
 *   up      MAC address, firmware version, regulatory blob, country, events,
 *           interface up
 *   scan    one active scan of all channels; the results as a table
 *   join    WPA2-PSK (the firmware's own supplicant does the handshake; it
 *           is given the PMK, computed here from the passphrase), WPA3-SAE
 *           (the firmware is given the password) or an open network.
 *           Samsung's firmware for this phone (18.41.117) has no supplicant:
 *           it refuses sup_wpa and wpa_ie with -23, so a WPA2 join fails
 *           there until the handshake is done on the host
 *   frames  Ethernet frames out through the flow ring, in through the
 *           rx-complete ring; an upcall for the operating system's stack
 *   ip      a very small IPv4 end point of our own: it resolves and
 *           answers ARP, sends ICMP echo requests and matches the replies
 *           (`wifi ping`), and, while the operating system's stack does not
 *           own the address, answers echo requests itself
 *
 * Command numbers, iovar names and structure layouts are the firmware's
 * interface as Linux's brcmfmac uses it. The passphrase is never logged and
 * is wiped from this file's buffers as soon as the firmware has it.
 *
 * No locking in here: the caller serializes every entry point, and the
 * upcalls arrive inside those calls.
 */
#ifndef B2L_WL_H
#define B2L_WL_H
#include "b2l_msgbuf.h"

#define WLC_UP                2u
#define WLC_SET_INFRA         20u
#define WLC_SET_SSID          26u
#define WLC_DISASSOC          52u
#define WLC_SET_PM            86u
#define WLC_GET_RSSI          127u
#define WLC_SET_SCAN_CHANNEL_TIME 185u
#define WLC_SET_SCAN_UNASSOC_TIME 187u
#define WLC_GET_VAR           262u
#define WLC_SET_VAR           263u
#define WLC_SET_WSEC_PMK      268u

#define WL_E_SET_SSID         0u
#define WL_E_AUTH             3u
#define WL_E_DEAUTH           5u
#define WL_E_DEAUTH_IND       6u
#define WL_E_ASSOC            7u
#define WL_E_DISASSOC         11u
#define WL_E_DISASSOC_IND     12u
#define WL_E_LINK             16u
#define WL_E_PSK_SUP          46u
#define WL_E_IF               54u
#define WL_E_ESCAN_RESULT     69u
#define WL_E_MASK_BYTES       27u          /* the length brcmfmac uses with this firmware family */
#define WL_STATUS_PARTIAL     8u
#define WL_SUP_KEYED          6u

#define WL_SEC_PRIVACY        0x01u
#define WL_SEC_WPA1           0x02u
#define WL_SEC_PSK            0x04u
#define WL_SEC_SAE            0x08u
#define WL_SEC_EAP            0x10u
#define WL_SEC_RSN            0x20u

#define B2L_WL_BSS_MAX        48u
#define B2L_WL_SCAN_MS        12000u
#define B2L_WL_JOIN_MS        15000u
#define B2L_WL_CLM_CHUNK      1400u

struct b2l_wl_bss {
	uint8_t bssid[6], ssid_len, channel, security;
	int16_t rssi;
	char ssid[33];
};

struct b2l_wl {
	struct b2l_mb mb;
	uint8_t io[B2L_MB_CTL_BYTES];
	uint8_t mac[6];
	bool up, scan_v2;
	/* scan */
	bool scanning, scan_done;
	uint32_t scan_status, scan_events;
	unsigned nbss;
	struct b2l_wl_bss bss[B2L_WL_BSS_MAX];
	/* connection */
	bool joining, assoc_ok, keyed, link, join_failed, secured;
	uint32_t fail_event, fail_status, fail_reason;
	uint8_t bssid[6], ssid_len;
	char ssid[33];
	/* our own IPv4 end point; addresses in host byte order */
	uint32_t ip, mask, gw;
	bool answer;                 /* echo requests and ARP for `ip` are answered here */
	struct { uint32_t ip; uint8_t mac[6]; bool valid; } arp[4];
	uint16_t ping_id, ping_seq;
	bool ping_got;
	uint32_t echo_answered, arp_answered;
	/* to the operating system */
	void *os_ctx;
	void (*os_rx)(void *ctx, const uint8_t *frame, uint32_t len);
	void (*os_link)(void *ctx, bool up);
};

#define b2l_wl_log(w, ...) b2l_mb_log(&(w)->mb, __VA_ARGS__)

static inline uint32_t
b2l_wl_strlen(const char *s)
{
	uint32_t n = 0;

	while (s[n]) {
		n++;
	}
	return n;
}

static inline void
b2l_wl_wipe(void *p, uint32_t n)
{
	volatile uint8_t *b = (volatile uint8_t *)p;

	while (n--) {
		*b++ = 0;
	}
}

/* ---- SHA-1, HMAC, PBKDF2: the WPA2 passphrase to its 32-byte PMK ---------- */

struct b2l_sha1 {
	uint32_t h[5];
	uint64_t bytes;
	uint8_t block[64];
};

static inline void
b2l_sha1_block(struct b2l_sha1 *s, const uint8_t *p)
{
	uint32_t w[80], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];

	for (unsigned i = 0; i < 16; i++) {
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	}
	for (unsigned i = 16; i < 80; i++) {
		uint32_t x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
		w[i] = x << 1 | x >> 31;
	}
	for (unsigned i = 0; i < 80; i++) {
		uint32_t f = i < 20 ? ((b & c) | (~b & d)) + 0x5a827999u : i < 40 ? (b ^ c ^ d) + 0x6ed9eba1u :
		    i < 60 ? ((b & c) | (b & d) | (c & d)) + 0x8f1bbcdcu : (b ^ c ^ d) + 0xca62c1d6u;
		uint32_t t = (a << 5 | a >> 27) + f + e + w[i];
		e = d;
		d = c;
		c = b << 30 | b >> 2;
		b = a;
		a = t;
	}
	s->h[0] += a;
	s->h[1] += b;
	s->h[2] += c;
	s->h[3] += d;
	s->h[4] += e;
}

static inline void
b2l_sha1_init(struct b2l_sha1 *s)
{
	s->h[0] = 0x67452301u;
	s->h[1] = 0xefcdab89u;
	s->h[2] = 0x98badcfeu;
	s->h[3] = 0x10325476u;
	s->h[4] = 0xc3d2e1f0u;
	s->bytes = 0;
}

static inline void
b2l_sha1_update(struct b2l_sha1 *s, const uint8_t *p, uint32_t n)
{
	unsigned have = (unsigned)(s->bytes & 63);

	s->bytes += n;
	while (n--) {
		s->block[have++] = *p++;
		if (have == 64) {
			b2l_sha1_block(s, s->block);
			have = 0;
		}
	}
}

static inline void
b2l_sha1_final(struct b2l_sha1 *s, uint8_t out[20])
{
	uint64_t bits = s->bytes * 8;
	uint8_t pad = 0x80, zero = 0, length[8];

	for (unsigned i = 0; i < 8; i++) {
		length[i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	b2l_sha1_update(s, &pad, 1);
	while ((s->bytes & 63) != 56) {
		b2l_sha1_update(s, &zero, 1);
	}
	b2l_sha1_update(s, length, 8);
	for (unsigned i = 0; i < 20; i++) {
		out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
	}
}

struct b2l_hmac_sha1 {
	struct b2l_sha1 inner, outer;        /* after the key block */
};

static inline void
b2l_hmac_sha1_key(struct b2l_hmac_sha1 *h, const uint8_t *key, uint32_t n)
{
	uint8_t block[64], digest[20];

	if (n > 64) {
		struct b2l_sha1 s;
		b2l_sha1_init(&s);
		b2l_sha1_update(&s, key, n);
		b2l_sha1_final(&s, digest);
		key = digest;
		n = 20;
	}
	for (unsigned pass = 0; pass < 2; pass++) {
		struct b2l_sha1 *s = pass ? &h->outer : &h->inner;
		for (unsigned i = 0; i < 64; i++) {
			block[i] = (uint8_t)((i < n ? key[i] : 0) ^ (pass ? 0x5c : 0x36));
		}
		b2l_sha1_init(s);
		b2l_sha1_update(s, block, 64);
	}
	b2l_wl_wipe(block, sizeof(block));
	b2l_wl_wipe(digest, sizeof(digest));
}

static inline void
b2l_hmac_sha1(const struct b2l_hmac_sha1 *h, const uint8_t *a, uint32_t an, const uint8_t *b, uint32_t bn, uint8_t out[20])
{
	struct b2l_sha1 s = h->inner;

	b2l_sha1_update(&s, a, an);
	b2l_sha1_update(&s, b, bn);
	b2l_sha1_final(&s, out);
	s = h->outer;
	b2l_sha1_update(&s, out, 20);
	b2l_sha1_final(&s, out);
}

/* PBKDF2-HMAC-SHA1(passphrase, ssid, 4096 rounds, 32 bytes): IEEE 802.11i. */
static inline void
b2l_wl_pmk(const char *passphrase, uint32_t pass_len, const uint8_t *ssid, uint32_t ssid_len, uint8_t pmk[32])
{
	struct b2l_hmac_sha1 h;
	uint8_t u[20], t[20];

	b2l_hmac_sha1_key(&h, (const uint8_t *)passphrase, pass_len);
	for (uint32_t block = 1; block <= 2; block++) {
		uint8_t counter[4] = { 0, 0, 0, (uint8_t)block };
		b2l_hmac_sha1(&h, ssid, ssid_len, counter, 4, u);
		for (unsigned i = 0; i < 20; i++) {
			t[i] = u[i];
		}
		for (unsigned round = 1; round < 4096; round++) {
			b2l_hmac_sha1(&h, u, 20, NULL, 0, u);
			for (unsigned i = 0; i < 20; i++) {
				t[i] ^= u[i];
			}
		}
		for (unsigned i = 0; i < (block == 1 ? 20u : 12u); i++) {
			pmk[(block - 1) * 20 + i] = t[i];
		}
	}
	b2l_wl_wipe(&h, sizeof(h));
	b2l_wl_wipe(u, sizeof(u));
	b2l_wl_wipe(t, sizeof(t));
}

/* ---- commands and iovars ------------------------------------------------------ */

/* 0, a negative BCME code from the firmware, or a B2L_MB_E_ code. */
static inline int
b2l_wl_cmd(struct b2l_wl *w, uint32_t cmd, uint8_t *buf, uint32_t in, uint32_t cap)
{
	int fw = 0, error = b2l_mb_ioctl(&w->mb, cmd, buf, in, cap, &fw);

	return error ? error : fw;
}

static inline int
b2l_wl_cmd_int(struct b2l_wl *w, uint32_t cmd, uint32_t value)
{
	uint8_t v[4];

	b2l_mb_put32(v, value);
	return b2l_wl_cmd(w, cmd, v, 4, 0);
}

/* "name\0" then the data, as one SET_VAR; w->io is the buffer. */
static inline int
b2l_wl_set(struct b2l_wl *w, const char *name, const void *data, uint32_t n)
{
	uint32_t at = b2l_wl_strlen(name) + 1;

	if (at + n > sizeof(w->io)) {
		return B2L_MB_E_ARG;
	}
	for (uint32_t i = 0; i < at; i++) {
		w->io[i] = (uint8_t)name[i];
	}
	for (uint32_t i = 0; i < n; i++) {
		w->io[at + i] = ((const uint8_t *)data)[i];
	}
	return b2l_wl_cmd(w, WLC_SET_VAR, w->io, at + n, 0);
}

static inline int
b2l_wl_set_int(struct b2l_wl *w, const char *name, uint32_t value)
{
	uint8_t v[4];

	b2l_mb_put32(v, value);
	return b2l_wl_set(w, name, v, 4);
}

/* The answer (cap bytes at most) is left at w->io. */
static inline int
b2l_wl_get(struct b2l_wl *w, const char *name, uint32_t cap)
{
	uint32_t at = b2l_wl_strlen(name) + 1;

	if (at > sizeof(w->io) || cap > sizeof(w->io)) {
		return B2L_MB_E_ARG;
	}
	for (uint32_t i = 0; i < sizeof(w->io) && i < (at > cap ? at : cap); i++) {
		w->io[i] = i < at ? (uint8_t)name[i] : 0;
	}
	return b2l_wl_cmd(w, WLC_GET_VAR, w->io, at, cap);
}

static inline const char *
b2l_wl_error(int error)
{
	switch (error) {
	case 0: return "ok";
	case B2L_MB_E_DEAD: return "the firmware or the link is gone";
	case B2L_MB_E_FULL: return "the control ring is full";
	case B2L_MB_E_TIMEOUT: return "no answer within 2 s";
	case B2L_MB_E_ARG: return "argument too long";
	case -2: return "firmware: bad argument (BCME_BADARG)";
	case -4: return "firmware: not up (BCME_NOTUP)";
	case -5: return "firmware: not down (BCME_NOTDOWN)";
	case -14: return "firmware: buffer too short (BCME_BUFTOOSHORT)";
	case -16: return "firmware: busy (BCME_BUSY)";
	case -23: return "firmware: unsupported (BCME_UNSUPPORTED)";
	case -29: return "firmware: bad range (BCME_RANGE)";
	default: return error > -1000 ? "firmware error (BCME code)" : "error";
	}
}

/* ---- events ------------------------------------------------------------------- */

static inline uint32_t
b2l_wl_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static inline uint32_t
b2l_wl_be16(const uint8_t *p)
{
	return (uint32_t)p[0] << 8 | p[1];
}

static inline const char *
b2l_wl_event_name(uint32_t type)
{
	switch (type) {
	case WL_E_SET_SSID: return "SET_SSID";
	case 1: return "JOIN";
	case WL_E_AUTH: return "AUTH";
	case WL_E_DEAUTH: return "DEAUTH";
	case WL_E_DEAUTH_IND: return "DEAUTH_IND";
	case WL_E_ASSOC: return "ASSOC";
	case 9: return "REASSOC";
	case WL_E_DISASSOC: return "DISASSOC";
	case WL_E_DISASSOC_IND: return "DISASSOC_IND";
	case WL_E_LINK: return "LINK";
	case 19: return "ROAM";
	case WL_E_PSK_SUP: return "PSK_SUP";
	case WL_E_IF: return "IF";
	case WL_E_ESCAN_RESULT: return "ESCAN_RESULT";
	default: return "event";
	}
}

/* What an access point's information elements say about its security. */
static inline uint8_t
b2l_wl_security(const uint8_t *ie, uint32_t n, uint32_t capability)
{
	uint8_t sec = (capability & 0x10) ? WL_SEC_PRIVACY : 0;

	for (uint32_t at = 0; at + 2 <= n && at + 2 + ie[at + 1] <= n; at += 2 + ie[at + 1]) {
		const uint8_t *body = ie + at + 2;
		uint32_t len = ie[at + 1];
		if (ie[at] == 221 && len >= 4 && body[0] == 0x00 && body[1] == 0x50 && body[2] == 0xf2 && body[3] == 0x01) {
			sec |= WL_SEC_WPA1;
		}
		if (ie[at] != 48 || len < 8) {
			continue;
		}
		sec |= WL_SEC_RSN;
		uint32_t p = 6;                              /* version, group cipher */
		if (p + 2 > len) {
			continue;
		}
		p += 2 + 4 * b2l_mb_get16(body + p);         /* pairwise ciphers */
		if (p + 2 > len) {
			continue;
		}
		uint32_t akms = b2l_mb_get16(body + p);
		p += 2;
		for (uint32_t i = 0; i < akms && p + 4 <= len; i++, p += 4) {
			if (body[p] != 0x00 || body[p + 1] != 0x0f || body[p + 2] != 0xac) {
				continue;
			}
			if (body[p + 3] == 2 || body[p + 3] == 6 || body[p + 3] == 4) {
				sec |= WL_SEC_PSK;
			} else if (body[p + 3] == 8 || body[p + 3] == 9) {
				sec |= WL_SEC_SAE;
			} else {
				sec |= WL_SEC_EAP;
			}
		}
	}
	return sec;
}

static inline const char *
b2l_wl_security_name(uint8_t sec)
{
	if ((sec & WL_SEC_PSK) && (sec & WL_SEC_SAE)) return "WPA2/WPA3";
	if (sec & WL_SEC_SAE) return "WPA3-SAE";
	if (sec & WL_SEC_PSK) return (sec & WL_SEC_WPA1) ? "WPA/WPA2-PSK" : "WPA2-PSK";
	if (sec & WL_SEC_EAP) return "WPA2-EAP";
	if (sec & WL_SEC_WPA1) return "WPA";
	if (sec & WL_SEC_RSN) return "RSN";
	if (sec & WL_SEC_PRIVACY) return "WEP";
	return "open";
}

/* One network of a scan result into the table: a known BSSID is updated. */
static inline void
b2l_wl_scan_bss(struct b2l_wl *w, const uint8_t *b, uint32_t n)
{
	if (n < 128 || b2l_mb_get32(b + 4) < 128 || b2l_mb_get32(b + 4) > n) {
		return;
	}
	uint32_t length = b2l_mb_get32(b + 4), ie_at = b2l_mb_get16(b + 116), ie_len = b2l_mb_get32(b + 120);
	struct b2l_wl_bss *slot = NULL;

	for (unsigned i = 0; i < w->nbss && slot == NULL; i++) {
		if (__builtin_memcmp(w->bss[i].bssid, b + 8, 6) == 0) {
			slot = &w->bss[i];
		}
	}
	if (slot == NULL) {
		if (w->nbss == B2L_WL_BSS_MAX) {
			return;
		}
		slot = &w->bss[w->nbss++];
	}
	__builtin_memset(slot, 0, sizeof(*slot));
	__builtin_memcpy(slot->bssid, b + 8, 6);
	slot->ssid_len = b[18] > 32 ? 32 : b[18];
	for (unsigned i = 0; i < slot->ssid_len; i++) {
		slot->ssid[i] = (char)b[19 + i];
	}
	slot->rssi = (int16_t)b2l_mb_get16(b + 78);
	slot->channel = b[88] ? b[88] : b[72];           /* control channel, else the chanspec's */
	if (ie_at >= 128 && ie_at <= length && ie_len <= length - ie_at) {
		slot->security = b2l_wl_security(b + ie_at, ie_len, b2l_mb_get16(b + 16));
	} else {
		slot->security = (b2l_mb_get16(b + 16) & 0x10) ? WL_SEC_PRIVACY : 0;
	}
}

static inline void
b2l_wl_link_change(struct b2l_wl *w, bool up)
{
	if (w->link == up) {
		return;
	}
	w->link = up;
	if (!up) {
		w->keyed = w->assoc_ok = false;
		for (unsigned i = 0; i < 4; i++) {
			w->arp[i].valid = false;
		}
	}
	if (w->os_link != NULL) {
		w->os_link(w->os_ctx, up && (w->keyed || !w->secured));
	}
}

/* From b2l_mb_poll(): one event packet (Ethernet, Broadcom's header, the
 * event message in network byte order, its data). */
static inline void
b2l_wl_event(void *ctx, const uint8_t *p, uint32_t n)
{
	struct b2l_wl *w = (struct b2l_wl *)ctx;

	if (n < 72 || b2l_wl_be16(p + 12) != 0x886c || p[19] != 0x00 || p[20] != 0x10 || p[21] != 0x18 || b2l_wl_be16(p + 22) != 1) {
		return;
	}
	uint32_t flags = b2l_wl_be16(p + 26), type = b2l_wl_be32(p + 28), status = b2l_wl_be32(p + 32), reason = b2l_wl_be32(p + 36);
	uint32_t datalen = b2l_wl_be32(p + 44);
	const uint8_t *data = p + 72;

	if (datalen > n - 72) {
		datalen = n - 72;
	}
	if (type == WL_E_ESCAN_RESULT) {
		w->scan_events++;
		if (status == WL_STATUS_PARTIAL && datalen >= 12) {
			uint32_t count = b2l_mb_get16(data + 10), at = 12;
			for (uint32_t i = 0; i < count && at + 128 <= datalen; i++) {
				uint32_t len = b2l_mb_get32(data + at + 4);
				b2l_wl_scan_bss(w, data + at, datalen - at);
				if (len < 128 || len > datalen - at) {
					break;
				}
				at += len;
			}
		} else {
			w->scan_status = status;
			w->scan_done = true;
			w->scanning = false;
		}
		return;
	}
	b2l_wl_log(w, "event %s (%u) status %u reason %u flags 0x%x from %02x:%02x:%02x:%02x:%02x:%02x\n", b2l_wl_event_name(type), type, status,
	    reason, flags, p[48], p[49], p[50], p[51], p[52], p[53]);
	bool failed = false;
	switch (type) {
	case WL_E_SET_SSID:
		if (status == 0) {
			w->assoc_ok = true;
			__builtin_memcpy(w->bssid, p + 48, 6);
		} else {
			failed = true;
		}
		break;
	case WL_E_PSK_SUP:
		if (status == WL_SUP_KEYED) {
			w->keyed = true;
			if (w->link && w->os_link != NULL) {
				w->os_link(w->os_ctx, true);
			}
		} else if (w->joining) {
			failed = true;
		}
		break;
	case WL_E_LINK:
		/* Losing the link ends a join only once the new association was
		 * reported: the end of the previous one may still be on its way. */
		failed = !(flags & 1) && w->joining && w->assoc_ok;
		b2l_wl_link_change(w, (flags & 1) != 0);
		break;
	case WL_E_DEAUTH:
	case WL_E_DEAUTH_IND:
	case WL_E_DISASSOC:
	case WL_E_DISASSOC_IND:
		failed = w->joining && w->assoc_ok;
		b2l_wl_link_change(w, false);
		break;
	default:
		break;
	}
	if (failed && w->joining && !w->join_failed) {
		w->join_failed = true;
		w->fail_event = type;
		w->fail_status = status;
		w->fail_reason = reason;
	}
}

/* ---- our own small IPv4 end point ---------------------------------------------- */

static inline uint16_t
b2l_wl_checksum(const uint8_t *p, uint32_t n, uint32_t sum)
{
	for (uint32_t i = 0; i + 1 < n; i += 2) {
		sum += (uint32_t)p[i] << 8 | p[i + 1];
	}
	if (n & 1) {
		sum += (uint32_t)p[n - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

static inline void
b2l_wl_put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static inline int b2l_wl_tx(struct b2l_wl *w, const uint8_t *frame, uint32_t len);

static inline void
b2l_wl_arp_send(struct b2l_wl *w, bool reply, const uint8_t *to_mac, uint32_t to_ip)
{
	uint8_t f[42];

	for (unsigned i = 0; i < 6; i++) {
		f[i] = reply ? to_mac[i] : 0xff;
		f[6 + i] = w->mac[i];
		f[22 + i] = w->mac[i];
		f[32 + i] = reply ? to_mac[i] : 0;
	}
	f[12] = 0x08; f[13] = 0x06;
	f[14] = 0; f[15] = 1; f[16] = 0x08; f[17] = 0; f[18] = 6; f[19] = 4; f[20] = 0; f[21] = reply ? 2 : 1;
	b2l_wl_put_be32(f + 28, w->ip);
	b2l_wl_put_be32(f + 38, to_ip);
	(void)b2l_wl_tx(w, f, sizeof(f));
}

static inline void
b2l_wl_arp_learn(struct b2l_wl *w, uint32_t ip, const uint8_t *mac)
{
	unsigned slot = 0;

	for (unsigned i = 0; i < 4; i++) {
		if (w->arp[i].valid && w->arp[i].ip == ip) {
			slot = i;
			break;
		}
		if (!w->arp[i].valid) {
			slot = i;
		}
	}
	w->arp[slot].ip = ip;
	w->arp[slot].valid = true;
	__builtin_memcpy(w->arp[slot].mac, mac, 6);
}

/* True when the frame was ours alone and the operating system need not see
 * it (only while `answer` is set; otherwise everything is passed on). */
static inline bool
b2l_wl_ip_input(struct b2l_wl *w, const uint8_t *f, uint32_t n)
{
	uint32_t type = b2l_wl_be16(f + 12);

	if (w->ip == 0) {
		return false;
	}
	if (type == 0x0806 && n >= 42 && b2l_wl_be16(f + 14) == 1 && b2l_wl_be16(f + 16) == 0x0800) {
		uint32_t op = b2l_wl_be16(f + 20), from = b2l_wl_be32(f + 28), to = b2l_wl_be32(f + 38);
		if (to != w->ip || from == 0) {
			return false;
		}
		b2l_wl_arp_learn(w, from, f + 22);
		if (op == 1 && w->answer) {
			w->arp_answered++;
			b2l_wl_arp_send(w, true, f + 22, from);
		}
		return w->answer;
	}
	if (type != 0x0800 || n < 14 + 20 + 8 || (f[14] >> 4) != 4) {
		return false;
	}
	uint32_t ihl = (f[14] & 0xf) * 4u, total = b2l_wl_be16(f + 16);
	if (ihl < 20 || total < ihl + 8 || total > n - 14 || b2l_wl_be32(f + 30) != w->ip || f[23] != 1 || (b2l_wl_be16(f + 20) & 0x3fff)) {
		return false;
	}
	const uint8_t *icmp = f + 14 + ihl;
	uint32_t icmp_len = total - ihl;
	if (icmp[0] == 0 && b2l_wl_be16(icmp + 4) == w->ping_id && b2l_wl_be16(icmp + 6) == w->ping_seq) {
		w->ping_got = true;                          /* the reply to our own request */
		return w->answer;
	}
	if (icmp[0] != 8 || !w->answer || total > 1500) {
		return false;
	}
	/* Echo request: the same frame back, addresses swapped, type 0. */
	uint8_t reply[14 + 1500];
	__builtin_memcpy(reply, f, 14 + total);
	for (unsigned i = 0; i < 6; i++) {
		reply[i] = f[6 + i];
		reply[6 + i] = w->mac[i];
	}
	__builtin_memcpy(reply + 26, f + 30, 4);
	__builtin_memcpy(reply + 30, f + 26, 4);
	reply[22] = 64;
	reply[24] = reply[25] = 0;
	b2l_mb_put16(reply + 24, 0);
	uint16_t sum = b2l_wl_checksum(reply + 14, ihl, 0);
	reply[24] = (uint8_t)(sum >> 8);
	reply[25] = (uint8_t)sum;
	uint8_t *out = reply + 14 + ihl;
	out[0] = 0;
	out[2] = out[3] = 0;
	sum = b2l_wl_checksum(out, icmp_len, 0);
	out[2] = (uint8_t)(sum >> 8);
	out[3] = (uint8_t)sum;
	w->echo_answered++;
	(void)b2l_wl_tx(w, reply, 14 + total);
	return true;
}

/* From b2l_mb_poll(): one received Ethernet frame. */
static inline void
b2l_wl_rx(void *ctx, const uint8_t *frame, uint32_t len)
{
	struct b2l_wl *w = (struct b2l_wl *)ctx;

	if (b2l_wl_be16(frame + 12) == 0x886c) {
		return;                                      /* firmware events do not come this way */
	}
	if (!b2l_wl_ip_input(w, frame, len) && w->os_rx != NULL) {
		w->os_rx(w->os_ctx, frame, len);
	}
}

/* One Ethernet frame out. The flow ring is created with the first one. */
static inline int
b2l_wl_tx(struct b2l_wl *w, const uint8_t *frame, uint32_t len)
{
	if (!w->up || !w->link || len < 14) {
		return B2L_MB_E_DEAD;
	}
	if (!w->mb.flow_open) {
		if (w->mb.in_poll) {
			return B2L_MB_E_DEAD;                    /* an answer from inside the receive path: no waiting there */
		}
		int error = b2l_mb_flow_open(&w->mb, frame, w->mac);
		b2l_wl_log(w, "flow ring %u for transmit: %s\n", B2L_MB_FLOW_RING_ID, error ? "NOT created" : "created");
		if (error) {
			return error;
		}
	}
	return b2l_mb_tx(&w->mb, frame, len);
}

static inline const uint8_t *
b2l_wl_arp_find(const struct b2l_wl *w, uint32_t ip)
{
	for (unsigned i = 0; i < 4; i++) {
		if (w->arp[i].valid && w->arp[i].ip == ip) {
			return w->arp[i].mac;
		}
	}
	return NULL;
}

/* Echo requests to `target` from our own address. Returns the replies. */
static inline unsigned
b2l_wl_ping(struct b2l_wl *w, uint32_t target, unsigned count)
{
	uint32_t hop = ((target ^ w->ip) & w->mask) == 0 || w->gw == 0 ? target : w->gw;
	const uint8_t *mac = NULL;
	unsigned got = 0;

	if (!w->link || w->ip == 0) {
		b2l_wl_log(w, "ping: %s\n", w->link ? "no address set (wifi ip ...)" : "not joined");
		return 0;
	}
	for (unsigned attempt = 0; attempt < 3 && (mac = b2l_wl_arp_find(w, hop)) == NULL && w->mb.dead == NULL; attempt++) {
		b2l_wl_arp_send(w, false, NULL, hop);
		for (unsigned t = 0; t < 1000 && b2l_wl_arp_find(w, hop) == NULL && w->mb.dead == NULL; t++) {
			w->mb.hw->delay_us(w->mb.hw->ctx, 1000);
			b2l_mb_poll(&w->mb);
		}
	}
	if (mac == NULL) {
		b2l_wl_log(w, "ping: no ARP answer from %u.%u.%u.%u (3 requests); tx %u done %u failed %u, rx %u\n", hop >> 24, (hop >> 16) & 255,
		    (hop >> 8) & 255, hop & 255, w->mb.stats.tx, w->mb.stats.tx_done, w->mb.stats.tx_failed, w->mb.stats.rx);
		return 0;
	}
	b2l_wl_log(w, "ping: %u.%u.%u.%u is at %02x:%02x:%02x:%02x:%02x:%02x\n", hop >> 24, (hop >> 16) & 255, (hop >> 8) & 255, hop & 255, mac[0],
	    mac[1], mac[2], mac[3], mac[4], mac[5]);
	for (unsigned n = 0; n < count && w->mb.dead == NULL && w->link; n++) {
		uint8_t f[14 + 20 + 8 + 32];
		unsigned t = 0;
		mac = b2l_wl_arp_find(w, hop);
		if (mac == NULL) {
			break;
		}
		__builtin_memset(f, 0, sizeof(f));
		__builtin_memcpy(f, mac, 6);
		__builtin_memcpy(f + 6, w->mac, 6);
		f[12] = 0x08;
		f[14] = 0x45;
		f[17] = 20 + 8 + 32;
		f[22] = 64;
		f[23] = 1;
		b2l_wl_put_be32(f + 26, w->ip);
		b2l_wl_put_be32(f + 30, target);
		uint16_t sum = b2l_wl_checksum(f + 14, 20, 0);
		f[24] = (uint8_t)(sum >> 8);
		f[25] = (uint8_t)sum;
		w->ping_id = (uint16_t)(0xb2a0 + (w->mb.stats.polls & 0xf));
		w->ping_seq++;
		w->ping_got = false;
		f[34] = 8;
		f[38] = (uint8_t)(w->ping_id >> 8);
		f[39] = (uint8_t)w->ping_id;
		f[40] = (uint8_t)(w->ping_seq >> 8);
		f[41] = (uint8_t)w->ping_seq;
		for (unsigned i = 0; i < 32; i++) {
			f[42 + i] = (uint8_t)('a' + i % 23);
		}
		sum = b2l_wl_checksum(f + 34, 8 + 32, 0);
		f[36] = (uint8_t)(sum >> 8);
		f[37] = (uint8_t)sum;
		if (b2l_wl_tx(w, f, sizeof(f)) != 0) {
			b2l_wl_log(w, "ping: request %u not sent\n", n + 1);
			break;
		}
		for (; t < 1000 && !w->ping_got && w->mb.dead == NULL; t++) {
			w->mb.hw->delay_us(w->mb.hw->ctx, 1000);
			b2l_mb_poll(&w->mb);
		}
		if (w->ping_got) {
			got++;
			b2l_wl_log(w, "ping: reply %u from %u.%u.%u.%u after %u ms\n", n + 1, target >> 24, (target >> 16) & 255, (target >> 8) & 255,
			    target & 255, t);
			for (unsigned gap = 0; gap < 200 && n + 1 < count; gap++) {
				w->mb.hw->delay_us(w->mb.hw->ctx, 1000);
				b2l_mb_poll(&w->mb);
			}
		} else {
			b2l_wl_log(w, "ping: request %u: no reply within 1 s\n", n + 1);
		}
	}
	w->ping_id = 0;
	b2l_wl_log(w, "ping: %u of %u answered; tx %u done %u failed %u, rx %u\n", got, count, w->mb.stats.tx, w->mb.stats.tx_done,
	    w->mb.stats.tx_failed, w->mb.stats.rx);
	return got;
}

/* ---- up ------------------------------------------------------------------------- */

/* The regulatory blob, in chunks, through the "clmload" iovar. */
static inline int
b2l_wl_clm(struct b2l_wl *w, const uint8_t *clm, uint32_t bytes)
{
	static const char name[] = "clmload";
	int error = 0;

	for (uint32_t done = 0; done < bytes && error == 0;) {
		uint32_t n = bytes - done > B2L_WL_CLM_CHUNK ? B2L_WL_CLM_CHUNK : bytes - done;
		uint32_t flag = (1u << 12) | (done == 0 ? 0x2u : 0) | (done + n == bytes ? 0x4u : 0);
		uint8_t *p = w->io;
		__builtin_memcpy(p, name, sizeof(name));
		p += sizeof(name);
		b2l_mb_put16(p, flag);                       /* handler version 1, begin, end */
		b2l_mb_put16(p + 2, 2);                      /* a CLM blob */
		b2l_mb_put32(p + 4, n);
		b2l_mb_put32(p + 8, 0);
		__builtin_memcpy(p + 12, clm + done, n);
		error = b2l_wl_cmd(w, WLC_SET_VAR, w->io, (uint32_t)sizeof(name) + 12 + n, 0);
		if (error) {
			b2l_wl_log(w, "clmload failed at byte %u of %u: %d (%s)\n", done, bytes, error, b2l_wl_error(error));
		}
		done += n;
	}
	return error;
}

static inline void
b2l_wl_text(struct b2l_wl *w, const char *what, uint32_t cap)
{
	uint32_t n = 0;

	w->io[cap - 1] = 0;
	while (w->io[n] && w->io[n] != '\n') {
		if (w->io[n] < 0x20 || w->io[n] > 0x7e) {
			w->io[n] = ' ';
		}
		n++;
	}
	w->io[n] = 0;
	b2l_wl_log(w, "%s: %s\n", what, (const char *)w->io);
}

/* Everything between "rings are set up" and "ready to scan". `mac`, if not
 * NULL, replaces the chip's own address; `country` is two letters. */
static inline const char *
b2l_wl_up(struct b2l_wl *w, const uint8_t *mac, const uint8_t *clm, uint32_t clm_bytes, const char *country)
{
	int error;

	w->up = false;
	/* The first command also proves the rings work at all. */
	if ((error = b2l_wl_get(w, "cur_etheraddr", 6)) != 0) {
		b2l_wl_log(w, "first command (cur_etheraddr) failed: %d (%s)\n", error, b2l_wl_error(error));
		b2l_mb_dump(&w->mb, "no answer to the first command");
		return "the firmware did not answer the first command";
	}
	__builtin_memcpy(w->mac, w->io, 6);
	b2l_wl_log(w, "chip MAC address %02x:%02x:%02x:%02x:%02x:%02x\n", w->mac[0], w->mac[1], w->mac[2], w->mac[3], w->mac[4], w->mac[5]);
	if (mac != NULL && __builtin_memcmp(mac, w->mac, 6) != 0) {
		error = b2l_wl_set(w, "cur_etheraddr", mac, 6);
		if (error == 0) {
			__builtin_memcpy(w->mac, mac, 6);
		}
		b2l_wl_log(w, "MAC address from the boot image %s: %02x:%02x:%02x:%02x:%02x:%02x (%d)\n", error ? "NOT set, the chip's is used" : "set",
		    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], error);
	}
	if (clm != NULL && clm_bytes != 0) {
		if (b2l_wl_clm(w, clm, clm_bytes) != 0) {
			return "the regulatory blob was not accepted";
		}
		b2l_wl_log(w, "regulatory blob: %u bytes downloaded\n", clm_bytes);
	} else {
		b2l_wl_log(w, "regulatory blob: none in this boot image; the firmware's built-in limits apply\n");
	}
	if ((error = b2l_wl_get(w, "ver", 256)) != 0) {
		b2l_wl_log(w, "ver failed: %d (%s)\n", error, b2l_wl_error(error));
		return "the firmware did not report its version";
	}
	b2l_wl_text(w, "firmware", 256);
	if (b2l_wl_get(w, "clmver", 256) == 0) {
		b2l_wl_text(w, "regulatory data", 256);
	}
	error = b2l_wl_get(w, "scan_ver", 4);
	w->scan_v2 = error == 0;
	(void)b2l_wl_set_int(w, "mpc", 1);
	/* Events: the firmware's own mask plus the ones this file listens to. */
	if ((error = b2l_wl_get(w, "event_msgs", WL_E_MASK_BYTES)) != 0) {
		b2l_wl_log(w, "event_msgs get failed: %d (%s)\n", error, b2l_wl_error(error));
		return "the event mask could not be read";
	}
	{
		static const uint8_t wanted[] = { WL_E_SET_SSID, 1, WL_E_AUTH, WL_E_DEAUTH, WL_E_DEAUTH_IND, WL_E_ASSOC, 9, WL_E_DISASSOC,
			WL_E_DISASSOC_IND, WL_E_LINK, 19, WL_E_PSK_SUP, WL_E_IF, WL_E_ESCAN_RESULT };
		uint8_t mask[WL_E_MASK_BYTES];
		__builtin_memcpy(mask, w->io, sizeof(mask));
		for (unsigned i = 0; i < sizeof(wanted); i++) {
			mask[wanted[i] / 8] |= (uint8_t)(1u << (wanted[i] % 8));
		}
		if ((error = b2l_wl_set(w, "event_msgs", mask, sizeof(mask))) != 0) {
			b2l_wl_log(w, "event_msgs set failed: %d (%s)\n", error, b2l_wl_error(error));
			return "the event mask could not be set";
		}
	}
	(void)b2l_wl_cmd_int(w, WLC_SET_SCAN_CHANNEL_TIME, 40);
	(void)b2l_wl_cmd_int(w, WLC_SET_SCAN_UNASSOC_TIME, 40);
	if (country != NULL && country[0] && country[1]) {
		uint8_t cc[12] = { (uint8_t)country[0], (uint8_t)country[1], 0, 0, 0xff, 0xff, 0xff, 0xff, (uint8_t)country[0], (uint8_t)country[1], 0, 0 };
		error = b2l_wl_set(w, "country", cc, sizeof(cc));
		if (error != 0) {
			b2l_mb_put32(cc + 4, 0);                 /* revision 0 instead of "the default one" */
			error = b2l_wl_set(w, "country", cc, sizeof(cc));
		}
		if (b2l_wl_get(w, "country", 12) == 0) {
			b2l_wl_log(w, "country %c%c asked (%d); the firmware reports %c%c%c revision %d\n", country[0], country[1], error,
			    w->io[8] ? w->io[8] : '?', w->io[9] ? w->io[9] : '?', w->io[10] ? w->io[10] : ' ', (int)b2l_mb_get32(w->io + 4));
		} else {
			b2l_wl_log(w, "country %c%c asked (%d)\n", country[0], country[1], error);
		}
	}
	(void)b2l_wl_cmd_int(w, WLC_SET_INFRA, 1);
	if ((error = b2l_wl_cmd(w, WLC_UP, NULL, 0, 0)) != 0) {
		b2l_wl_log(w, "interface up failed: %d (%s)\n", error, b2l_wl_error(error));
		return "the firmware did not bring the interface up";
	}
	(void)b2l_wl_cmd_int(w, WLC_SET_PM, 0);          /* no power save: frames are polled for anyway */
	w->up = true;
	b2l_wl_log(w, "interface up; scan parameters version %u; %u events so far\n", w->scan_v2 ? 2 : 1, w->mb.stats.events);
	return NULL;
}

/* ---- scan ----------------------------------------------------------------------- */

static inline const char *
b2l_wl_scan(struct b2l_wl *w)
{
	uint8_t p[8 + 72 + 36];
	uint32_t fixed = w->scan_v2 ? 72 : 64, base = 8 + (w->scan_v2 ? 4 : 0);
	int error;

	if (!w->up) {
		return "the interface is not up (wifi 6 first)";
	}
	__builtin_memset(p, 0, sizeof(p));
	b2l_mb_put32(p, w->scan_v2 ? 2 : 1);             /* request version */
	b2l_mb_put16(p + 4, 1);                          /* start */
	b2l_mb_put16(p + 6, 0x1234);                     /* an id that comes back with the results */
	if (w->scan_v2) {
		b2l_mb_put16(p + 8, 2);
		b2l_mb_put16(p + 10, fixed + 36);
	}
	/* Any SSID, any BSSID, any kind of network, active, the firmware's times. */
	__builtin_memset(p + base + 36, 0xff, 6);
	p[base + 42] = 2;
	__builtin_memset(p + 8 + fixed - 20, 0xff, 16);  /* probes, active, passive, home time: default */
	b2l_mb_put32(p + 8 + fixed - 4, 1u << 16);       /* no channel list, one SSID (the wildcard) after it */
	w->nbss = 0;
	w->scan_done = false;
	w->scan_events = 0;
	w->scanning = true;
	if ((error = b2l_wl_set(w, "escan", p, 8 + fixed + 36)) != 0) {
		w->scanning = false;
		b2l_wl_log(w, "scan not started: %d (%s)\n", error, b2l_wl_error(error));
		return "the firmware refused the scan";
	}
	if (!b2l_mb_wait(&w->mb, &w->scan_done, B2L_WL_SCAN_MS)) {
		w->scanning = false;
		b2l_wl_log(w, "scan: no end within %u ms; %u result events, %u networks so far\n", B2L_WL_SCAN_MS, w->scan_events, w->nbss);
		return "the scan did not finish";
	}
	b2l_wl_log(w, "scan finished with status %u: %u networks (%u result events)\n", w->scan_status, w->nbss, w->scan_events);
	/* Strongest first. */
	for (unsigned i = 1; i < w->nbss; i++) {
		struct b2l_wl_bss v = w->bss[i];
		unsigned j = i;
		for (; j > 0 && w->bss[j - 1].rssi < v.rssi; j--) {
			w->bss[j] = w->bss[j - 1];
		}
		w->bss[j] = v;
	}
	for (unsigned i = 0; i < w->nbss; i++) {
		const struct b2l_wl_bss *b = &w->bss[i];
		char name[33];
		for (unsigned k = 0; k <= b->ssid_len; k++) {
			name[k] = k == b->ssid_len ? 0 : (b->ssid[k] >= 0x20 && b->ssid[k] < 0x7f ? b->ssid[k] : '?');
		}
		b2l_wl_log(w, "  %02x:%02x:%02x:%02x:%02x:%02x  ch %3u  %4d dBm  %-12s  %s\n", b->bssid[0], b->bssid[1], b->bssid[2], b->bssid[3],
		    b->bssid[4], b->bssid[5], b->channel, b->rssi, b2l_wl_security_name(b->security), b->ssid_len ? name : "(hidden)");
	}
	return w->scan_status == 0 ? NULL : "the scan ended with an error status";
}

/* ---- join ----------------------------------------------------------------------- */

static inline void
b2l_wl_leave(struct b2l_wl *w)
{
	if (!w->up) {
		return;
	}
	w->joining = false;
	b2l_mb_flow_close(&w->mb);
	(void)b2l_wl_cmd(w, WLC_DISASSOC, NULL, 0, 0);
	b2l_wl_link_change(w, false);
	w->ssid_len = 0;
}

/* passphrase NULL or empty: an open network. Never logged; the caller wipes
 * its own copy. */
static inline const char *
b2l_wl_join(struct b2l_wl *w, const uint8_t *ssid, uint32_t ssid_len, const char *passphrase)
{
	uint32_t pass_len = passphrase ? b2l_wl_strlen(passphrase) : 0;
	uint8_t security = 0;
	bool known = false, sae;
	int error;

	if (!w->up) {
		return "the interface is not up (wifi 6 first)";
	}
	if (ssid_len == 0 || ssid_len > 32) {
		return "an SSID has 1 to 32 bytes";
	}
	if (pass_len != 0 && (pass_len < 8 || pass_len > 63)) {
		return "a passphrase has 8 to 63 characters";
	}
	for (unsigned i = 0; i < w->nbss; i++) {
		if (w->bss[i].ssid_len == ssid_len && __builtin_memcmp(w->bss[i].ssid, ssid, ssid_len) == 0) {
			security |= w->bss[i].security;
			known = true;
		}
	}
	/* WPA3 only where the last scan showed the network without WPA2. */
	sae = pass_len != 0 && known && (security & WL_SEC_SAE) && !(security & WL_SEC_PSK);
	b2l_wl_leave(w);
	w->secured = pass_len != 0;
	b2l_wl_log(w, "join: %s, %s%s\n", pass_len == 0 ? "open network" : sae ? "WPA3-SAE, password given to the firmware" :
	    "WPA2-PSK, firmware supplicant", known ? "network seen in the last scan as " : "network not in the last scan",
	    known ? b2l_wl_security_name(security) : "");
	(void)b2l_wl_cmd_int(w, WLC_SET_INFRA, 1);
	error = b2l_wl_set_int(w, "auth", sae ? 3 : 0);
	if (error == 0) {
		error = b2l_wl_set_int(w, "wsec", pass_len ? 0x4 : 0);            /* AES-CCMP */
	}
	if (error == 0) {
		error = b2l_wl_set_int(w, "wpa_auth", pass_len == 0 ? 0 : sae ? 0x40000 : 0x80);
	}
	(void)b2l_wl_set_int(w, "mfp", sae ? 2 : 0);
	if (error == 0) {
		error = b2l_wl_set_int(w, "sup_wpa", pass_len ? 1 : 0);
	}
	if (error == 0 && pass_len != 0 && !sae) {
		/* The RSN element a WPA2-PSK station sends, then the PMK. */
		static const uint8_t rsn[] = { 48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0 };
		uint8_t key[132];
		(void)b2l_wl_set(w, "wpaie", rsn, sizeof(rsn));
		__builtin_memset(key, 0, sizeof(key));
		b2l_mb_put16(key, 32);
		b2l_wl_pmk(passphrase, pass_len, ssid, ssid_len, key + 4);
		error = b2l_wl_cmd(w, WLC_SET_WSEC_PMK, key, sizeof(key), 0);
		b2l_wl_wipe(key, sizeof(key));
	} else if (error == 0 && sae) {
		uint8_t key[130];
		(void)b2l_wl_set(w, "wpaie", key, 0);
		__builtin_memset(key, 0, sizeof(key));
		b2l_mb_put16(key, pass_len);
		__builtin_memcpy(key + 2, passphrase, pass_len);
		error = b2l_wl_set(w, "sae_password", key, sizeof(key));
		b2l_wl_wipe(key, sizeof(key));
	}
	/* Whatever carried key material through our buffers is gone now; the
	 * copy in the DMA region is overwritten by the next command. */
	b2l_wl_wipe(w->io, 256);
	if (error != 0) {
		b2l_wl_log(w, "join: security settings refused: %d (%s)\n", error, b2l_wl_error(error));
		return "the firmware refused the security settings";
	}
	uint8_t join[36];
	__builtin_memset(join, 0, sizeof(join));
	b2l_mb_put32(join, ssid_len);
	__builtin_memcpy(join + 4, ssid, ssid_len);
	w->assoc_ok = w->keyed = w->join_failed = false;
	w->joining = true;
	__builtin_memcpy(w->ssid, ssid, ssid_len);
	w->ssid[ssid_len] = 0;
	w->ssid_len = (uint8_t)ssid_len;
	if ((error = b2l_wl_cmd(w, WLC_SET_SSID, join, sizeof(join), 0)) != 0) {
		w->joining = false;
		b2l_wl_log(w, "join: not started: %d (%s)\n", error, b2l_wl_error(error));
		return "the firmware refused the join";
	}
	for (uint32_t t = 0; t < B2L_WL_JOIN_MS && w->mb.dead == NULL && !w->join_failed; t++) {
		if (w->link && w->assoc_ok && (w->keyed || !w->secured)) {
			break;
		}
		w->mb.hw->delay_us(w->mb.hw->ctx, 1000);
		b2l_mb_poll(&w->mb);
	}
	w->joining = false;
	if (w->link && w->assoc_ok && (w->keyed || !w->secured)) {
		b2l_wl_log(w, "joined: BSSID %02x:%02x:%02x:%02x:%02x:%02x%s\n", w->bssid[0], w->bssid[1], w->bssid[2], w->bssid[3], w->bssid[4],
		    w->bssid[5], w->secured ? ", keys installed" : "");
		/* The transmit ring now, so that answers from the receive path
		 * never have to wait for it. */
		error = b2l_mb_flow_open(&w->mb, w->bssid, w->mac);
		b2l_wl_log(w, "flow ring %u for transmit: %s\n", B2L_MB_FLOW_RING_ID, error ? "NOT created" : "created");
		return error ? "joined, but the firmware gave no transmit ring" : NULL;
	}
	if (w->join_failed) {
		b2l_wl_log(w, "join failed: event %s status %u reason %u%s\n", b2l_wl_event_name(w->fail_event), w->fail_status, w->fail_reason,
		    w->fail_event == WL_E_PSK_SUP ? " (the handshake: most often a wrong passphrase)" :
		    w->fail_event == WL_E_SET_SSID ? " (no such network in range, or it refused us)" : "");
	} else {
		b2l_wl_log(w, "join: nothing decisive within %u ms: link %u, associated %u, keys %u\n", B2L_WL_JOIN_MS, w->link, w->assoc_ok, w->keyed);
	}
	b2l_wl_leave(w);
	return w->mb.dead ? w->mb.dead : "not joined";
}

static inline void
b2l_wl_status(struct b2l_wl *w)
{
	b2l_wl_log(w, "status: firmware %s, interface %s, %s%s%s; MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
	    w->mb.dead ? w->mb.dead : w->mb.up ? "running" : "not started", w->up ? "up" : "down", w->link ? "joined to " : "not joined",
	    w->link ? w->ssid : "", w->link && w->secured ? (w->keyed ? " (keys installed)" : " (NO KEYS)") : "", w->mac[0], w->mac[1], w->mac[2],
	    w->mac[3], w->mac[4], w->mac[5]);
	if (w->link && w->mb.dead == NULL) {
		uint8_t rssi[4] = { 0 };
		int error = b2l_wl_cmd(w, WLC_GET_RSSI, rssi, 4, 4);
		b2l_wl_log(w, "status: BSSID %02x:%02x:%02x:%02x:%02x:%02x, signal %d dBm (%d)\n", w->bssid[0], w->bssid[1], w->bssid[2], w->bssid[3],
		    w->bssid[4], w->bssid[5], (int)b2l_mb_get32(rssi), error);
	}
	if (w->ip != 0) {
		b2l_wl_log(w, "status: address %u.%u.%u.%u mask %u.%u.%u.%u gateway %u.%u.%u.%u; %s; answered %u echo, %u ARP\n", w->ip >> 24,
		    (w->ip >> 16) & 255, (w->ip >> 8) & 255, w->ip & 255, w->mask >> 24, (w->mask >> 16) & 255, (w->mask >> 8) & 255, w->mask & 255,
		    w->gw >> 24, (w->gw >> 16) & 255, (w->gw >> 8) & 255, w->gw & 255,
		    w->answer ? "echo and ARP answered by the driver" : "the system's stack owns the address", w->echo_answered, w->arp_answered);
	}
	if (w->mb.up) {
		b2l_mb_dump(&w->mb, "status");
	}
}

static inline void
b2l_wl_init(struct b2l_wl *w)
{
	w->mb.up_ctx = w;
	w->mb.on_event = b2l_wl_event;
	w->mb.on_rx = b2l_wl_rx;
}
#endif
