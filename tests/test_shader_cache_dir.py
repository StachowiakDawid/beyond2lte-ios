#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Where the driver keeps compiled shaders: mobile in its own caches, any other
user in a directory of its own there, and in the temporary one when that is not
possible. A link or somebody else's directory is never used."""
from pathlib import Path
import os, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
C = r'''
#include <stdio.h>
#include <stdlib.h>
#include "b2l_cache_dir.h"
int main(int c, char **v) {
	if (c != 4) return 1;
	char dir[256] = "";
	umask(077);
	bool ok = b2l_cache_dir(v[1], v[2], "cache", geteuid(), atoi(v[3]), dir, sizeof(dir));
	printf("%d %s\n", ok, dir);
}'''
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp); (tmp / 't.c').write_text(C)
    subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'userspace/metal/scion', tmp / 't.c', '-o', tmp / 't'], check=True)
    uid = os.geteuid(); other = uid + 1
    def ask(caches, owner):
        ok, path = subprocess.run([tmp / 't', caches, tmp / 'tmp', str(owner)], check=True, capture_output=True, text=True).stdout.split()
        return ok == '1', Path(path)
    (tmp / 'tmp').mkdir()
    a = tmp / 'a'; (a / 'Caches').mkdir(parents=True); (a / 'Caches').chmod(0o700)
    # before mobile was there: the temporary one
    assert ask(a, other) == (True, tmp / f'tmp/cache-{uid}')
    # mobile: its own, and the one for all, open and sticky in spite of the umask
    assert ask(a, uid) == (True, a / 'Caches/cache')
    assert (a / 'cache-users').stat().st_mode & 0o7777 == 0o1777 and (a / 'Caches/cache').stat().st_mode & 0o7777 == 0o700
    assert ask(a, uid) == (True, a / 'Caches/cache')
    # iOS keeps Caches closed (0700): another user must not need it
    (a / 'Caches').chmod(0)
    # another user afterwards, twice
    for _ in range(2):
        assert ask(a, other) == (True, a / f'cache-users/{uid}')
    assert (a / f'cache-users/{uid}').stat().st_mode & 0o7777 == 0o700
    (a / 'Caches').chmod(0o700)
    # a link in its place is not followed
    b = tmp / 'b'; (b / 'cache-users').mkdir(parents=True); (b / f'cache-users/{uid}').symlink_to(a)
    assert ask(b, other) == (True, tmp / f'tmp/cache-{uid}')
    # nothing can be made anywhere
    (tmp / f'tmp/cache-{uid}').rmdir(); (tmp / 'tmp').chmod(0o500)
    assert ask(tmp / 'none', other)[0] is False
    (tmp / 'tmp').chmod(0o700)
print('shader cache directory test passed')
