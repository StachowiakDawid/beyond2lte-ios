#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""What the station tells the system it is (B2LWifi.cpp's sta_note, taken from
the source as it stands), over struct b2l_wl. Settings starts a scan when it
opens and asks for the current network while the scan runs, so a joined
station must stay joined, with its channel and signal, until the link goes."""
from pathlib import Path
import subprocess, sys, tempfile
ROOT = Path(__file__).resolve().parents[1]
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "b2l_wl.h"
#include "hakios.sta.h"
#define IOSimpleLockLock(l) ((void)(l))
#define IOSimpleLockUnlock(l) ((void)(l))
static int sta_seen_lock;
static struct b2l_wl one, *wl = &one;
static bool sta_powered = true;
static struct hakios_sta_state sta_seen;
/* the firmware's answers to sta_measure() */
static int answers[3], asked;
static bool fake_ask(struct b2l_wl *w, uint32_t cmd, int least, int most, int *value)
{
	int got = answers[cmd == WLC_GET_RSSI ? 0 : cmd == WLC_GET_PHY_NOISE ? 1 : 2];
	(void)w; asked++;
	if (got < least || got > most) return false;
	*value = got;
	return true;
}
#define b2l_wl_ask fake_ask
#define b2l_diag_record(...) ((void)0)
@CODE@
static const uint8_t AP[6] = { 2, 0xaa, 0xbb, 0xcc, 0xdd, 1 }, OTHER[6] = { 2, 1, 1, 1, 1, 1 };
static void heard(const uint8_t *bssid, const char *name, unsigned channel, int rssi)
{
	struct b2l_wl_bss *b = &wl->bss[wl->nbss++];
	memset(b, 0, sizeof(*b));
	memcpy(b->bssid, bssid, 6);
	b->ssid_len = (uint8_t)strlen(name);
	memcpy(b->ssid, name, b->ssid_len);
	b->channel = channel;
	b->rssi = rssi;
	b->ie_len = 3;
}
static void is_joined(int rssi)
{
	assert(sta_seen.phase == HAKIOS_STA_JOINED);
	assert(memcmp(sta_seen.bss.bssid, AP, 6) == 0 && sta_seen.bss.ssid_length == 4 && memcmp(sta_seen.bss.ssid, "Home", 4) == 0);
	assert(sta_seen.bss.frequency == b2l_wl_frequency(36) && sta_seen.bss.rssi == rssi && sta_seen.bss.elements_length == 3);
}
int main(void)
{
	sta_note(-1, 0); assert(sta_seen.phase == HAKIOS_STA_OFF);
	wl->up = true;
	sta_note(-1, -1); assert(sta_seen.phase == HAKIOS_STA_IDLE);
	/* not joined: a scan is a scan, and names no network */
	sta_note(HAKIOS_STA_SCANNING, -1); assert(sta_seen.phase == HAKIOS_STA_SCANNING && sta_seen.bss.ssid_length == 0);
	wl->scanning = true; sta_note(-1, -1); assert(sta_seen.phase == HAKIOS_STA_SCANNING);
	wl->scanning = false; heard(AP, "Home", 36, -50); heard(OTHER, "Cafe", 1, -70);
	/* joining: not joined before the keys are in */
	memcpy(wl->ssid, "Home", 4); wl->ssid_len = 4; memcpy(wl->bssid, AP, 6); wl->secured = true; wl->joining = true;
	sta_note(HAKIOS_STA_JOINING, 0); assert(sta_seen.phase == HAKIOS_STA_JOINING);
	wl->link = true; sta_note(-1, -1); assert(sta_seen.phase == HAKIOS_STA_JOINING);
	wl->joining = false; sta_note(-1, -1); assert(sta_seen.phase == HAKIOS_STA_IDLE);
	wl->keyed = true; sta_note(-1, 0); is_joined(-50);
	/* joined, and a scan: before it starts, while the table is empty, half full, and over */
	sta_note(HAKIOS_STA_SCANNING, -1); is_joined(-50);
	wl->scanning = true; wl->nbss = 0; sta_note(-1, -1); is_joined(-50);
	heard(OTHER, "Cafe", 1, -70); sta_note(-1, -1); is_joined(-50);
	heard(AP, "Home", 36, -61); wl->scanning = false; sta_note(-1, -1); is_joined(-61);
	/* a scan that misses our access point */
	wl->nbss = 0; sta_note(-1, -1); is_joined(-61);
	/* what the firmware measures goes before what the scan heard, also during and after the next scan */
	assert(sta_seen.noise == 0 && sta_seen.rate == 0);
	answers[0] = -48; answers[1] = -90; answers[2] = 1733; sta_measure();
	is_joined(-48); assert(sta_seen.noise == -90 && sta_seen.rate == 866);
	wl->scanning = true; sta_note(-1, -1); heard(AP, "Home", 36, -61); wl->scanning = false; sta_note(-1, -1);
	is_joined(-48); assert(sta_seen.noise == -90);
	/* noise not given: not known, and not asked for after the third time; the others still are */
	answers[1] = 0; asked = 0; for (int i = 0; i < 5; i++) sta_measure();
	assert(asked == 5 + 3 + 5 && sta_seen.noise == 0 && sta_seen.rate == 866); is_joined(-48);
	/* no signal strength either: the scan's */
	answers[0] = 0; sta_measure(); is_joined(-61);
	wl->nbss = 0; answers[0] = -48; sta_measure(); is_joined(-48);
	/* another access point: nothing of the old one's */
	memcpy(wl->bssid, OTHER, 6); sta_note(-1, -1);
	assert(sta_seen.phase == HAKIOS_STA_JOINED && sta_seen.bss.frequency == 0 && memcmp(sta_seen.bss.bssid, OTHER, 6) == 0);
	assert(sta_seen.bss.rssi == 0 && sta_seen.rate == 0);
	memcpy(wl->bssid, AP, 6);
	/* lost during a scan: scanning, no network */
	wl->scanning = true; wl->link = wl->keyed = false; sta_note(-1, 54);
	assert(sta_seen.phase == HAKIOS_STA_SCANNING && sta_seen.bss.ssid_length == 0 && sta_seen.last_error == 54);
	wl->scanning = false; sta_note(-1, -1); assert(sta_seen.phase == HAKIOS_STA_IDLE && sta_seen.last_error == 54);
	/* off beats all */
	wl->link = wl->keyed = true; sta_powered = false; sta_note(HAKIOS_STA_SCANNING, 0);
	assert(sta_seen.phase == HAKIOS_STA_OFF && sta_seen.bss.ssid_length == 0);
	puts("ok");
	return 0;
}
'''

def run(glue):
    code = glue[glue.index('static void\nsta_bss_from('):glue.index('static void\nsta_state(')]
    with tempfile.TemporaryDirectory() as d:
        (Path(d) / 't.cpp').write_text(TEST.replace('@CODE@', code))
        subprocess.run(['c++', '-std=gnu++20', '-Wall', '-Wno-unused-function', '-g', '-fsanitize=address,undefined',
                        '-I', str(ROOT / 'common/wifi'), '-I', str(ROOT / 'common/boot'), '-I', str(ROOT / 'xnu-overlay/bsd/sys'), d + '/t.cpp', '-o', d + '/t'], check=True)
        return subprocess.run([d + '/t'], capture_output=True, text=True)

def test_wifi_state(path=ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LWifi.cpp'):
    out = run(Path(path).read_text())
    assert out.returncode == 0, out.stderr[-2000:]

if __name__ == '__main__':
    test_wifi_state(*sys.argv[1:]); print('ok')
