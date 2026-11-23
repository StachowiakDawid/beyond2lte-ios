#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""common/wifi/b2l_msgbuf.h and b2l_wl.h against a model of the BCM4375's
firmware: its ring info and index arrays in the chip's RAM, the five common
rings and one flow ring in host memory it reaches by DMA, an ioctl handler
for the commands the driver sends, scan and join events, and an access point
behind it that answers ARP and ICMP echo. The model refuses what the real
firmware would not understand (wrong item sizes, work before host-ready, a
scan request of the wrong version, a PMK that is not PBKDF2 of the
passphrase). The passphrase must never appear in the log."""
from pathlib import Path
import hashlib, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
TEST = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "b2l_wl.h"

#define RAM_BASE 0x170000u
#define RAM_SIZE 0x190000u
#define SHARED 0x24f8bcu
#define RING_INFO 0x2ae514u
#define RINGMEM 0x2ae600u
#define IDX_H2D_W 0x2ae700u
#define IDX_H2D_R 0x2ae800u
#define IDX_D2H_W 0x2ae900u
#define IDX_D2H_R 0x2ae980u
#define D2H_MB 0x2ae9e4u
#define DMA_PA 0x8a000000ull
#define PASS "correct horse battery"
static const uint8_t AP_MAC[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01 }, CHIP_MAC[6] = { 0x00, 0x90, 0x4c, 0x11, 0x22, 0x33 };
static const uint8_t BOOT_MAC[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x09 };
#define AP_IP 0xc0000201u
#define OUR_IP 0xc000020au

static struct {
 uint8_t tcm[RAM_SIZE], dma[B2L_MB_DMA_BYTES];
 uint64_t now_us; uint32_t win, mailboxint, mask, stride, db0, db1;
 int link_down, dead, scan_v2, v6, faults; char fault[160];
 /* firmware state */
 uint16_t h2d_r[3], d2h_w[3]; uint64_t resp[8], evt[8], rxb[600]; uint32_t resp_id[8], evt_id[8], rxb_id[600]; unsigned nresp, nevt, nrx;
 int hostready, isup, flow, clm_bytes, clm_begun, clm_done; uint8_t mac[6], mask_ev[27], pmk[32], sae[64]; char country[4];
 uint32_t auth, wsec, wpa_auth, sup, infra; int have_pmk, wpaie_len;
 struct { uint64_t at; uint32_t type, status, reason, flags; int scan; } q[32]; unsigned nq;
 uint32_t tx_seen, echo_from_host; uint8_t last_tx[1600]; uint32_t last_tx_len;
 char log[65536]; size_t log_len;
} m;
static uint8_t expect_pmk[32], clm_blob[3001];
static struct b2l_wl wl;                 /* 24 KiB of buffers: not on the stack */
static uint32_t os_frames, os_last_len; static uint8_t os_last[1600]; static int os_link_state = -1;

static void fault(const char *what) { if (!m.faults++) snprintf(m.fault, sizeof m.fault, "%s at %llu us", what, (unsigned long long)m.now_us); }
static uint32_t t32(uint32_t a) { uint32_t v; assert(a >= RAM_BASE && a + 4 <= RAM_BASE + RAM_SIZE); memcpy(&v, m.tcm + (a - RAM_BASE), 4); return v; }
static void t32w(uint32_t a, uint32_t v) { assert(a >= RAM_BASE && a + 4 <= RAM_BASE + RAM_SIZE); memcpy(m.tcm + (a - RAM_BASE), &v, 4); }
static uint16_t t16(uint32_t a) { uint16_t v; memcpy(&v, m.tcm + (a - RAM_BASE), 2); return v; }
static void t16w(uint32_t a, uint16_t v) { memcpy(m.tcm + (a - RAM_BASE), &v, 2); }
static uint8_t *host(uint64_t pa, uint32_t n) { if (pa < DMA_PA || pa + n > DMA_PA + sizeof m.dma) { fault("DMA outside the host's region"); return m.dma; } return m.dma + (pa - DMA_PA); }
static uint64_t ring_pa(unsigned i) { return t32(RINGMEM + i * 16 + 8) | (uint64_t)t32(RINGMEM + i * 16 + 12) << 32; }
static uint32_t ring_depth(unsigned i) { return t16(RINGMEM + i * 16 + 4); }
static uint32_t ring_item(unsigned i) { return t16(RINGMEM + i * 16 + 6); }

/* device to host: one item on completion ring `which` (2..4) */
static void d2h(unsigned which, const uint8_t *item) {
 unsigned k = which - 2; uint32_t depth = ring_depth(which), size = ring_item(which);
 uint16_t r = t16(IDX_D2H_R + k * m.stride);
 if ((uint16_t)((m.d2h_w[k] + 1) % depth) == r) { fault("completion ring full"); return; }
 memcpy(host(ring_pa(which) + m.d2h_w[k] * size, size), item, size);
 m.d2h_w[k] = (uint16_t)((m.d2h_w[k] + 1) % depth); t16w(IDX_D2H_W + k * m.stride, m.d2h_w[k]); m.mailboxint |= 1;
}
static void event(uint32_t type, uint32_t status, uint32_t reason, uint32_t flags, const uint8_t *addr, const uint8_t *data, uint32_t n) {
 uint8_t item[40] = { 0 }, *b; uint32_t off = t32(SHARED + 36);
 if (!(m.mask_ev[type / 8] & (1u << (type % 8)))) return;
 if (!m.nevt) { fault("no event buffer posted"); return; }
 m.nevt--; b = host(m.evt[m.nevt], 8192) + off; memset(b, 0, 72);
 b[12] = 0x88; b[13] = 0x6c; b[19] = 0x00; b[20] = 0x10; b[21] = 0x18; b[23] = 1;
 b[26] = (uint8_t)(flags >> 8); b[27] = (uint8_t)flags; b[31] = (uint8_t)type; b[35] = (uint8_t)status; b[39] = (uint8_t)reason;
 b[44] = (uint8_t)(n >> 24); b[45] = (uint8_t)(n >> 16); b[46] = (uint8_t)(n >> 8); b[47] = (uint8_t)n; if (addr) memcpy(b + 48, addr, 6);
 if (n) memcpy(b + 72, data, n);
 item[0] = MB_EVENT; b2l_mb_put32(item + 4, m.evt_id[m.nevt]); b2l_mb_put16(item + 12, 72 + n); d2h(2, item);
}
static void later(uint32_t ms, uint32_t type, uint32_t status, uint32_t reason, uint32_t flags, int scan) {
 assert(m.nq < 32); m.q[m.nq].at = m.now_us + ms * 1000ull; m.q[m.nq].type = type; m.q[m.nq].status = status; m.q[m.nq].reason = reason;
 m.q[m.nq].flags = flags; m.q[m.nq].scan = scan; m.nq++;
}
/* a frame from the air to the host */
static void rx_frame(const uint8_t *f, uint32_t n) {
 uint8_t item[40] = { 0 }; uint32_t off = t32(SHARED + 36);
 if (!m.nrx) { fault("no rx buffer posted"); return; }
 m.nrx--; memcpy(host(m.rxb[m.nrx], 2048) + off, f, n);
 item[0] = MB_RX_CPL; b2l_mb_put32(item + 4, m.rxb_id[m.nrx]); b2l_mb_put16(item + 14, n); b2l_mb_put16(item + 18, 1); d2h(4, item);
}
static uint16_t csum(const uint8_t *p, uint32_t n) { uint32_t s = 0; for (uint32_t i = 0; i + 1 < n; i += 2) s += (uint32_t)p[i] << 8 | p[i + 1]; if (n & 1) s += (uint32_t)p[n - 1] << 8; while (s >> 16) s = (s & 0xffff) + (s >> 16); return (uint16_t)~s; }
/* the access point's side of the air */
static void air(const uint8_t *f, uint32_t n) {
 uint8_t r[1600];
 m.tx_seen++; memcpy(m.last_tx, f, n); m.last_tx_len = n;
 if (n >= 42 && f[12] == 0x08 && f[13] == 0x06 && f[21] == 1 && b2l_wl_be32(f + 38) == AP_IP) {
  memcpy(r, f, 42); memcpy(r, f + 6, 6); memcpy(r + 6, AP_MAC, 6); r[21] = 2; memcpy(r + 22, AP_MAC, 6); memcpy(r + 28, f + 38, 4);
  memcpy(r + 32, f + 22, 10); rx_frame(r, 42);
 } else if (n >= 42 && f[12] == 0x08 && f[13] == 0x00 && f[23] == 1 && f[34] == 8 && b2l_wl_be32(f + 30) == AP_IP && !memcmp(f, AP_MAC, 6)) {
  if (csum(f + 14, 20) != 0 || csum(f + 34, n - 34) != 0) { fault("bad checksum in an echo request"); return; }
  memcpy(r, f, n); memcpy(r, f + 6, 6); memcpy(r + 6, AP_MAC, 6); memcpy(r + 26, f + 30, 4); memcpy(r + 30, f + 26, 4); r[34] = 0;
  r[36] = r[37] = 0; uint16_t c = csum(r + 34, n - 34); r[36] = (uint8_t)(c >> 8); r[37] = (uint8_t)c; rx_frame(r, n);
 } else if (n >= 42 && f[12] == 0x08 && f[13] == 0x00 && f[23] == 1 && f[34] == 0) m.echo_from_host++;
}
static void bss(uint8_t *b, const uint8_t *bssid, const char *ssid, int rssi, int ch, int kind) {
 static const uint8_t rsn_psk[] = { 48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 2, 0, 0 };
 static const uint8_t rsn_sae[] = { 48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 8, 0xc0, 0 };
 memset(b, 0, 160); b2l_mb_put32(b, 109); b2l_mb_put32(b + 4, 160); memcpy(b + 8, bssid, 6); b2l_mb_put16(b + 16, kind ? 0x11 : 0x01);
 b[18] = (uint8_t)strlen(ssid); memcpy(b + 19, ssid, strlen(ssid)); b2l_mb_put16(b + 72, 0x1000 | ch); b2l_mb_put16(b + 78, (uint16_t)rssi);
 b[88] = (uint8_t)ch; b2l_mb_put16(b + 116, 128); b2l_mb_put32(b + 120, kind ? 22 : 6); b[128] = 0; b[129] = 4; memcpy(b + 130, "abcd", 4);
 if (kind) memcpy(b + 128, kind == 2 ? rsn_sae : rsn_psk, 22);
}
static void scan_result(int which) {
 uint8_t d[12 + 160]; static const uint8_t other[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 }, third[6] = { 0x02, 0x99, 0x88, 0x77, 0x66, 0x55 };
 memset(d, 0, sizeof d); b2l_mb_put32(d, sizeof d); b2l_mb_put32(d + 4, 109); b2l_mb_put16(d + 8, 0x1234); b2l_mb_put16(d + 10, 1);
 if (which == 0) bss(d + 12, other, "Cafe", -71, 36, 0);
 else if (which == 1) bss(d + 12, AP_MAC, "TestNet", -48, 6, 1);
 else if (which == 2) bss(d + 12, third, "Only3", -80, 11, 2);
 else bss(d + 12, AP_MAC, "TestNet", -44, 6, 1);                 /* the same network again, stronger */
 event(WL_E_ESCAN_RESULT, WL_STATUS_PARTIAL, 0, 0, NULL, d, sizeof d);
}
static int32_t ioctl(uint32_t cmd, uint8_t *b, uint32_t in, uint32_t *out) {
 *out = 0;
 if (cmd == WLC_GET_VAR || cmd == WLC_SET_VAR) {
  const char *name = (const char *)b; uint32_t at = (uint32_t)strlen(name) + 1; uint8_t *d = b + at; uint32_t n = in - at; int set = cmd == WLC_SET_VAR;
  if (!strcmp(name, "cur_etheraddr")) { if (set) { if (m.isup || n != 6) return -5; memcpy(m.mac, d, 6); } else { memcpy(b, m.mac, 6); *out = 6; } return 0; }
  if (!strcmp(name, "ver") && !set) { *out = (uint32_t)snprintf((char *)b, 256, "wl0: Jul 19 2022 02:10:11 version 18.41.117 (model) FWID 01-1b4772fd\n") + 1; return 0; }
  if (!strcmp(name, "clmver") && !set) { *out = (uint32_t)snprintf((char *)b, 256, "API: 18.2 Data: %s\nmore", m.clm_done ? "9.9.7 beyond" : "built-in") + 1; return 0; }
  if (!strcmp(name, "scan_ver") && !set) { if (!m.scan_v2) return -23; b2l_mb_put32(b, 2); *out = 4; return 0; }
  if (!strcmp(name, "event_msgs")) { if (set) { if (n < 16) return -14; memcpy(m.mask_ev, d, n > 27 ? 27 : n); } else { memcpy(b, m.mask_ev, 27); *out = 27; } return 0; }
  if (!strcmp(name, "clmload") && set) {
   uint32_t flag = b2l_mb_get16(d), len = b2l_mb_get32(d + 4);
   if ((flag >> 12) != 1 || b2l_mb_get16(d + 2) != 2 || len + 12 != n || len > 1400) return -2;
   if (flag & 2) { m.clm_bytes = 0; m.clm_begun = 1; }
   if (!m.clm_begun || m.clm_bytes + len > sizeof clm_blob || memcmp(clm_blob + m.clm_bytes, d + 12, len)) return -2;
   m.clm_bytes += (int)len; if (flag & 4) { m.clm_done = m.clm_bytes == (int)sizeof clm_blob; if (!m.clm_done) return -2; }
   return 0;
  }
  if (!strcmp(name, "country")) { if (set) { if (n != 12 || (int32_t)b2l_mb_get32(d + 4) != -1) return -2; memcpy(m.country, d + 8, 2); }
   else { memset(b, 0, 12); memcpy(b, m.country, 2); b2l_mb_put32(b + 4, 7); memcpy(b + 8, m.country, 2); *out = 12; } return 0; }
  if (!strcmp(name, "escan") && set) {
   uint32_t fixed = m.scan_v2 ? 72 : 64;
   if (!m.isup) return -4;
   if (b2l_mb_get32(d) != (m.scan_v2 ? 2u : 1u) || b2l_mb_get16(d + 4) != 1 || n != 8 + fixed + 36) return -2;
   if (m.scan_v2 && (b2l_mb_get16(d + 8) != 2 || b2l_mb_get16(d + 10) != fixed + 36)) return -2;
   const uint8_t *p = d + 8 + (m.scan_v2 ? 4 : 0);
   if (b2l_mb_get32(p) != 0 || p[36] != 0xff || p[41] != 0xff || p[42] != 2 || b2l_mb_get32(d + 8 + fixed - 4) != 0x10000) return -2;
   if ((int32_t)b2l_mb_get32(d + 8 + fixed - 20) != -1 || (int32_t)b2l_mb_get32(d + 8 + fixed - 8) != -1) return -2;
   for (int i = 0; i < 4; i++) later(100 + 150 * i, WL_E_ESCAN_RESULT, WL_STATUS_PARTIAL, 0, 0, i);
   later(900, WL_E_ESCAN_RESULT, 0, 0, 0, -1); return 0;
  }
  if (set && n >= 4) {
   uint32_t v = b2l_mb_get32(d);
   if (!strcmp(name, "mpc")) return 0;
   if (!strcmp(name, "auth")) { m.auth = v; return 0; }
   if (!strcmp(name, "wsec")) { m.wsec = v; return 0; }
   if (!strcmp(name, "wpa_auth")) { m.wpa_auth = v; return 0; }
   if (!strcmp(name, "mfp")) return 0;
   if (!strcmp(name, "sup_wpa")) { m.sup = v; return 0; }
   if (!strcmp(name, "wpaie")) { m.wpaie_len = (int)n; return 0; }
   if (!strcmp(name, "sae_password")) { if (n != 130 || b2l_mb_get16(d) > 63) return -2; memset(m.sae, 0, sizeof m.sae); memcpy(m.sae, d + 2, b2l_mb_get16(d)); return 0; }
  }
  if (set && !strcmp(name, "wpaie")) { m.wpaie_len = 0; return 0; }
  return -23;
 }
 switch (cmd) {
 case WLC_UP: m.isup = 1; return 0;
 case WLC_SET_INFRA: m.infra = b2l_mb_get32(b); return 0;
 case WLC_SET_PM: case WLC_SET_SCAN_CHANNEL_TIME: case WLC_SET_SCAN_UNASSOC_TIME: return in == 4 ? 0 : -2;
 case WLC_DISASSOC: return 0;
 case WLC_GET_RSSI: b2l_mb_put32(b, (uint32_t)-47); *out = 4; return 0;
 case WLC_SET_WSEC_PMK: if (in != 132 || b2l_mb_get16(b) != 32 || b2l_mb_get16(b + 2) != 0) return -2; memcpy(m.pmk, b + 4, 32); m.have_pmk = 1; return 0;
 case WLC_SET_SSID: {
  uint32_t n = b2l_mb_get32(b); int ours = n == 7 && !memcmp(b + 4, "TestNet", 7), open = n == 4 && !memcmp(b + 4, "Cafe", 4), three = n == 5 && !memcmp(b + 4, "Only3", 5);
  if (!m.isup) return -4;
  if (in != 36 || m.infra != 1) return -2;
  if (ours && (m.wsec != 4 || m.wpa_auth != 0x80 || m.sup != 1 || m.auth != 0 || !m.have_pmk || m.wpaie_len != 22)) { later(300, WL_E_SET_SSID, 1, 0, 0, -1); return 0; }
  if (open && (m.wsec || m.wpa_auth || m.sup)) { later(300, WL_E_SET_SSID, 1, 0, 0, -1); return 0; }
  if (three && (m.wpa_auth != 0x40000 || m.auth != 3 || m.sup != 1 || strcmp((char *)m.sae, PASS))) { later(300, WL_E_SET_SSID, 1, 0, 0, -1); return 0; }
  if (!ours && !open && !three) { later(2500, WL_E_SET_SSID, 3, 0, 0, -1); return 0; }
  later(200, WL_E_AUTH, 0, 0, 0, -1); later(260, WL_E_ASSOC, 0, 0, 0, -1); later(300, WL_E_LINK, 0, 0, 1, -1); later(310, WL_E_SET_SSID, 0, 0, 0, -1);
  if (ours && memcmp(m.pmk, expect_pmk, 32)) { later(3300, WL_E_PSK_SUP, 2, 15, 0, -1); later(3350, WL_E_DEAUTH, 0, 15, 0, -1); later(3400, WL_E_LINK, 0, 2, 0, -1); }
  else if (!open) later(420, WL_E_PSK_SUP, 6, 0, 0, -1);
  return 0; }
 }
 return -23;
}
static void h2d_item(unsigned ring, const uint8_t *it) {
 uint8_t done[40] = { 0 };
 if (ring == 0 && (it[0] == MB_IOCTL_RESP_POST || it[0] == MB_EVENT_POST)) {
  uint64_t pa = b2l_mb_get32(it + 16) | (uint64_t)b2l_mb_get32(it + 20) << 32;
  if (b2l_mb_get16(it + 8) != 8192) fault("control buffer of the wrong size");
  if (it[0] == MB_IOCTL_RESP_POST) { assert(m.nresp < 8); m.resp[m.nresp] = pa; m.resp_id[m.nresp++] = b2l_mb_get32(it + 4); }
  else { assert(m.nevt < 8); m.evt[m.nevt] = pa; m.evt_id[m.nevt++] = b2l_mb_get32(it + 4); }
 } else if (ring == 1 && it[0] == MB_RX_POST) {
  if (b2l_mb_get16(it + 10) != 2048 || m.nrx >= 600) fault("bad rx post");
  else { m.rxb[m.nrx] = b2l_mb_get32(it + 24) | (uint64_t)b2l_mb_get32(it + 28) << 32; m.rxb_id[m.nrx++] = b2l_mb_get32(it + 4); }
 } else if (ring == 0 && it[0] == MB_IOCTL_REQ) {
  uint32_t in = b2l_mb_get16(it + 14), cap = b2l_mb_get16(it + 16), out = 0; uint8_t *buf, *resp;
  uint64_t pa = b2l_mb_get32(it + 24) | (uint64_t)b2l_mb_get32(it + 28) << 32;
  if (b2l_mb_get32(it + 4) != 0xfffe || in > 8192 || !m.nresp) { fault("bad ioctl request"); return; }
  buf = host(pa, 8192); m.nresp--; resp = host(m.resp[m.nresp], 8192); memcpy(resp, buf, in);
  int32_t st = ioctl(b2l_mb_get32(it + 8), resp, in, &out);
  done[0] = MB_IOCTL_ACK; d2h(2, done);
  done[0] = MB_IOCTL_CPL; b2l_mb_put32(done + 4, m.resp_id[m.nresp]); b2l_mb_put16(done + 8, (uint16_t)st); b2l_mb_put16(done + 12, out < cap ? out : cap);
  b2l_mb_put16(done + 14, b2l_mb_get16(it + 12)); b2l_mb_put32(done + 16, b2l_mb_get32(it + 8)); d2h(2, done);
 } else if (ring == 0 && it[0] == MB_FLOW_CREATE) {
  if (b2l_mb_get16(it + 22) != 2 || b2l_mb_get16(it + 28) != 512 || b2l_mb_get16(it + 30) != 48 || memcmp(it + 14, m.mac, 6)) fault("bad flow ring create");
  m.flow = 1; t32w(RINGMEM + 5 * 16 + 4, 512 | 48 << 16); t32w(RINGMEM + 5 * 16 + 8, b2l_mb_get32(it + 32)); t32w(RINGMEM + 5 * 16 + 12, b2l_mb_get32(it + 36));
  m.h2d_r[2] = 0; t16w(IDX_H2D_R + 2 * m.stride, 0);
  done[0] = MB_FLOW_CREATE_CPL; b2l_mb_put16(done + 10, 2); d2h(2, done);
 } else if (ring == 0 && it[0] == MB_FLOW_DELETE) {
  m.flow = 0; done[0] = MB_FLOW_DELETE_CPL; b2l_mb_put16(done + 10, 2); d2h(2, done);
 } else if (ring == 2 && it[0] == MB_TX_POST) {
  uint8_t f[1600]; uint32_t n = b2l_mb_get16(it + 42); uint64_t pa = b2l_mb_get32(it + 32) | (uint64_t)b2l_mb_get32(it + 36) << 32;
  if (!m.flow || it[22] != 1 || it[23] != 1 || n > 1500) { fault("bad tx post"); return; }
  memcpy(f, it + 8, 14); memcpy(f + 14, host(pa, n), n);
  done[0] = MB_TX_STATUS; b2l_mb_put32(done + 4, b2l_mb_get32(it + 4)); b2l_mb_put16(done + 10, 2); d2h(3, done);
  air(f, 14 + n);
 } else fault("message the firmware does not know");
}
static void fw_run(void) {
 if (m.dead || m.link_down) return;
 for (unsigned ring = 0; ring < 3; ring++) {
  unsigned entry = ring < 2 ? ring : 5; uint32_t depth, size; uint16_t w = t16(IDX_H2D_W + ring * m.stride);
  if (ring == 2 && !m.flow) continue;
  depth = ring_depth(entry); size = ring_item(entry);
  if ((ring == 0 && (depth != 64 || size != 40)) || (ring == 1 && (depth != 512 || size != 32))) { fault("submit ring of the wrong shape"); return; }
  if (w != m.h2d_r[ring] && !m.hostready && ring == 0 && host(ring_pa(0) + m.h2d_r[0] * 40, 40)[0] == MB_IOCTL_REQ) { fault("ioctl before host-ready"); return; }
  while (m.h2d_r[ring] != w) {
   uint8_t it[48]; memcpy(it, host(ring_pa(entry) + m.h2d_r[ring] * size, size), size);
   m.h2d_r[ring] = (uint16_t)((m.h2d_r[ring] + 1) % depth); t16w(IDX_H2D_R + ring * m.stride, m.h2d_r[ring]); h2d_item(ring, it);
  }
 }
 for (unsigned i = 0; i < m.nq;) {
  if (m.q[i].at > m.now_us) { i++; continue; }
  if (m.q[i].scan >= 0) scan_result(m.q[i].scan); else event(m.q[i].type, m.q[i].status, m.q[i].reason, m.q[i].flags, AP_MAC, NULL, 0);
  memmove(&m.q[i], &m.q[i + 1], (m.nq - i - 1) * sizeof m.q[0]); m.nq--;
 }
}

static uint32_t rd(void *c, enum b2l_pcie_block b, uint32_t off) {
 (void)c;
 if (b == B2L_PCIE_ELBI && off == ELBI_LINK_STATE) return m.link_down ? 0x00 : 0x11;
 if (m.link_down) { fault("access over a dead link"); return 0xffffffffu; }
 if (b == B2L_PCIE_CFG && off == 0x80) return m.win;
 if (b == B2L_PCIE_BAR2) { if (off < RAM_BASE || off + 4 > RAM_BASE + RAM_SIZE || (off & 3)) { fault("TCM read outside RAM"); return 0; } return t32(off); }
 if (b == B2L_PCIE_BAR0) {
  if (m.win != 0x18003000) { fault("BAR0 read with the window elsewhere"); return 0; }
  if (off == 0xc30) return m.mailboxint;
  if (off == 0xc34) return m.mask;
 }
 fault("unexpected read"); return 0;
}
static void wr(void *c, enum b2l_pcie_block b, uint32_t off, uint32_t v) {
 (void)c;
 if (m.link_down) { fault("access over a dead link"); return; }
 if (b == B2L_PCIE_CFG && off == 0x80) { m.win = v; return; }
 if (b == B2L_PCIE_BAR2) { if (off < RAM_BASE || off + 4 > RAM_BASE + RAM_SIZE || (off & 3)) { fault("TCM write outside RAM"); return; } t32w(off, v); return; }
 if (b == B2L_PCIE_BAR0 && m.win == 0x18003000) {
  if (off == 0xc30) { m.mailboxint &= ~v; return; }
  if (off == 0xc34) { m.mask = v; if (v) fault("an interrupt source was enabled"); return; }
  if (off == 0xa24) { uint32_t cap = t32(SHARED + 84); m.db1++;
   if ((cap & 0xff) != (m.v6 ? 6u : 7u) || !(cap & 0x400) || !(cap & 0x1000) || !(cap & 0x800000) || !(cap & 0x20000) || t32(SHARED + 88) == 0) fault("host capabilities not as bcmdhd writes them");
   if (t32(SHARED + 52) != 8 || t32(SHARED + 56) == 0 || t32(SHARED + 64) || t32(SHARED + 68)) fault("scratch buffer wrong, or a ring-update buffer written");
   if (ring_item(3) != (m.v6 ? 16u : 24u) || ring_item(4) != (m.v6 ? 32u : 40u) || ring_depth(3) != 1024 || ring_depth(4) != 512 || ring_item(2) != 24) fault("completion ring of the wrong shape");
   m.hostready = 1; return; }
  if (off == 0xa20) { m.db0++; fw_run(); return; }
 }
 fault("unexpected write");
}
static uint16_t rd16(void *c, enum b2l_pcie_block b, uint32_t off) { (void)c; if (b != B2L_PCIE_BAR2 || m.link_down || (off & 1)) { fault("bad 16-bit read"); return 0; } return t16(off); }
static void wr16(void *c, enum b2l_pcie_block b, uint32_t off, uint16_t v) {
 (void)c; if (b != B2L_PCIE_BAR2 || m.link_down || (off & 1)) { fault("bad 16-bit write"); return; }
 int ours = (off >= IDX_H2D_W && off < IDX_H2D_W + 3 * m.stride) || (off >= IDX_D2H_R && off < IDX_D2H_R + 3 * m.stride);
 if (!ours || (off - (off >= IDX_D2H_R ? IDX_D2H_R : IDX_H2D_W)) % m.stride) fault("index written that is not the host's");
 t16w(off, v);
}
static void delay_us(void *c, uint32_t us) { (void)c; m.now_us += us; fw_run(); }
static void logf_(void *c, const char *fmt, ...) {
 (void)c; va_list ap; va_start(ap, fmt); int n = vsnprintf(m.log + m.log_len, sizeof m.log - m.log_len, fmt, ap); va_end(ap);
 assert(n > 0 && fmt[strlen(fmt) - 1] == '\n'); m.log_len += (size_t)n; assert(m.log_len < sizeof m.log);
}
static uint32_t rnd(void *c) { (void)c; return 4; }
static const struct b2l_pcie_io io = { NULL, rd, wr, delay_us, logf_, rnd, rd16, wr16 };
static void dput(void *c, uint32_t off, const void *s, uint32_t n) { (void)c; assert(off + n <= sizeof m.dma); memcpy(m.dma + off, s, n); }
static void dget(void *c, uint32_t off, void *d, uint32_t n) { (void)c; assert(off + n <= sizeof m.dma); memcpy(d, m.dma + off, n); }
static void dzero(void *c, uint32_t off, uint32_t n) { (void)c; assert(off + n <= sizeof m.dma); memset(m.dma + off, 0, n); }
static const struct b2l_dma dma = { NULL, dput, dget, dzero, DMA_PA, B2L_MB_DMA_BYTES };
static void os_rx(void *c, const uint8_t *f, uint32_t n) { (void)c; os_frames++; os_last_len = n; memcpy(os_last, f, n); }
static void os_link(void *c, bool up) { (void)c; os_link_state = up; }

static struct b2l_pcie_result boot(int stride, int v6, int scan_v2) {
 struct b2l_pcie_result r; memset(&m, 0, sizeof m); memset(&r, 0, sizeof r); memset(&wl, 0, sizeof wl); os_frames = 0; os_link_state = -1;
 m.stride = (uint32_t)stride; m.v6 = v6; m.scan_v2 = scan_v2; memset(m.dma, 0xa5, sizeof m.dma); memcpy(m.mac, CHIP_MAC, 6); m.mask_ev[0] = 0; m.win = 0x18000000;
 uint32_t flags = 0x30040000u | (v6 ? 6 : 7) | (stride == 2 ? 0x100000 : 0);
 t32w(SHARED, flags); t32w(SHARED + 32, 511u << 16); t32w(SHARED + 36, 0); t32w(SHARED + 40, 0x2ae9e0); t32w(SHARED + 44, D2H_MB); t32w(SHARED + 48, RING_INFO);
 t32w(RING_INFO, RINGMEM); t32w(RING_INFO + 4, IDX_H2D_W); t32w(RING_INFO + 8, IDX_H2D_R); t32w(RING_INFO + 12, IDX_D2H_W); t32w(RING_INFO + 16, IDX_D2H_R);
 t32w(RING_INFO + 52, 40 | 42u << 16); t32w(RING_INFO + 56, 3);
 r.link_left_up = true; r.shared = SHARED; r.shared_flags = flags; r.ram_base = RAM_BASE; r.ram_size = RAM_SIZE; r.pcie2_base = 0x18003000; r.pcie2_rev = 64;
 b2l_wl_init(&wl); wl.os_rx = os_rx; wl.os_link = os_link;
 return r;
}
#define NO_FAULT() do { if (m.faults) fprintf(stderr, "fault: %s\n%s", m.fault, m.log); assert(m.faults == 0); } while (0)
#define OK(e) do { const char *why_ = (e); if (why_) fprintf(stderr, "failed: %s\n%s", why_, m.log); assert(!why_); } while (0)

int main(int argc, char **argv) {
 struct b2l_pcie_result r; const char *why; uint8_t pmk[32];
 assert(argc == 3);
 for (unsigned i = 0; i < sizeof clm_blob; i++) clm_blob[i] = (uint8_t)(i * 5 + 1);
 /* PBKDF2 against hashlib, for two SSIDs. */
 for (int i = 0; i < 32; i++) { unsigned v; sscanf(argv[1] + 2 * i, "%2x", &v); expect_pmk[i] = (uint8_t)v; }
 b2l_wl_pmk(PASS, (uint32_t)strlen(PASS), (const uint8_t *)"TestNet", 7, pmk); assert(!memcmp(pmk, expect_pmk, 32));
 { uint8_t other[32]; for (int i = 0; i < 32; i++) { unsigned v; sscanf(argv[2] + 2 * i, "%2x", &v); other[i] = (uint8_t)v; }
   b2l_wl_pmk("password", 8, (const uint8_t *)"IEEE", 4, pmk); assert(!memcmp(pmk, other, 32)); }

 for (int variant = 0; variant < 3; variant++) {
  /* 0: IPC 7, 4-byte index stride, scan v2 (the phone). 1: 2-byte stride, scan v1. 2: IPC 6. */
  r = boot(variant == 1 ? 2 : 4, variant == 2, variant != 1);
  OK(b2l_mb_start(&wl.mb, &io, &dma, &r)); NO_FAULT();
  assert(m.nresp == 8 && m.nevt == 8 && m.nrx == 511 && m.hostready && m.db1 == 1 && m.db0 >= 2 && m.mask == 0 && m.win == 0x18003000);
  assert(strstr(m.log, "msgbuf: ring info at 0x2ae514") && strstr(m.log, variant == 1 ? "stride 2" : "stride 4"));
  /* wifi 6: MAC, CLM, version, country, events, up. */
  OK(b2l_wl_up(&wl, BOOT_MAC, clm_blob, sizeof clm_blob, "PL")); NO_FAULT();
  assert(wl.up && m.isup && m.clm_done && !memcmp(m.mac, BOOT_MAC, 6) && !memcmp(wl.mac, BOOT_MAC, 6) && !memcmp(m.country, "PL", 2));
  assert((m.mask_ev[8] & 0x20) && (m.mask_ev[0] & 1) && (m.mask_ev[2] & 1) && (m.mask_ev[5] & 0x40) && wl.scan_v2 == (variant != 1));
  assert(strstr(m.log, "chip MAC address 00:90:4c:11:22:33") && strstr(m.log, "MAC address from the boot image set: 02:00:00:00:00:09"));
  assert(strstr(m.log, "regulatory blob: 3001 bytes downloaded") && strstr(m.log, "firmware: wl0: Jul 19 2022 02:10:11 version 18.41.117 (model)"));
  assert(strstr(m.log, "regulatory data: API: 18.2 Data: 9.9.7 beyond") && strstr(m.log, "country PL asked (0); the firmware reports PL  revision 7"));
  assert(strstr(m.log, "interface up; scan parameters version"));
  /* scan: three networks, the repeated one once, strongest first. */
  m.log_len = 0; OK(b2l_wl_scan(&wl)); NO_FAULT();
  assert(wl.nbss == 3 && !strcmp(wl.bss[0].ssid, "TestNet") && wl.bss[0].rssi == -44 && wl.bss[0].channel == 6 && wl.bss[0].security == (WL_SEC_PRIVACY | WL_SEC_RSN | WL_SEC_PSK));
  assert(strstr(m.log, "scan finished with status 0: 3 networks (5 result events)"));
  assert(strstr(m.log, "  02:aa:bb:cc:dd:01  ch   6   -44 dBm  WPA2-PSK      TestNet") && strstr(m.log, "  02:11:22:33:44:55  ch  36   -71 dBm  open          Cafe"));
  assert(strstr(m.log, "WPA3-SAE      Only3") && m.nevt == 8);
  /* join with the right passphrase; the system is told once the keys are in. */
  m.log_len = 0; OK(b2l_wl_join(&wl, (const uint8_t *)"TestNet", 7, PASS)); NO_FAULT();
  assert(wl.link && wl.keyed && os_link_state == 1 && m.flow && wl.mb.flow_open && !memcmp(wl.bssid, AP_MAC, 6) && !memcmp(m.pmk, expect_pmk, 32));
  assert(strstr(m.log, "join: WPA2-PSK, firmware supplicant, network seen in the last scan as WPA2-PSK") && strstr(m.log, "joined: BSSID 02:aa:bb:cc:dd:01, keys installed"));
  assert(strstr(m.log, "event PSK_SUP (46) status 6") && strstr(m.log, "flow ring 2 for transmit: created") && !strstr(m.log, PASS) && !strstr(m.log, "horse"));
  for (unsigned i = 0; i + 32 <= sizeof wl.io; i++) assert(memcmp(wl.io + i, expect_pmk, 32));
  /* ping the gateway through our own end point: ARP, then three echoes. */
  wl.ip = OUR_IP; wl.mask = 0xffffff00; wl.gw = AP_IP; wl.answer = true; m.log_len = 0;
  assert(b2l_wl_ping(&wl, AP_IP, 3) == 3); NO_FAULT();
  assert(strstr(m.log, "ping: 192.0.2.1 is at 02:aa:bb:cc:dd:01") && strstr(m.log, "ping: reply 3 from 192.0.2.1 after") && strstr(m.log, "ping: 3 of 3 answered"));
  assert(wl.mb.stats.tx == 4 && wl.mb.stats.tx_done == 4 && wl.mb.stats.rx == 4 && m.nrx == 511 && os_frames == 0);
  /* someone pings us and asks for our address: answered here while `answer` is set ... */
  { uint8_t q[98]; memset(q, 0, sizeof q); memcpy(q, BOOT_MAC, 6); memcpy(q + 6, AP_MAC, 6); q[12] = 8; q[14] = 0x45; q[17] = 84; q[22] = 64; q[23] = 1;
    b2l_wl_put_be32(q + 26, AP_IP); b2l_wl_put_be32(q + 30, OUR_IP); uint16_t c = csum(q + 14, 20); q[24] = (uint8_t)(c >> 8); q[25] = (uint8_t)c;
    q[34] = 8; q[38] = 0x12; q[41] = 7; memset(q + 42, 0x61, 56); c = csum(q + 34, 64); q[36] = (uint8_t)(c >> 8); q[37] = (uint8_t)c;
    rx_frame(q, sizeof q); b2l_mb_poll(&wl.mb); delay_us(NULL, 1000); NO_FAULT();
    assert(m.echo_from_host == 1 && m.last_tx_len == 98 && !memcmp(m.last_tx, AP_MAC, 6) && m.last_tx[34] == 0 && csum(m.last_tx + 34, 64) == 0 && csum(m.last_tx + 14, 20) == 0);
    assert(b2l_wl_be32(m.last_tx + 26) == OUR_IP && b2l_wl_be32(m.last_tx + 30) == AP_IP && !memcmp(m.last_tx + 42, q + 42, 56) && os_frames == 0 && wl.echo_answered == 1);
    /* ... and passed to the system, unanswered, once its stack owns the address. */
    wl.answer = false; rx_frame(q, sizeof q); b2l_mb_poll(&wl.mb); delay_us(NULL, 1000); NO_FAULT();
    assert(m.echo_from_host == 1 && os_frames == 1 && os_last_len == 98 && !memcmp(os_last, q, 98)); }
  /* a frame from the system goes out as it is. */
  { uint8_t f[60]; for (unsigned i = 0; i < 60; i++) f[i] = (uint8_t)(i + 3); assert(b2l_wl_tx(&wl, f, 60) == 0); delay_us(NULL, 1000); b2l_mb_poll(&wl.mb);
    NO_FAULT(); assert(m.last_tx_len == 60 && !memcmp(m.last_tx, f, 60)); }
  m.log_len = 0; b2l_wl_status(&wl); NO_FAULT(); assert(strstr(m.log, "joined to TestNet (keys installed)") && strstr(m.log, "signal -47 dBm") && strstr(m.log, "ring tx-complete"));
  /* the access point drops us: the system is told. */
  later(5, WL_E_DEAUTH_IND, 0, 2, 0, -1); later(6, WL_E_LINK, 0, 2, 0, -1); for (int i = 0; i < 20; i++) { delay_us(NULL, 1000); b2l_mb_poll(&wl.mb); }
  NO_FAULT(); assert(!wl.link && os_link_state == 0 && b2l_wl_tx(&wl, m.last_tx, 60) == B2L_MB_E_DEAD);

  /* the wrong passphrase: the handshake fails, said so, never the passphrase. */
  m.log_len = 0; why = b2l_wl_join(&wl, (const uint8_t *)"TestNet", 7, "wrong horse battery"); NO_FAULT();
  assert(why && !strcmp(why, "not joined") && !wl.link && strstr(m.log, "join failed: event PSK_SUP status 2 reason 15 (the handshake: most often a wrong passphrase)"));
  assert(!strstr(m.log, "wrong horse") && os_link_state == 0);
  /* a network that is not there. */
  m.log_len = 0; why = b2l_wl_join(&wl, (const uint8_t *)"Nowhere", 7, PASS); NO_FAULT();
  assert(why && strstr(m.log, "network not in the last scan") && strstr(m.log, "join failed: event SET_SSID status 3"));
  /* an open network, and a WPA3-only one (the password itself goes to the firmware). */
  m.log_len = 0; OK(b2l_wl_join(&wl, (const uint8_t *)"Cafe", 4, NULL)); NO_FAULT(); assert(wl.link && !wl.secured && os_link_state == 1 && strstr(m.log, "join: open network"));
  m.log_len = 0; OK(b2l_wl_join(&wl, (const uint8_t *)"Only3", 5, PASS)); NO_FAULT(); assert(wl.link && wl.keyed && strstr(m.log, "join: WPA3-SAE") && !strstr(m.log, PASS));
  /* bad arguments are refused before anything is sent. */
  assert(b2l_wl_join(&wl, (const uint8_t *)"TestNet", 7, "short") && b2l_wl_join(&wl, (const uint8_t *)"", 0, PASS)); assert(wl.link);
  b2l_wl_leave(&wl); NO_FAULT(); assert(!wl.link && !m.flow && os_link_state == 0);
 }

 /* A firmware that stops answering: the command times out after 2 s and the rings are shown. */
 r = boot(4, 0, 1); OK(b2l_mb_start(&wl.mb, &io, &dma, &r)); OK(b2l_wl_up(&wl, NULL, NULL, 0, "PL")); NO_FAULT();
 assert(!memcmp(wl.mac, CHIP_MAC, 6) && strstr(m.log, "regulatory blob: none in this boot image"));
 m.dead = 1; m.log_len = 0; { uint64_t t0 = m.now_us; why = b2l_wl_scan(&wl); assert(why && !strcmp(why, "the firmware refused the scan") && m.now_us - t0 < 2100000); }
 assert(strstr(m.log, "scan not started: -1003 (no answer within 2 s)")); NO_FAULT();
 /* ... and one that never answered at all. */
 r = boot(4, 0, 1); m.dead = 1; OK(b2l_mb_start(&wl.mb, &io, &dma, &r)); why = b2l_wl_up(&wl, NULL, NULL, 0, "PL"); NO_FAULT();
 assert(why && !strcmp(why, "the firmware did not answer the first command") && strstr(m.log, "ring ctrl-submit: ours w 17 r 0; in the chip w 17 r 0"));
 /* The link goes down: seen in the link state, nothing is touched any more. */
 r = boot(4, 0, 1); OK(b2l_mb_start(&wl.mb, &io, &dma, &r)); OK(b2l_wl_up(&wl, NULL, NULL, 0, "PL")); m.link_down = 1; m.log_len = 0;
 why = b2l_wl_scan(&wl); NO_FAULT(); assert(why && wl.mb.dead && strstr(m.log, "msgbuf: LINK DOWN")); b2l_mb_poll(&wl.mb); b2l_wl_status(&wl); NO_FAULT();
 /* The firmware halts (its mailbox word says so): everything stops. */
 r = boot(4, 0, 1); OK(b2l_mb_start(&wl.mb, &io, &dma, &r)); OK(b2l_wl_up(&wl, NULL, NULL, 0, "PL")); t32w(D2H_MB, 0x10000000);
 for (int i = 0; i < 600; i++) { delay_us(NULL, 1000); b2l_mb_poll(&wl.mb); } NO_FAULT(); assert(wl.mb.dead && !strcmp(wl.mb.dead, "the firmware halted"));
 /* Refused starts: no firmware, an IPC version we do not speak, ring info outside RAM. */
 r = boot(4, 0, 1); r.link_left_up = false; assert(b2l_mb_start(&wl.mb, &io, &dma, &r)); assert(b2l_wl_scan(&wl));
 r = boot(4, 0, 1); r.shared_flags = (r.shared_flags & ~0xffu) | 5; assert(b2l_mb_start(&wl.mb, &io, &dma, &r));
 r = boot(4, 0, 1); t32w(RING_INFO + 4, 0x20); why = b2l_mb_start(&wl.mb, &io, &dma, &r); assert(why && strstr(why, "outside the chip's RAM") && m.db0 == 0); NO_FAULT();
 puts("wl: ok");
 return 0;
}
'''

def test_wl():
    pmk = hashlib.pbkdf2_hmac('sha1', b'correct horse battery', b'TestNet', 4096, 32).hex()
    ieee = hashlib.pbkdf2_hmac('sha1', b'password', b'IEEE', 4096, 32).hex()
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'wl_test.c'; exe = Path(tmp) / 'wl_test'
        src.write_text(TEST)
        subprocess.run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined',
                        '-I', str(ROOT / 'common/wifi'), '-I', str(ROOT / 'common/boot'), str(src), '-o', str(exe)], check=True)
        out = subprocess.run([str(exe), pmk, ieee], capture_output=True, text=True)
        assert out.returncode == 0 and out.stdout.strip() == 'wl: ok', out.stdout + out.stderr[-6000:]

def test_headers_are_cxx_clean():
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'wl_cxx.cpp'
        src.write_text('#include "b2l_wl.h"\nint main() { static struct b2l_wl w; b2l_wl_init(&w); (void)&b2l_wl_join; (void)&b2l_wl_ping; return 0; }\n')
        subprocess.run(['c++', '-std=gnu++20', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-pedantic-errors', '-fsyntax-only',
                        '-I', str(ROOT / 'common/wifi'), '-I', str(ROOT / 'common/boot'), str(src)], check=True)

def test_wired_into_the_kernel():
    assert '+bsd/dev/b2l_wifi_netif.c\t\toptional b2l' in (ROOT / 'patches/0074-b2l-wifi-netif.patch').read_text()
    assert '0074-b2l-wifi-netif.patch' in (ROOT / 'scripts/prepare-xnu.sh').read_text()
    glue = (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LWifi.cpp').read_text()
    assert '#include "b2l_wl.h"' in glue and 'b2l_mb_start(&wl->mb, &wl_io, &dma, r)' in glue and 'b2l_mb_poll(&wl->mb)' in glue
    # The passphrase: wiped from the command line, never handed to a log call.
    join = glue[glue.index('wifi_join(char *args)'):glue.index('/* `wifi ip')]
    assert 'b2l_wl_wipe(secret' in join and 'b2l_wl_wipe(pass, sizeof(pass))' in join
    for call in join.split('wifi_log(')[1:]:
        arguments = call[:call.index(';')]
        assert 'secret' not in arguments and ' pass)' not in arguments and ', pass,' not in arguments, arguments
    # The DMA region is not taken before the first stage 6 (ADB needs low memory first).
    start = glue[glue.index('wifi_thread(void *unused'):glue.index('b2l_wifi_start(void)')]
    assert 'wifi_alloc_dma' not in start and 'wifi_alloc_dma(run)' in glue
    netif = (ROOT / 'xnu-overlay/bsd/dev/b2l_wifi_netif.c').read_text()
    assert 'ifnet_allocate_extended' in netif and 'ether_demux' in netif and 'b2l_wifi_xmit' in netif

if __name__ == '__main__':
    test_wl(); test_headers_are_cxx_clean(); test_wired_into_the_kernel(); print('ok')
