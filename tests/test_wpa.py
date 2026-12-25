#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""common/wifi/b2l_wpa.c, the station's half of WPA2-PSK, against an access
point written here with hashlib and the "cryptography" package: the key of a
passphrase and a name (IEEE 802.11-2020 J.4.2's own example), the four-way
handshake with a CCMP and with a TKIP group key, a group rekey, a wrong
passphrase, a message played again and a message 3 that does not unwrap."""
from pathlib import Path
import hashlib, hmac, os, struct, subprocess, tempfile
from cryptography.hazmat.primitives.keywrap import aes_key_wrap

ROOT = Path(__file__).resolve().parents[1]

# A station driven over stdin: one command a line, hex for bytes.
HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "b2l_wpa.h"

static unsigned hex(const char *s, unsigned char *out, unsigned most)
{
	unsigned n = 0;
	while (s[0] && s[1] && s[0] != '\n' && n < most) {
		sscanf(s, "%2hhx", &out[n++]);
		s += 2;
	}
	return n;
}
static void put(const char *what, const unsigned char *p, unsigned n)
{
	printf("%s ", what);
	for (unsigned i = 0; i < n; i++) printf("%02x", p[i]);
	printf("\n");
}
int main(void)
{
	static struct lx_wpa w;
	static unsigned char rsn[64], buf[2048], reply[LX_WPA_REPLY_MOST];
	char line[4200], arg[4096];
	unsigned rsn_length = 0;

	while (fgets(line, sizeof line, stdin)) {
		char cmd[16] = "";
		arg[0] = 0;
		sscanf(line, "%15s %4095s", cmd, arg);
		if (!strcmp(cmd, "pmk")) {               /* pmk PASSPHRASE-HEX SSID-HEX */
			char a2[4096] = "";
			unsigned char pass[64], ssid[32];
			sscanf(line, "%*s %*s %4095s", a2);
			unsigned pl = hex(arg, pass, 64), sl = hex(a2, ssid, 32);
			lx_wpa_pmk(pass, pl, ssid, sl, w.pmk);
			put("pmk", w.pmk, 32);
		} else if (!strcmp(cmd, "setpmk")) {
			hex(arg, w.pmk, 32);
		} else if (!strcmp(cmd, "own")) {
			hex(arg, w.own, 6);
		} else if (!strcmp(cmd, "peer")) {
			hex(arg, w.peer, 6);
		} else if (!strcmp(cmd, "nonce")) {
			hex(arg, w.own_nonce, 32);
		} else if (!strcmp(cmd, "rsn")) {
			rsn_length = hex(arg, rsn, sizeof rsn);
			w.rsn = rsn;
			w.rsn_length = rsn_length;
			w.pairwise_length = 16;
			w.descriptor_version = 2;
		} else if (!strcmp(cmd, "beacon")) {     /* the access point's RSN element as its beacon had it */
			static unsigned char beacon[257];
			w.peer_rsn_length = hex(arg, beacon, sizeof beacon);
			w.peer_rsn = beacon;
		} else if (!strcmp(cmd, "msg")) {
			unsigned n = hex(arg, buf, sizeof buf), rl = 0;
			const char *why = "";
			int r = lx_wpa_message(&w, buf, n, reply, &rl, &why);
			printf("result %d %s\n", r, why[0] ? why : "-");
			fflush(stdout);
			put("reply", reply, rl);
			if (r == LX_WPA_KEYS || r == LX_WPA_GROUP) {
				put("pairwise", w.pairwise, w.pairwise_length);
				put("group", w.group, w.group_length);
				printf("index %u\n", w.group_index);
				put("rsc", w.group_counter, 8);
			}
		}
		fflush(stdout);
	}
	return 0;
}
'''


def prf(key, label, data, nbytes):
    out = b''
    i = 0
    while len(out) < nbytes:
        out += hmac.new(key, label + b'\0' + data + bytes([i]), hashlib.sha1).digest()
        i += 1
    return out[:nbytes]


class AccessPoint:
    def __init__(self, pmk, ap, sta, group_key, group_index=1):
        self.pmk, self.ap, self.sta = pmk, ap, sta
        self.anonce = os.urandom(32)
        self.replay = 0
        self.gtk, self.gtk_index = group_key, group_index

    def frame(self, info, nonce=b'\0' * 32, rsc=b'\0' * 8, data=b'', kck=None):
        self.replay += 1
        body = struct.pack('>BHH', 2, info, 16) + struct.pack('>Q', self.replay) + nonce + b'\0' * 16 + rsc + b'\0' * 8 \
            + b'\0' * 16 + struct.pack('>H', len(data)) + data
        m = bytearray(struct.pack('>BBH', 2, 3, len(body)) + body)
        if kck is not None:
            m[81:97] = hmac.new(kck, bytes(m), hashlib.sha1).digest()[:16]
        return bytes(m)

    def keys(self, snonce):
        a, b = sorted([self.ap, self.sta])
        n1, n2 = sorted([self.anonce, snonce])
        ptk = prf(self.pmk, b'Pairwise key expansion', a + b + n1 + n2, 48)
        return ptk[:16], ptk[16:32], ptk[32:48]

    def key_data(self, kek, rsn):
        gtk_kde = bytes([0xdd, 6 + len(self.gtk), 0x00, 0x0f, 0xac, 1, self.gtk_index, 0]) + self.gtk
        plain = rsn + gtk_kde
        if len(plain) % 8 or len(plain) < 16:
            plain += b'\xdd'
            plain += b'\0' * ((-len(plain)) % 8)
        return aes_key_wrap(kek, plain)


def run(session, lines):
    p = subprocess.run([str(session)], input='\n'.join(lines) + '\n', capture_output=True, text=True, timeout=60)
    assert p.returncode == 0, p.stderr
    return p.stdout.splitlines()


def parse(out):
    """The last message's answer: result code, reason, and the named fields."""
    got = {}
    for line in out:
        k, _, v = line.partition(' ')
        got.setdefault(k, []).append(v)
    return got


def main():
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        (td / 'harness.c').write_text(HARNESS)
        session = td / 'wpa'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT / 'common/wifi'), str(td / 'harness.c'),
                        str(ROOT / 'common/wifi/b2l_wpa.c'), '-o', str(session)], check=True)

        # IEEE 802.11-2020 J.4.2: passphrase "password", SSID "IEEE".
        out = run(session, ['pmk %s %s' % (b'password'.hex(), b'IEEE'.hex())])
        assert out == ['pmk f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e'], out
        ssid, passphrase = b'B2L test network', b'correct horse battery'
        pmk = hashlib.pbkdf2_hmac('sha1', passphrase, ssid, 4096, 32)
        out = run(session, ['pmk %s %s' % (passphrase.hex(), ssid.hex())])
        assert out == ['pmk ' + pmk.hex()], out

        ap_mac, sta_mac = bytes.fromhex('02aabbccdd01'), bytes.fromhex('00904c112233')
        rsn = bytes.fromhex('30140100000fac040100000fac040100000fac020000')
        snonce = os.urandom(32)
        setup = ['setpmk ' + pmk.hex(), 'own ' + sta_mac.hex(), 'peer ' + ap_mac.hex(), 'nonce ' + snonce.hex(), 'rsn ' + rsn.hex()]

        def handshake(gtk, wrong_pmk=False, replay_msg3=False, corrupt=False, rekey=None, beacon=None, said=None):
            ap = AccessPoint(pmk if not wrong_pmk else hashlib.sha256(b'other').digest(), ap_mac, sta_mac, gtk)
            m1 = ap.frame(0x008a, nonce=ap.anonce)
            lines = setup + (['beacon ' + beacon.hex()] if beacon is not None else []) + ['msg ' + m1.hex()]
            first = parse(run(session, lines))
            assert first['result'] == ['1 -'], first
            m2 = bytes.fromhex(first['reply'][0])
            # Message 2: our nonce, our RSN element, signed with the KCK of the AP's own derivation.
            assert m2[1] == 3 and m2[17:49] == snonce, m2.hex()
            kck, kek, tk = ap.keys(snonce)
            info = struct.unpack('>H', m2[5:7])[0]
            assert info == 0x010a, hex(info)
            assert struct.unpack('>H', m2[97:99])[0] == len(rsn) and m2[99:99 + len(rsn)] == rsn
            check = bytearray(m2)
            check[81:97] = b'\0' * 16
            mic_ok = hmac.new(kck, bytes(check), hashlib.sha1).digest()[:16] == m2[81:97]
            assert mic_ok != wrong_pmk, 'message 2 MIC'
            rsc = bytes([5, 4, 3, 2, 1, 0, 0, 0])
            data = ap.key_data(kek, rsn if said is None else said)
            if corrupt:
                data = bytes([data[0] ^ 1]) + data[1:]
            m3 = ap.frame(0x13ca, nonce=ap.anonce, rsc=rsc, data=data, kck=kck)
            lines.append('msg ' + m3.hex())
            if replay_msg3:
                lines.append('msg ' + m3.hex())
            if rekey is not None:
                ap.gtk, ap.gtk_index = rekey, 2
                g = ap.frame(0x1382, rsc=bytes([9, 0, 0, 0, 0, 0, 0, 0]), data=ap.key_data(kek, b''), kck=kck)
                lines.append('msg ' + g.hex())
            return run(session, lines), (kck, kek, tk)

        # A CCMP group key.
        gtk = os.urandom(16)
        out, (kck, kek, tk) = handshake(gtk)
        got = parse(out)
        assert got['result'] == ['1 -', '2 -'], got['result']
        m4 = bytes.fromhex(got['reply'][1])
        assert struct.unpack('>H', m4[5:7])[0] == 0x030a and struct.unpack('>H', m4[97:99])[0] == 0
        check = bytearray(m4)
        check[81:97] = b'\0' * 16
        assert hmac.new(kck, bytes(check), hashlib.sha1).digest()[:16] == m4[81:97], 'message 4 MIC'
        assert got['pairwise'] == [tk.hex()] and got['group'] == [gtk.hex()] and got['index'] == ['1']
        assert got['rsc'] == ['0504030201000000']

        # A TKIP group key (32 bytes) and then a group rekey.
        gtk = os.urandom(32)
        new = os.urandom(32)
        got = parse(handshake(gtk, rekey=new)[0])
        assert got['result'] == ['1 -', '2 -', '3 -'], got['result']
        assert got['group'] == [gtk.hex(), new.hex()] and got['index'] == ['1', '2']

        # A wrong passphrase: message 3's signature fails.
        got = parse(handshake(os.urandom(16), wrong_pmk=True)[0])
        assert got['result'][1].startswith('-1 its signature is not right'), got['result']
        # Message 3 again: refused by its counter.
        got = parse(handshake(os.urandom(16), replay_msg3=True)[0])
        assert got['result'][1] == '2 -' and got['result'][2].startswith('-1 its counter'), got['result']
        # Key data that does not unwrap.
        got = parse(handshake(os.urandom(16), corrupt=True)[0])
        assert got['result'][1].startswith('-1 its AES-wrapped key data does not unwrap'), got['result']

        # Message 3 repeats the beacon's RSN element, or no key is taken from it: a cipher less, an element more, none.
        got = parse(handshake(os.urandom(16), beacon=rsn, rekey=os.urandom(16))[0])
        assert got['result'] == ['1 -', '2 -', '3 -'], got['result']      # a group rekey carries none and needs none
        both = bytes.fromhex('30180100000fac020200000fac04000fac020100000fac020000')
        for beacon, said in ((rsn, both), (both, rsn), (rsn, b''), (rsn, rsn[:-1] + b'\x01'), (rsn[:20] + b'\xc0\0', rsn)):
            got = parse(handshake(os.urandom(16), beacon=beacon, said=said)[0])
            assert got['result'][1].startswith("-1 its RSN element is not the beacon's"), got['result']
            assert got['reply'][1] == '' and 'group' not in got
    print('test_wpa: ok')


if __name__ == '__main__':
    main()
