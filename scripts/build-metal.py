#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Build the Metal driver for the Mali-G76 (docs/gpu-metal.md).

The driver is ios-b1lte's (userspace/metal/NOTICE.md) on this repository's
libdrm and kernel client. Three pieces, all in one "set" directory that the
phone gets as /usr/local/lib/b2l-metal:

  libhakiosair.dylib    Mesa 25.0.7 with userspace/gles/patches and
                        userspace/metal/mesa/patches: the AIR front end
                        (Metal shaders into NIR), panfrost and its Bifrost
                        compiler, Gallium, and the libdrm of userspace/gles
  libhakiosmetal.dylib  Scion's Metal device (userspace/metal/scion), which
                        loads libhakiosair from the set's directory
  B2LMetal.bundle       the plug-in Metal loads for the kernel's
                        IOAcceleratorES (userspace/metal/plugin)

  --target ios    all three, arm64e, for the phone (default)
  --target host   libhakiosair and air_metal_test for this Mac, on softpipe,
                  for tests/test_metal_air.py

Mesa and libdrm are fetched by scripts/build-gles.py's code (versions and
SHA-256 pinned there) into --out, which git ignores. Nothing downloaded or
built is repository content.
"""
import argparse
import hashlib
import importlib.util
import os
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
METAL = ROOT / 'userspace/metal'
GLES_DIR = ROOT / 'userspace/gles'
KERNEL = ROOT / 'xnu-overlay/iokit/Kernel/arm'
SET_DIR = '/usr/local/lib/b2l-metal'          # where the phone has the set (kernel and root agree)
BUNDLE = 'B2LMetal'                           # /System/Library/Extensions/B2LMetal.bundle


def load_gles():
    spec = importlib.util.spec_from_file_location('build_gles', ROOT / 'scripts/build-gles.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gles = load_gles()
run = gles.run


def metal_stamp():
    digest = hashlib.sha256()
    for patch in sorted((METAL / 'mesa/patches').glob('*.patch')):
        digest.update(patch.name.encode() + b'\0' + patch.read_bytes())
    return digest.hexdigest()


def mesa_tree(out):
    """Mesa with the GLES patches (build-gles.py's unpack), then ours. A change
    of either set of patches unpacks the tree afresh."""
    archive = gles.fetch(out, gles.MESA)
    tree = out / 'src' / gles.MESA[0]
    stamp = tree / '.b2l-metal-stamp'
    want = metal_stamp()
    if not (stamp.exists() and stamp.read_text() == want):
        (tree / '.b2l-stamp').unlink(missing_ok=True)
    tree = gles.unpack(out, gles.MESA, archive, patches=True)
    if not (stamp.exists() and stamp.read_text() == want):
        for patch in sorted((METAL / 'mesa/patches').glob('*.patch')):
            run(['patch', '-p1', '--no-backup-if-mismatch', '-i', patch], cwd=tree)
        stamp.write_text(want)
    return tree


def copy_files(sources, target):
    target.mkdir(parents=True, exist_ok=True)
    for source in sources:
        destination = target / source.name
        data = source.read_bytes()
        if not destination.exists() or destination.read_bytes() != data:
            destination.write_bytes(data)        # keep times of unchanged files: ninja


def overlay(mesa, out, target):
    """The AIR front end, the library's target with its libdrm, and the GLES
    target (src/gallium/meson.build reads it whenever b2l-backend is set)."""
    copy_files([p for p in (METAL / 'air').iterdir() if p.is_file()], mesa / 'src/compiler/air')
    drm = [GLES_DIR / n for n in ('b2l_drm.c', 'b2l_drm.h', 'b2l_drm_iokit.c', 'b2l_drm_fake.c', 'b2l_drm_fake.h')]
    copy_files([METAL / 'mesa/hakiosair/meson.build', METAL / 'b2l_drm_metal.c', METAL / 'b2l_metal_say.c',
                KERNEL / 'b2l_mali_uapi.h',
                KERNEL / 'b2l_mali_bo.h'] + drm, mesa / 'src/gallium/targets/hakiosair')
    generated = out / 'gen' / target
    generated.mkdir(parents=True, exist_ok=True)
    gles.overlay(mesa, generated)


def configure(out, mesa, env, root, target, debug):
    build = out / f'build-{target}'
    environment = dict(os.environ)
    environment['PATH'] = f"{env / 'bin'}:{environment['PATH']}"
    environment['PKG_CONFIG_LIBDIR'] = str(root / 'lib/pkgconfig')
    environment.pop('PKG_CONFIG_PATH', None)
    options = [
        '-Dgallium-drivers=panfrost,softpipe', '-Dvulkan-drivers=', '-Dplatforms=',
        '-Dopengl=false', '-Dgles1=disabled', '-Dgles2=enabled', '-Dshared-glapi=enabled',
        '-Dglx=disabled', '-Degl=disabled', '-Dgbm=disabled', '-Dllvm=disabled', '-Dzstd=disabled',
        # The shader cache (it needs zlib, which iOS has): without it backboardd
        # compiled for 139 s at every start. Its key holds the library's LC_UUID.
        '-Dzlib=enabled', '-Dexpat=disabled', '-Dxmlconfig=disabled', '-Dshader-cache=enabled',
        '-Dlibunwind=disabled', '-Dvalgrind=disabled', '-Dbuild-tests=false', '-Dtools=',
        '-Dvideo-codecs=', '-Dgallium-va=disabled', '-Dgallium-vdpau=disabled', '-Dgallium-xa=disabled',
        '-Dandroid-libbacktrace=disabled', '-Dlmsensors=disabled', '-Dperfetto=false',
        '-Dbuildtype=' + ('debugoptimized' if debug else 'release'),
        '-Db_ndebug=' + ('false' if debug else 'true'),
        '-Db2l-backend=' + ('iokit' if target == 'ios' else 'fake'),
    ]
    command = [env / 'bin/meson', 'setup', build, mesa] + gles.machine_files(out, target) + options
    if (build / 'build.ninja').exists():
        command.insert(2, '--reconfigure')
    run(command, env=environment)
    return build, environment


def ios_clang():
    sdk = gles.sdk_path('iphoneos')
    return ['xcrun', '--sdk', 'iphoneos', 'clang', '-target', 'arm64e-apple-ios26.0', '-isysroot', sdk, '-O2',
            '-Wno-deprecated-declarations', '-Wno-unused'] + gles.PTRAUTH_OFF


def build_driver(out, set_dir, trace=None):
    """Scion's device (libhakiosmetal) and the plug-in bundle over it."""
    source = out / 'scion-src'
    if source.exists():
        shutil.rmtree(source)
    source.mkdir(parents=True)
    # ios-b1lte's build does the same: the driver names its library's directory.
    for f in list((METAL / 'scion').glob('*.m')) + list((METAL / 'scion').glob('*.h')):
        (source / f.name).write_text(f.read_text().replace('/redwood/lib/', SET_DIR + '/'))
    cc = ios_clang() + ([f'-DB2L_TRACE_PROG="{trace}"'] if trace else [])
    # b2l_metal_say.c goes into each image: its kern.hakios.* calls, hidden.
    say = [METAL / 'b2l_metal_say.c', '-I', KERNEL]
    # -Os: the device only passes calls on, and the library has to fit the space
    # its predecessor has on the card (replace-on-card.py writes in place).
    run(cc + ['-Os', '-dynamiclib', '-Wl,-dead_strip', '-Wl,-unexported_symbol,_OBJC_IVAR_$_*', '-install_name',
              f'{SET_DIR}/libhakiosmetal.dylib', '-I', source,
              '-framework', 'Foundation', '-framework', 'IOKit', '-framework', 'Metal', '-framework', 'IOSurface',
              '-lobjc', '-o', set_dir / 'libhakiosmetal.dylib', source / 'hakiosmetal_air.m',
              source / 'hakiosdrawable.m'] + say)
    bundle = set_dir / f'{BUNDLE}.bundle'
    bundle.mkdir(parents=True, exist_ok=True)
    run(cc + ['-bundle', '-o', bundle / BUNDLE, METAL / 'plugin/b2l_metal_plugin.m',
              '-framework', 'Foundation', '-framework', 'IOKit', '-lobjc', set_dir / 'libhakiosmetal.dylib'] + say)
    (bundle / 'Info.plist').write_text(f'''<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleIdentifier</key><string>dev.b2l.metal</string>
	<key>CFBundleName</key><string>{BUNDLE}</string>
	<key>CFBundleExecutable</key><string>{BUNDLE}</string>
	<key>CFBundlePackageType</key><string>BNDL</string>
	<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
	<key>CFBundleVersion</key><string>1</string>
	<key>CFBundleSupportedPlatforms</key><array><string>iPhoneOS</string></array>
	<key>NSPrincipalClass</key><string>B2LMetalUIDevice</string>
</dict>
</plist>
''')
    return [set_dir / 'libhakiosmetal.dylib', bundle / BUNDLE]


def finish(out, images):
    """As build-gles.py does for its library: strip, rewrite the authenticated
    stubs (each a trap on this CPU, docs/arm64e-precompile.md), sign ad hoc."""
    precompile = out / 'b2l-precompile'
    run([ROOT / 'scripts/build-precompile.sh', precompile])
    for image in images:
        run(['xcrun', '--sdk', 'iphoneos', 'strip', '-x', image])
        run([precompile, '--write', '--quiet', image])
        run([precompile, '--verify', '--quiet', image])
        run(['/usr/bin/codesign', '--force', '--sign', '-', image])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--out', type=pathlib.Path, default=ROOT / 'out/metal',
                    help='work and output directory (default: out/metal, ignored by git)')
    ap.add_argument('--target', choices=('ios', 'host'), default='ios')
    ap.add_argument('--fetch-only', action='store_true', help='fetch, verify, unpack and patch the sources')
    ap.add_argument('--debug', action='store_true', help='assertions and symbols')
    ap.add_argument('--trace', metavar='PROCESS', help='diagnostic driver: say every draw of this one process, with the '
                    'middle pixel of its target (slow, not for daily use)')
    ap.add_argument('--jobs', type=int, default=os.cpu_count())
    a = ap.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=True)

    mesa = mesa_tree(out)
    libdrm = gles.unpack(out, gles.LIBDRM, gles.fetch(out, gles.LIBDRM), patches=False)
    root = gles.prefix(out, libdrm)
    if a.fetch_only:
        print('sources ready in', out / 'src')
        return
    overlay(mesa, out, a.target)
    env = gles.tools(out)
    build, environment = configure(out, mesa, env, root, a.target, a.debug)
    targets = ['src/gallium/targets/hakiosair/libhakiosair.dylib']
    if a.target == 'host':
        targets.append('src/gallium/targets/hakiosair/air_metal_test')
    run(['ninja', '-C', build, '-j', str(a.jobs)] + targets, env=environment)
    set_dir = out / a.target / 'b2l-metal'
    set_dir.mkdir(parents=True, exist_ok=True)
    for t in targets:
        shutil.copy(build / t, set_dir / pathlib.Path(t).name)
    library = set_dir / 'libhakiosair.dylib'
    if a.target == 'ios':
        run(['install_name_tool', '-id', f'{SET_DIR}/libhakiosair.dylib', library])
        images = [library] + build_driver(out, set_dir, a.trace)
        finish(out, images)
        for image in images:
            print(f'{image}: {image.stat().st_size} bytes, sha256 {gles.sha256(image)[:16]}')
    else:
        print('host build in', set_dir)


if __name__ == '__main__':
    main()
