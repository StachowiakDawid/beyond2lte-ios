#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The Metal driver's pieces that run off the phone (docs/gpu-metal.md).

- b2l_metal_say.c on the host: kern.hakios.say lines are taken (and capped),
  other kern.hakios.* names do not exist, every other name is the system's.
- scripts/prepare-ios-root.py --metal on a scratch root: the bundle and the
  set land where Metal and the driver look, --dry-run writes nothing,
  --verify accepts only the same bytes, and a wrong image is refused.
- The names that must agree between the kernel, the build and the plug-in.
- air_metal_test on the system's default.metallib through softpipe, when
  scripts/build-metal.py --target host has been run.
"""
from pathlib import Path
import importlib.util, os, plistlib, re, stat, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
METAL = ROOT / 'userspace/metal'
KERNEL = ROOT / 'xnu-overlay/iokit/Kernel/arm'

spec = importlib.util.spec_from_file_location('prepare', ROOT / 'scripts/prepare-ios-root.py')
prepare = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prepare)


def expect_refusal(action):
    try:
        action()
    except ValueError:
        return
    raise AssertionError('accepted')


SAY_TEST = r'''
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
int main(void) {
 char type[64]; size_t n = sizeof type;
 assert(sysctlbyname("kern.ostype", type, &n, NULL, 0) == 0 && strcmp(type, "Darwin") == 0);
 n = sizeof type; errno = 0;
 assert(sysctlbyname("kern.hakios.mali_failures", type, &n, NULL, 0) == -1 && errno == ENOENT);
 char line[600]; memset(line, 'x', sizeof line); line[599] = 0;
 assert(sysctlbyname("kern.hakios.say", NULL, NULL, line, strlen(line)) == 0);   /* cut to one log line */
 for (int i = 1; i < 405; i++) {
  int k = snprintf(line, sizeof line, "line %d\n", i);
  assert(sysctlbyname("kern.hakios.say", NULL, NULL, line, (size_t)k) == 0);
 }
 puts("PASS");
 return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    (tmp / 'say_test.c').write_text(SAY_TEST)
    exe = tmp / 'say_test'
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wmissing-prototypes', '-I', str(KERNEL),
                    str(tmp / 'say_test.c'), str(METAL / 'b2l_metal_say.c'), '-framework', 'CoreFoundation',
                    '-framework', 'IOKit', '-o', str(exe)], check=True)
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60,
                         env=dict(os.environ, B2L_METAL_SAY='stderr'))
    assert run.returncode == 0 and run.stdout.strip() == 'PASS', run.stdout + run.stderr
    lines = run.stderr.splitlines()
    assert len(lines) == 401, len(lines)
    assert lines[0] == 'x' * 255 and lines[1] == 'line 1' and lines[399] == 'line 399'
    assert lines[400].startswith('b2l-metal: pid ') and lines[400].endswith('further lines not logged')
    run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60,
                         env={k: v for k, v in os.environ.items() if k != 'B2L_METAL_SAY'})
    assert run.returncode == 0 and run.stderr == '', run.stderr

    # The install, on a scratch root, with this user's ownership.
    uid, gid = os.getuid(), os.getgid()

    def macho(filetype):
        return bytes.fromhex('cffaedfe') + (0x0100000c).to_bytes(4, 'little') + (0x80000002).to_bytes(4, 'little') + \
            filetype.to_bytes(4, 'little') + bytes(16) + bytes(range(256)) * 4

    built = tmp / 'b2l-metal'
    (built / 'B2LMetal.bundle/_CodeSignature').mkdir(parents=True)
    contents = {'libhakiosair.dylib': macho(6), 'libhakiosmetal.dylib': macho(6) + b'metal',
                'B2LMetal.bundle/B2LMetal': macho(8), 'B2LMetal.bundle/Info.plist': b'<plist/>',
                'B2LMetal.bundle/_CodeSignature/CodeResources': b'<plist>signature</plist>'}
    for name, data in contents.items():
        (built / name).write_bytes(data)
    image = tmp / 'root'
    for d in ('usr', 'System/Library/Extensions'):
        (image / d).mkdir(parents=True)

    def ours(root):
        root.directory = lambda relative, uid_=uid, gid_=gid, mode=0o755: \
            prepare.Root.directory(root, relative, uid, gid, mode)
        return root

    dry = ours(prepare.Root(image, dry_run=True))
    assert prepare.metal_set(dry, built, uid, gid) == sum(map(len, contents.values()))
    assert not (image / 'usr/local').exists() and not (image / prepare.METAL_BUNDLE).exists()
    real = ours(prepare.Root(image))
    prepare.metal_set(real, built, uid, gid)
    placed = {'usr/local/lib/b2l-metal/libhakiosair.dylib': 'libhakiosair.dylib',
              'usr/local/lib/b2l-metal/libhakiosmetal.dylib': 'libhakiosmetal.dylib',
              'System/Library/Extensions/B2LMetal.bundle/B2LMetal': 'B2LMetal.bundle/B2LMetal',
              'System/Library/Extensions/B2LMetal.bundle/Info.plist': 'B2LMetal.bundle/Info.plist',
              'System/Library/Extensions/B2LMetal.bundle/_CodeSignature/CodeResources':
                  'B2LMetal.bundle/_CodeSignature/CodeResources'}
    for target, name in placed.items():
        assert (image / target).read_bytes() == contents[name], target
        want = 0o755 if name.endswith(('.dylib', 'B2LMetal')) else 0o644
        assert stat.S_IMODE((image / target).stat().st_mode) == want, target
    prepare.metal_set(ours(prepare.Root(image, verify=True)), built, uid, gid)
    (built / 'libhakiosmetal.dylib').write_bytes(macho(6) + b'other')
    expect_refusal(lambda: prepare.metal_set(ours(prepare.Root(image, verify=True)), built, uid, gid))
    (built / 'libhakiosmetal.dylib').write_bytes(macho(8))        # a bundle where a dylib goes
    expect_refusal(lambda: prepare.metal_set(ours(prepare.Root(image, dry_run=True)), built, uid, gid))
    (built / 'libhakiosmetal.dylib').write_bytes(b'#!/bin/sh\n' + bytes(64))
    expect_refusal(lambda: prepare.metal_set(ours(prepare.Root(image, dry_run=True)), built, uid, gid))

# Names that must agree.
mali = (KERNEL / 'B2LMali.cpp').read_text()
build = (ROOT / 'scripts/build-metal.py').read_text()
plugin = (METAL / 'plugin/b2l_metal_plugin.m').read_text()
set_dir = re.search(r"^SET_DIR = '([^']+)'", build, re.M)[1]
bundle = re.search(r"^BUNDLE = '([^']+)'", build, re.M)[1]
assert '/' + prepare.METAL_SET == set_dir
assert prepare.METAL_BUNDLE == f'System/Library/Extensions/{bundle}.bundle'
assert f'stub->setProperty("MetalPluginName", "{bundle}");' in mali
principal = re.search(r'<key>NSPrincipalClass</key><string>(\w+)</string>', build)[1]
assert f'stub->setProperty("MetalPluginClassName", "{principal}");' in mali
assert f'@interface {principal} : HakiosMetalDevice' in plugin
# The driver loads Mesa from the set, once its old directory is rewritten.
scion = (METAL / 'scion/hakiosmetal_air.m').read_text()
assert 'dlopen("/redwood/lib/libhakiosair.dylib"' in scion and ".replace('/redwood/lib/', SET_DIR + '/')" in build
# Off unless asked for, in the kernel and in the root.
assert 'PE_parse_boot_argn("b2l_metal", &metal, sizeof(metal));\n\tIOAcceleratorES' in mali
# What was not taken from ios-b1lte stays out.
for name in ('hakios-drm', 'b2l_mali_core.c', 'B2LFramebuffer.cpp', 'B2LMaliService.cpp'):
    assert not list(METAL.rglob(name)), name

# The AIR front end through softpipe, when the host build is there.
test = ROOT / 'out/metal/host/b2l-metal/air_metal_test'
library = Path('/System/Library/CoreServices/default.metallib')
if test.exists() and library.exists():
    run = subprocess.run([str(test), str(library)], capture_output=True, text=True, timeout=300)
    assert run.returncode == 0, run.stdout[-2000:] + run.stderr[-2000:]
    assert 'one texel written at (2,3,0) is there, and 0 other texels changed' in run.stdout + run.stderr
    print('air_metal_test ran on', library)
    # Panfrost on b2l_drm_fake.c's model of B2LMali: the screen must come up on
    # the descriptor b2l_drm hands out (it once was dup'd and every call failed,
    # "panfrost made no screen"). The model runs no jobs, so texels are not checked.
    run = subprocess.run([str(test), str(library)], capture_output=True, text=True, timeout=300,
                         env=dict(os.environ, RWA_SOFTWARE='0', B2L_METAL_FAKE='1'))
    assert 'device is "Mali-G76 (Panfrost)"' in run.stdout, run.stdout[-2000:] + run.stderr[-2000:]
    assert 'dispatched 1x1x1 threadgroups' in run.stdout, run.stdout[-2000:]
    print('air_metal_test made a Panfrost screen on the fake Mali')
    # The shader cache: what one process compiled, the next one finds.
    with tempfile.TemporaryDirectory() as cache:
        env = dict(os.environ, RWA_SOFTWARE='0', B2L_METAL_FAKE='1', B2L_METAL_SAY='stderr',
                   MESA_SHADER_CACHE_DIR=cache)
        for want in (r'0 found .* 1 compiled, 0 without cache', r'1 found .* 0 compiled, 0 without cache'):
            run = subprocess.run([str(test), str(library)], capture_output=True, text=True, timeout=300, env=env)
            assert re.search('SHADERCACHE: .*' + want, run.stderr), run.stderr[-2000:]
    print('shader cache: the second run compiled nothing')
else:
    print('air_metal_test not built: scripts/build-metal.py --target host')
print('metal tests passed')
