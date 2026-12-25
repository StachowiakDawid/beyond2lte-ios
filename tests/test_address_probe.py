#!/usr/bin/env python3
"""Arm's cores need an ISB between an address translation instruction (AT) and
the read of its result (PAR_EL1); without it the answer can be an older one.
Checks the source of the kernel's probes, then the built kernel when given.
usage: test_address_probe.py XNU [KERNEL]"""
import pathlib, re, subprocess, sys
X = pathlib.Path(sys.argv[1])
found = 0
for name in ('osfmk/arm64/machine_routines_asm.s', 'osfmk/arm64/iofilter_asm.s'):
    text = re.sub(r'/\*.*?\*/', '', (X / name).read_text(), flags=re.S)
    code = [re.sub(r'//.*', '', line).strip().lower() for line in text.splitlines()]
    code = [line for line in code if line and not line.startswith('#')]
    for i, line in enumerate(code):
        if re.match(r'at\s+s1', line):
            assert code[i + 1].startswith('isb'), f'{name}: "{line}" is followed by "{code[i + 1]}"'
            found += 1
assert found >= 4, found
if len(sys.argv) > 2:
    names = ('_mmu_kvtop', '_mmu_uvtop', '_mmu_kvtop_wpreflight')
    out = subprocess.run(['xcrun', 'llvm-objdump', '-d', '--no-show-raw-insn', '--disassemble-symbols=' + ','.join(names), sys.argv[2]],
                         check=True, capture_output=True, text=True).stdout
    code = [m.group(1).lower() for m in re.finditer(r'^[0-9a-f]+:\s+(\S+)', out, re.M)]
    probes = [i for i, op in enumerate(code) if op == 'at']
    assert len(probes) == len(names) and all(code[i + 1] == 'isb' for i in probes), [code[i:i + 2] for i in probes]
print(f'address probe test passed: {found} probes')
