/* SPDX-License-Identifier: BSD-2-Clause
 * The BCM4375's firmware as a Wi-Fi station, on top of b2l_msgbuf.h: third
 * and fourth Wi-Fi milestones.
 *
 *   up      MAC address, firmware version, regulatory blob, country, events,
 *           interface up
 *   scan    one active scan of all channels; the results as a table
 *   join    WPA2-PSK, WPA3-SAE (the firmware is given the password) or an
 *           open network. Samsung's firmware for this phone (18.41.117) has
 *           no supplicant (it refuses sup_wpa with -23), so for WPA2 the
 *           firmware only associates and the four-way handshake runs here:
 *           EAPOL frames from the access point never reach the operating
 *           system, b2l_wpa.c answers them (from ios-pipa, MIT, by way of
 *           the Galaxy S10 port ios-b1lte), and the pairwise and group keys
 *           go into the firmware with the wsec_key iovar. Group rekeys are
 *           answered the same way for as long as the network is joined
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
#include "b2l_wpa.h"

#define WLC_UP                2u
#define WLC_SET_INFRA         20u
#define WLC_GET_RATE          12u         /* of the last frame sent, in units of 500 kbit/s */
#define WLC_GET_BSSID         23u
#define WLC_SET_SSID          26u
#define WLC_DISASSOC          52u
#define WLC_SET_PM            86u
#define WLC_GET_RSSI          127u
#define WLC_GET_PHY_NOISE     135u        /* dBm */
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
#define WL_REASON_RSN_DIFFERS 17u         /* IEEE 802.11: an element of the handshake is not the beacon's */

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
#define B2L_WL_IE_MAX         768u         /* of a beacon's elements, kept for whoever reads its protection */
#define B2L_WL_EAPOL_MAX      640u         /* the longest key message b2l_wpa.c takes */
#define B2L_WL_HANDSHAKE_MS   8000u        /* from the association to the keys */
#define B2L_WL_TX_WAIT_MS     1000u

/* Why a join failed, for whoever maps it to its own error numbers. */
enum b2l_wl_join_error {
	B2L_WL_JOIN_OK,
	B2L_WL_JOIN_ARGUMENT,        /* refused before anything was sent */
	B2L_WL_JOIN_NOT_FOUND,       /* no such network in range */
	B2L_WL_JOIN_AUTH,            /* the handshake failed: most often a wrong passphrase */
	B2L_WL_JOIN_TIMEOUT,
	B2L_WL_JOIN_UNSUPPORTED,     /* a kind of network this station cannot join */
	B2L_WL_JOIN_FAILED,          /* refused, lost, or the firmware failed */
};

struct b2l_wl_bss {
	uint8_t bssid[6], ssid_len, channel, security;
	int16_t rssi;
	char ssid[33];
	uint16_t capability, beacon, ie_len;
	uint8_t ie[B2L_WL_IE_MAX];
};

struct b2l_wl {
	char country[2];                /* the regulatory domain the firmware says it uses; 0: not known */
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
	enum b2l_wl_join_error join_error;   /* of the last join */
	bool lost;                   /* a joined network went away by itself; the caller clears it */
	/* WPA2-PSK on the host */
	bool handshake;              /* EAPOL frames are ours while this is set */
	bool msg2_sent;              /* this join's handshake has begun */
	bool eapol_have;
	uint16_t eapol_len;
	uint8_t eapol[B2L_WL_EAPOL_MAX];
	uint8_t rsn_ie[22];          /* the element we associate with, and repeat in message 2 */
	uint8_t ap_bssid[6], ap_rsn[257];   /* whose beacon had which RSN element, for message 3; length in wpa */
	bool rsn_unchecked;          /* set by the caller: join even if message 3 does not repeat it */
	uint32_t rekeys;
	struct lx_wpa wpa;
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
	slot->beacon = (uint16_t)b2l_mb_get16(b + 14);
	slot->capability = (uint16_t)b2l_mb_get16(b + 16);
	if (ie_at >= 128 && ie_at <= length && ie_len <= length - ie_at) {
		slot->security = b2l_wl_security(b + ie_at, ie_len, slot->capability);
		/* Whole elements only: a list cut in the middle of one would mislead its reader. */
		uint32_t keep = 0;
		for (uint32_t at = 0; at + 2 <= ie_len && at + 2 + b[ie_at + at + 1] <= ie_len; at += 2 + b[ie_at + at + 1]) {
			if (at + 2 + b[ie_at + at + 1] > B2L_WL_IE_MAX) {
				break;
			}
			keep = at + 2 + b[ie_at + at + 1];
		}
		__builtin_memcpy(slot->ie, b + ie_at, keep);
		slot->ie_len = (uint16_t)keep;
	} else {
		slot->security = (slot->capability & 0x10) ? WL_SEC_PRIVACY : 0;
	}
}

/* The centre frequency of a channel number, in MHz (2.4 GHz up to 14, 5 GHz above). */
static inline uint16_t
b2l_wl_frequency(uint32_t channel)
{
	return (uint16_t)(channel == 14 ? 2484 : channel < 14 ? 2407 + 5 * channel : 5000 + 5 * channel);
}

/* The RSN element of a network, or NULL. */
static inline const uint8_t *
b2l_wl_find_rsn(const struct b2l_wl_bss *bss)
{
	for (uint32_t at = 0; at + 2 <= bss->ie_len && at + 2 + bss->ie[at + 1] <= bss->ie_len; at += 2 + bss->ie[at + 1]) {
		if (bss->ie[at] == 48 && bss->ie[at + 1] >= 6) {
			return bss->ie + at;
		}
	}
	return NULL;
}

/* Message 3 of the access point bssid has to repeat the RSN element of its
 * beacon: the one in the last scan, or the one already held for it. An access
 * point that was never heard cannot be checked, and the log says so. */
static inline void
b2l_wl_expect_rsn(struct b2l_wl *w, const uint8_t *bssid)
{
	if (w->rsn_unchecked) {
		w->wpa.peer_rsn = NULL;
		return;
	}
	if (w->wpa.peer_rsn != NULL && __builtin_memcmp(w->ap_bssid, bssid, 6) == 0) {
		return;
	}
	w->wpa.peer_rsn = NULL;
	for (unsigned i = 0; i < w->nbss; i++) {
		const uint8_t *rsn = __builtin_memcmp(w->bss[i].bssid, bssid, 6) == 0 ? b2l_wl_find_rsn(&w->bss[i]) : NULL;
		if (rsn != NULL) {
			w->wpa.peer_rsn_length = rsn[1] + 2u;
			__builtin_memcpy(w->ap_rsn, rsn, w->wpa.peer_rsn_length);
			__builtin_memcpy(w->ap_bssid, bssid, 6);
			w->wpa.peer_rsn = w->ap_rsn;
			return;
		}
	}
	b2l_wl_log(w, "handshake: this access point is not in the last scan: its RSN element cannot be checked\n");
}

static inline void
b2l_wl_link_change(struct b2l_wl *w, bool up)
{
	if (w->link == up) {
		return;
	}
	w->link = up;
	if (!up) {
		/* Gone by itself: not while a join runs (it fails instead), not after a leave. */
		if (!w->joining && w->ssid_len != 0 && (w->keyed || !w->secured)) {
			w->lost = true;
		}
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
		if (w->handshake) {
			break;                               /* the host's handshake: the firmware's word does not count */
		}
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
	if (b2l_wl_be16(frame + 12) == 0x888e) {
		/* EAPOL: the handshake's, never the system's. One waits at a time;
		 * b2l_wl_service() answers it outside the receive path. */
		if (w->handshake && !w->eapol_have && len > 14 && len - 14 <= sizeof(w->eapol)) {
			__builtin_memcpy(w->eapol, frame + 14, len - 14);
			w->eapol_len = (uint16_t)(len - 14);
			w->eapol_have = true;
			if (!w->wpa.have_keys) {
				__builtin_memcpy(w->wpa.peer, frame + 6, 6);   /* who sends message 1 is who we answer */
				b2l_wl_expect_rsn(w, frame + 6);
			}
		}
		return;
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
			w->country[0] = (char)w->io[8];
			w->country[1] = (char)w->io[9];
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

/* One active scan of all channels; with an SSID, asked for by name (which a
 * hidden network answers). */
static inline const char *
b2l_wl_scan_for(struct b2l_wl *w, const uint8_t *ssid, uint32_t ssid_len)
{
	uint8_t p[8 + 72 + 36];
	uint32_t fixed = w->scan_v2 ? 72 : 64, base = 8 + (w->scan_v2 ? 4 : 0);
	int error;

	if (!w->up) {
		return "the interface is not up (wifi 6 first)";
	}
	if (ssid_len > 32) {
		return "an SSID has 1 to 32 bytes";
	}
	__builtin_memset(p, 0, sizeof(p));
	if (ssid_len != 0) {
		b2l_mb_put32(p + base, ssid_len);
		__builtin_memcpy(p + base + 4, ssid, ssid_len);
	}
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

static inline const char *
b2l_wl_scan(struct b2l_wl *w)
{
	return b2l_wl_scan_for(w, NULL, 0);
}

/* ---- join ----------------------------------------------------------------------- */

static inline void
b2l_wl_forget_keys(struct b2l_wl *w)
{
	w->handshake = w->msg2_sent = w->eapol_have = false;
	b2l_wl_wipe(&w->wpa, sizeof(w->wpa));
	b2l_wl_wipe(w->eapol, sizeof(w->eapol));
}

static inline void
b2l_wl_leave(struct b2l_wl *w)
{
	if (!w->up) {
		return;
	}
	w->joining = false;
	w->ssid_len = 0;                             /* first: the link going now is a leave, not a loss */
	b2l_mb_flow_close(&w->mb);
	(void)b2l_wl_cmd(w, WLC_DISASSOC, NULL, 0, 0);
	b2l_wl_link_change(w, false);
	b2l_wl_forget_keys(w);
	w->lost = false;
}

/* An EAPOL frame to the access point. With wait: until the firmware says it
 * has gone, so that message 4 leaves before the keys that would cipher it. */
static inline int
b2l_wl_eapol_send(struct b2l_wl *w, const uint8_t *body, uint32_t len, bool wait)
{
	uint8_t f[14 + LX_WPA_REPLY_MOST];
	int error;

	if (len > LX_WPA_REPLY_MOST) {
		return B2L_MB_E_ARG;
	}
	__builtin_memcpy(f, w->wpa.peer, 6);
	__builtin_memcpy(f + 6, w->mac, 6);
	f[12] = 0x88;
	f[13] = 0x8e;
	__builtin_memcpy(f + 14, body, len);
	error = b2l_wl_tx(w, f, 14 + len);
	b2l_wl_wipe(f, sizeof(f));
	if (error != 0 || !wait) {
		return error;
	}
	uint32_t slot = (w->mb.tx_next + B2L_MB_TX_SLOTS - 1) % B2L_MB_TX_SLOTS;
	for (uint32_t t = 0; w->mb.tx_busy[slot] && t < B2L_WL_TX_WAIT_MS && w->mb.dead == NULL; t++) {
		w->mb.hw->delay_us(w->mb.hw->ctx, 1000);
		b2l_mb_poll(&w->mb);
	}
	return w->mb.tx_busy[slot] ? B2L_MB_E_TIMEOUT : 0;
}

/* A key into the firmware: wl_wsec_key_t (164 bytes) through the wsec_key
 * iovar, as bcmdhd and brcmfmac lay it out. peer NULL: a group key, with the
 * index and the receive counter the access point gave. */
static inline int
b2l_wl_set_key(struct b2l_wl *w, uint32_t index, const uint8_t *key, uint32_t len, const uint8_t *peer, const uint8_t *rsc)
{
	uint8_t k[164];
	int error;

	if (len != 16 && len != 32) {
		return B2L_MB_E_ARG;
	}
	__builtin_memset(k, 0, sizeof(k));
	b2l_mb_put32(k, index);
	b2l_mb_put32(k + 4, len);
	__builtin_memcpy(k + 8, key, len);
	b2l_mb_put32(k + 112, len == 32 ? 2u : 4u);  /* algo: CRYPTO_ALGO_TKIP, CRYPTO_ALGO_AES_CCM */
	b2l_mb_put32(k + 116, peer ? 0 : 2u);        /* flags: WL_PRIMARY_KEY for the group key */
	if (rsc != NULL) {
		b2l_mb_put32(k + 132, 1);                    /* iv_initialized */
		b2l_mb_put32(k + 140, (uint32_t)rsc[2] | (uint32_t)rsc[3] << 8 | (uint32_t)rsc[4] << 16 | (uint32_t)rsc[5] << 24);
		b2l_mb_put16(k + 144, (uint32_t)rsc[0] | (uint32_t)rsc[1] << 8);
	}
	if (peer != NULL) {
		__builtin_memcpy(k + 156, peer, 6);          /* ea */
	}
	error = b2l_wl_set(w, "wsec_key", k, sizeof(k));
	b2l_wl_wipe(k, sizeof(k));
	b2l_wl_wipe(w->io, 16 + sizeof(k));
	return error;
}

static inline bool
b2l_wl_starts(const char *s, const char *with)
{
	while (*with) {
		if (*s++ != *with++) {
			return false;
		}
	}
	return true;
}

/* The handshake's next step: the waiting key message answered and, after
 * message 3 or a group message, the keys put in. Never from inside the
 * receive path: it sends, waits and gives the firmware commands. The join
 * calls it while it waits, and the caller's poll loop for as long as the
 * network is joined (group rekeys). */
static inline void
b2l_wl_service(struct b2l_wl *w)
{
	uint8_t reply[LX_WPA_REPLY_MOST];
	unsigned reply_len = 0;
	const char *why = "";
	int r;

	/* A message that came before the firmware said the link is up waits for it:
	 * nothing can be sent until then. */
	if (!w->eapol_have || !w->handshake || !w->link || w->mb.in_poll || w->mb.dead != NULL) {
		return;
	}
	r = lx_wpa_message(&w->wpa, w->eapol, w->eapol_len, reply, &reply_len, &why);
	w->eapol_have = false;
	b2l_wl_wipe(w->eapol, sizeof(w->eapol));
	if (r == LX_WPA_BAD) {
		b2l_wl_log(w, "handshake: a key message refused: %s\n", why);
		if (w->joining && !w->join_failed && b2l_wl_starts(why, "its signature")) {
			w->join_failed = true;
			w->fail_event = WL_E_PSK_SUP;
			w->fail_status = w->fail_reason = 0;
		} else if (w->joining && !w->join_failed && b2l_wl_starts(why, "its RSN element")) {
			w->join_failed = true;
			w->fail_event = WL_E_PSK_SUP;
			w->fail_status = 0;
			w->fail_reason = WL_REASON_RSN_DIFFERS;
		}
	} else if (r == LX_WPA_ANSWER) {
		int error = b2l_wl_eapol_send(w, reply, reply_len, false);
		w->msg2_sent = w->msg2_sent || error == 0;
		b2l_wl_log(w, "handshake: message 1 in, message 2 %s (%d)\n", error ? "NOT sent" : "out", error);
	} else if (r == LX_WPA_KEYS || r == LX_WPA_GROUP) {
		int sent = b2l_wl_eapol_send(w, reply, reply_len, true);
		int pairwise = r == LX_WPA_KEYS ? b2l_wl_set_key(w, 0, w->wpa.pairwise, w->wpa.pairwise_length, w->wpa.peer, NULL) : 0;
		int group = b2l_wl_set_key(w, w->wpa.group_index, w->wpa.group, w->wpa.group_length, NULL, w->wpa.group_counter);
		b2l_wl_wipe(w->wpa.pairwise, sizeof(w->wpa.pairwise));
		b2l_wl_wipe(w->wpa.group, sizeof(w->wpa.group));
		b2l_wl_log(w, "handshake: %s in, reply %s (%d); %skey for group %u %s (%d)\n", r == LX_WPA_KEYS ? "message 3" : "a new group key",
		    sent ? "NOT sent" : "out", sent, r == LX_WPA_KEYS ? (pairwise ? "pairwise key REFUSED, " : "pairwise key in, ") : "",
		    w->wpa.group_index, group ? "REFUSED" : "in", r == LX_WPA_KEYS ? (pairwise ? pairwise : group) : group);
		if (r == LX_WPA_GROUP) {
			w->rekeys++;
		} else if (sent == 0 && pairwise == 0 && group == 0) {
			w->keyed = true;
			if (w->link && w->os_link != NULL) {
				w->os_link(w->os_ctx, true);
			}
		} else if (w->joining && !w->join_failed) {
			w->join_failed = true;
			w->fail_event = WL_E_PSK_SUP;
			w->fail_status = 1;
			w->fail_reason = 0;
		}
	}
	b2l_wl_wipe(reply, sizeof(reply));
}

static inline int
b2l_wl_hex(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* The RSN element we associate with and repeat in message 2: version 1, the
 * access point's group cipher (CCMP or TKIP), CCMP pairwise, PSK. */
static inline void
b2l_wl_make_rsn(struct b2l_wl *w, const struct b2l_wl_bss *bss, bool *tkip_group)
{
	static const uint8_t base[22] = { 48, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0, 0 };
	const uint8_t *rsn = bss ? b2l_wl_find_rsn(bss) : NULL;

	__builtin_memcpy(w->rsn_ie, base, sizeof(base));
	*tkip_group = rsn != NULL && rsn[4] == 0x00 && rsn[5] == 0x0f && rsn[6] == 0xac && rsn[7] == 2;
	if (*tkip_group) {
		w->rsn_ie[7] = 2;
	}
}

/* Joins a network: by name, at the access point bssid when that is not NULL
 * or all zero (else the one of that name heard best), with a passphrase (8 to
 * 63 characters, or 64 hexadecimal digits), a PMK, or neither for an open
 * network. Neither is ever logged; the caller wipes its own copies. NULL on
 * success, else why not, and w->join_error says it as a number. */
static inline const char *
b2l_wl_join_with(struct b2l_wl *w, const uint8_t *ssid, uint32_t ssid_len, const uint8_t *bssid, const char *passphrase,
    const uint8_t *pmk)
{
	static const uint8_t zero[6] = { 0 }, any[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	uint32_t pass_len = passphrase ? b2l_wl_strlen(passphrase) : 0;
	const struct b2l_wl_bss *best = NULL;
	bool secured = pass_len != 0 || pmk != NULL, tkip_group = false, hex_key = pass_len == 64;
	int error;

	w->join_error = B2L_WL_JOIN_ARGUMENT;
	if (!w->up) {
		w->join_error = B2L_WL_JOIN_FAILED;
		return "the interface is not up (wifi 6 first)";
	}
	if (ssid_len == 0 || ssid_len > 32) {
		return "an SSID has 1 to 32 bytes";
	}
	for (uint32_t i = 0; hex_key && i < 64; i++) {
		hex_key = b2l_wl_hex(passphrase[i]) >= 0;
	}
	if (pass_len != 0 && (pass_len < 8 || pass_len > 63) && !hex_key) {
		return "a passphrase has 8 to 63 characters";
	}
	if (bssid != NULL && __builtin_memcmp(bssid, zero, 6) == 0) {
		bssid = NULL;
	}
	/* The access point: from the last scan, else from one asked for by name. */
	for (unsigned pass = 0; pass < 2 && best == NULL; pass++) {
		if (pass == 1) {
			b2l_wl_log(w, "join: the network is not in the last scan; scanning for it by name\n");
			(void)b2l_wl_scan_for(w, ssid, ssid_len);
		}
		for (unsigned i = 0; i < w->nbss; i++) {
			const struct b2l_wl_bss *b = &w->bss[i];
			if (b->ssid_len == ssid_len && __builtin_memcmp(b->ssid, ssid, ssid_len) == 0 &&
			    (bssid == NULL || __builtin_memcmp(b->bssid, bssid, 6) == 0) && (best == NULL || b->rssi > best->rssi)) {
				best = b;
			}
		}
	}
	if (best == NULL) {
		w->join_error = B2L_WL_JOIN_NOT_FOUND;
		b2l_wl_log(w, "join: no network of that name in range\n");
		return "no network of that name in range";
	}
	uint8_t security = best->security;
	b2l_wl_log(w, "join: %s, network seen as %s on channel %u at %d dBm\n", secured ? "WPA2-PSK, handshake on the host" : "open network",
	    b2l_wl_security_name(security), best->channel, best->rssi);
	if (secured && !(security & WL_SEC_PSK)) {
		w->join_error = B2L_WL_JOIN_UNSUPPORTED;
		return (security & WL_SEC_SAE) ? "WPA3-SAE only: neither this firmware nor the host does SAE" :
		       (security & WL_SEC_EAP) ? "WPA2-Enterprise is not supported" :
		       (security & WL_SEC_WPA1) ? "WPA (the first kind) is not supported" : "this network takes no passphrase";
	}
	if (!secured && (security & (WL_SEC_RSN | WL_SEC_WPA1 | WL_SEC_PRIVACY))) {
		w->join_error = B2L_WL_JOIN_AUTH;
		return "this network needs a passphrase";
	}
	struct b2l_wl_bss chosen = *best;               /* a scan below could overwrite the table */
	b2l_wl_leave(w);
	w->secured = secured;
	(void)b2l_wl_cmd_int(w, WLC_SET_INFRA, 1);
	b2l_wl_make_rsn(w, &chosen, &tkip_group);
	error = b2l_wl_set_int(w, "auth", 0);
	if (error == 0) {
		error = b2l_wl_set_int(w, "wsec", !secured ? 0 : tkip_group ? 0x6 : 0x4);     /* TKIP for the group, AES-CCMP */
	}
	if (error == 0) {
		error = b2l_wl_set_int(w, "wpa_auth", secured ? 0x80 : 0);                    /* WPA2_AUTH_PSK */
	}
	if (error != 0) {
		w->join_error = B2L_WL_JOIN_FAILED;
		b2l_wl_log(w, "join: security settings refused: %d (%s)\n", error, b2l_wl_error(error));
		return "the firmware refused the security settings";
	}
	(void)b2l_wl_set_int(w, "mfp", 0);
	(void)b2l_wl_set_int(w, "sup_wpa", 0);           /* 18.41.117 has none and says -23: fine */
	error = b2l_wl_set(w, "wpaie", w->rsn_ie, secured ? sizeof(w->rsn_ie) : 0);
	if (error != 0) {
		b2l_wl_log(w, "join: wpaie refused (%d, %s): the firmware builds its own RSN element\n", error, b2l_wl_error(error));
	}
	if (secured) {
		if (hex_key) {
			for (unsigned i = 0; i < 32; i++) {
				w->wpa.pmk[i] = (uint8_t)(b2l_wl_hex(passphrase[2 * i]) << 4 | b2l_wl_hex(passphrase[2 * i + 1]));
			}
		} else if (pass_len != 0) {
			b2l_wl_pmk(passphrase, pass_len, ssid, ssid_len, w->wpa.pmk);
		} else {
			__builtin_memcpy(w->wpa.pmk, pmk, 32);
		}
		__builtin_memcpy(w->wpa.own, w->mac, 6);
		__builtin_memcpy(w->wpa.peer, chosen.bssid, 6);
		w->wpa.peer_rsn = NULL;                  /* the last scan's, not an earlier join's */
		b2l_wl_expect_rsn(w, chosen.bssid);
		for (unsigned i = 0; i < 32; i += 4) {
			uint32_t v = w->mb.hw->random32(w->mb.hw->ctx);
			__builtin_memcpy(w->wpa.own_nonce + i, &v, 4);
		}
		w->wpa.rsn = w->rsn_ie;
		w->wpa.rsn_length = sizeof(w->rsn_ie);
		w->wpa.pairwise_length = 16;
		w->wpa.descriptor_version = 2;
		w->handshake = true;
	}
	/* wl_join_params: the SSID, then the access point (all ones: any) and no channel list. */
	uint8_t join[52];
	__builtin_memset(join, 0, sizeof(join));
	b2l_mb_put32(join, ssid_len);
	__builtin_memcpy(join + 4, ssid, ssid_len);
	__builtin_memcpy(join + 36, bssid ? chosen.bssid : any, 6);
	w->assoc_ok = w->keyed = w->join_failed = w->lost = false;
	w->fail_event = w->fail_status = w->fail_reason = 0;
	w->joining = true;
	__builtin_memcpy(w->ssid, ssid, ssid_len);
	w->ssid[ssid_len] = 0;
	w->ssid_len = (uint8_t)ssid_len;
	__builtin_memcpy(w->bssid, chosen.bssid, 6);
	if ((error = b2l_wl_cmd(w, WLC_SET_SSID, join, sizeof(join), 0)) != 0) {
		w->joining = false;
		w->ssid_len = 0;
		b2l_wl_forget_keys(w);
		w->join_error = B2L_WL_JOIN_FAILED;
		b2l_wl_log(w, "join: not started: %d (%s)\n", error, b2l_wl_error(error));
		return "the firmware refused the join";
	}
	for (uint32_t t = 0; t < B2L_WL_JOIN_MS && w->mb.dead == NULL && !w->join_failed; t++) {
		b2l_wl_service(w);
		if (w->link && (w->keyed || !w->secured)) {
			break;
		}
		w->mb.hw->delay_us(w->mb.hw->ctx, 1000);
		b2l_mb_poll(&w->mb);
	}
	w->joining = false;
	if (w->link && (w->keyed || !w->secured) && w->mb.dead == NULL) {
		uint8_t at[6];
		if ((__builtin_memset(at, 0, 6), b2l_wl_cmd(w, WLC_GET_BSSID, at, 6, 6)) == 0 && __builtin_memcmp(at, zero, 6) != 0) {
			__builtin_memcpy(w->bssid, at, 6);
		}
		b2l_wl_log(w, "joined: BSSID %02x:%02x:%02x:%02x:%02x:%02x%s\n", w->bssid[0], w->bssid[1], w->bssid[2], w->bssid[3], w->bssid[4],
		    w->bssid[5], w->secured ? ", keys installed" : "");
		/* The transmit ring now, so that answers from the receive path
		 * never have to wait for it. A WPA2 join made it for message 2. */
		if (!w->mb.flow_open) {
			error = b2l_mb_flow_open(&w->mb, w->bssid, w->mac);
			b2l_wl_log(w, "flow ring %u for transmit: %s\n", B2L_MB_FLOW_RING_ID, error ? "NOT created" : "created");
			if (error != 0) {
				b2l_wl_leave(w);
				w->join_error = B2L_WL_JOIN_FAILED;
				return "joined, but the firmware gave no transmit ring";
			}
		}
		w->join_error = B2L_WL_JOIN_OK;
		return NULL;
	}
	if (w->join_failed) {
		bool no_network = w->fail_event == WL_E_SET_SSID && w->fail_status == 3;
		bool downgrade = w->fail_event == WL_E_PSK_SUP && w->fail_reason == WL_REASON_RSN_DIFFERS;
		w->join_error = no_network ? B2L_WL_JOIN_NOT_FOUND : downgrade ? B2L_WL_JOIN_FAILED : (w->msg2_sent || w->fail_event == WL_E_PSK_SUP) ? B2L_WL_JOIN_AUTH :
		    B2L_WL_JOIN_FAILED;
		b2l_wl_log(w, "join failed: event %s status %u reason %u%s\n", b2l_wl_event_name(w->fail_event), w->fail_status, w->fail_reason,
		    downgrade ? " (the network's protection is not what its beacon says)" :
		    w->join_error == B2L_WL_JOIN_AUTH ? " (the handshake: most often a wrong passphrase)" :
		    w->fail_event == WL_E_SET_SSID ? " (no such network in range, or it refused us)" : "");
	} else {
		w->join_error = w->msg2_sent ? B2L_WL_JOIN_AUTH : B2L_WL_JOIN_TIMEOUT;
		b2l_wl_log(w, "join: nothing decisive within %u ms: link %u, associated %u, keys %u%s\n", B2L_WL_JOIN_MS, w->link, w->assoc_ok, w->keyed,
		    w->msg2_sent ? " (no message 3 after our message 2: most often a wrong passphrase)" : "");
	}
	const char *dead = w->mb.dead;
	b2l_wl_leave(w);
	return dead ? dead : w->join_error == B2L_WL_JOIN_AUTH ? "not joined: the handshake failed" : "not joined";
}

static inline const char *
b2l_wl_join(struct b2l_wl *w, const uint8_t *ssid, uint32_t ssid_len, const char *passphrase)
{
	return b2l_wl_join_with(w, ssid, ssid_len, NULL, passphrase, NULL);
}

/* The joined network as the firmware measures it now. False, and nothing
 * changed, when it does not say or says something impossible. */
static inline bool
b2l_wl_ask(struct b2l_wl *w, uint32_t cmd, int least, int most, int *value)
{
	uint8_t v[4] = { 0 };

	if (!w->link || w->mb.dead != NULL || b2l_wl_cmd(w, cmd, v, 4, 4) != 0) {
		return false;
	}
	int got = (int)b2l_mb_get32(v);
	if (got < least || got > most) {
		return false;
	}
	*value = got;
	return true;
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
