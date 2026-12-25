#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The kernel's SHA-1 without a corecrypto kext: the real provider and XNU's own digest code and
dispatch, compiled for the host with g_crypto_funcs NULL, against hashlib."""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent

HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libkern/crypto/sha1.h>
void *g_crypto_funcs_check(void);
/* the kernel's is a CPU timing mode, nothing to do with the digest */
void cc_disable_dit(void *unused) { (void)unused; }
int main(void) {
	static unsigned char data[5000];
	assert(g_crypto_funcs_check() == NULL);
	for (unsigned i = 0; i < sizeof(data); i++) data[i] = (unsigned char)(i * 29 + 3);
	const unsigned sizes[] = {0,1,3,16,24,55,56,57,63,64,65,119,120,127,128,129,256,1025,5000};
	const unsigned chunks[] = {1,7,16,55,63,64,65,127,5000};
	for (unsigned s = 0; s < sizeof(sizes)/sizeof(sizes[0]); s++)
		for (unsigned k = 0; k < sizeof(chunks)/sizeof(chunks[0]); k++) {
			struct { unsigned char before[8]; SHA1_CTX c; unsigned char after[8]; } b;
			unsigned char out[20];
			memset(&b, 0xa5, sizeof(b));
			SHA1Init(&b.c);
			for (unsigned i = 0, t; i < sizes[s]; i += t) {
				t = sizes[s] - i < chunks[k] ? sizes[s] - i : chunks[k];
				SHA1Update(&b.c, data + i, t);
			}
			SHA1Final(out, &b.c);
			for (int i = 0; i < 8; i++) assert(b.before[i] == 0xa5 && b.after[i] == 0xa5);
			printf("%u ", sizes[s]);
			for (int i = 0; i < 20; i++) printf("%02x", out[i]);
			printf("\n");
		}
	return 0;
}
'''


def main():
    xnu = Path(sys.argv[1]).resolve()
    provider = ROOT / 'xnu-overlay/osfmk/corecrypto/b2l_ccsha1_ltc.c'
    dispatch = (xnu / 'libkern/crypto/corecrypto_sha1.c').read_text()
    # The hardware hook at the end needs kernel atomics and is not what is tested.
    dispatch = dispatch[:dispatch.index(' * This function is called by the SHA1 hardware kext')]
    dispatch = dispatch[:dispatch.rindex('/*')]
    dispatch = '\n'.join(l for l in dispatch.splitlines()
                         if 'crypto_internal.h' not in l and 'kern/debug.h' not in l)
    prefix = '''#include <string.h>
#include <corecrypto/ccdigest.h>
struct funcs { const struct ccdigest_info *ccsha1_di; };
static struct funcs *g_crypto_funcs;
void *g_crypto_funcs_check(void) { return g_crypto_funcs; }
'''
    with tempfile.TemporaryDirectory(prefix='b2l-sha1-') as temp:
        t = Path(temp)
        (t / 'dispatch.c').write_text(prefix + dispatch)
        (t / 'main.c').write_text(HARNESS)
        (t / 'inc/libkern').mkdir(parents=True)
        (t / 'inc/libkern/crypto').symlink_to(xnu / 'libkern/libkern/crypto')
        (t / 'inc/corecrypto').symlink_to(xnu / 'EXTERNAL_HEADERS/corecrypto')
        cc = xnu / 'osfmk/corecrypto'
        subprocess.run(['xcrun', 'clang', '-std=gnu11', '-O1', '-fsanitize=address,undefined', '-w',
                        '-DARM64_BOARD_CONFIG_B2L=1', '-I', t / 'inc', '-I', cc,
                        t / 'main.c', t / 'dispatch.c', provider, cc / 'ccdigest_init.c',
                        cc / 'ccdigest_update.c', cc / 'ccdigest_final_64be.c', cc / 'cc_clear.c',
                        '-o', t / 'sha1'], check=True)
        lines = subprocess.run([t / 'sha1'], check=True, capture_output=True, text=True).stdout.splitlines()
    data = bytes((i * 29 + 3) & 255 for i in range(5000))
    assert len(lines) == 19 * 9
    for line in lines:
        size, got = line.split()
        assert got == hashlib.sha1(data[:int(size)]).hexdigest(), line
    prepare = (ROOT / 'scripts/prepare-xnu.sh').read_text()
    assert '0076-b2l-sha1.patch' in prepare and '0077-b2l-no-kext-summaries.patch' in prepare
    # No loop over the kext summaries may read a missing list.
    kext = (xnu / 'libkern/c++/OSKext.cpp').read_text()
    assert kext.count('gLoadedKextSummaries && i < gLoadedKextSummaries->numSummaries') == 3
    print(f'SHA-1 without corecrypto: {len(lines)} digests match hashlib')


if __name__ == '__main__':
    main()
