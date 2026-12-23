#!/usr/bin/env python3
"""Static ARM1176 / Linux 2.6.38.8 compatibility audit for homekit/build/native/arm/nest-hap."""
import glob
import hashlib
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent / 'build/native/arm'
BIN = ROOT / 'nest-hap'
READELF = '/usr/local/opt/llvm/bin/llvm-readelf'
OBJDUMP = '/usr/local/opt/llvm/bin/llvm-objdump'
NM = '/usr/local/opt/llvm/bin/llvm-nm'

# Linux 2.6.38.8 max ARM EABI syscall is 369 (prlimit64).
# Newer syscalls allowed only when musl falls back on ENOSYS or ARM-private range:
ALLOWED_POST_2638 = {
    397: ('statx', {195, 196, 197}),          # falls back to stat64/lstat64/fstat64
    403: ('clock_gettime64', {263}),          # falls back to clock_gettime
    983045: ('__ARM_NR_set_tls', set()),      # ARM-private syscall since Linux 2.6.11
}

FORBIDDEN_INSNS = re.compile(
    r'\b(dmb|dsb|isb|movw|movt|udiv|sdiv|vmov|vldr|vstr|vadd|vmul|vpush|vpop'
    r'|rbit|bfi|ubfx|sbfx|clrex|ldrex[bh]|strex[bh]|<unknown>)\b'
)


def run(cmd):
    return subprocess.check_output(cmd, text=True)


def main():
    if not BIN.exists():
        sys.exit(f'Missing ARM binary: {BIN}')

    data = BIN.read_bytes()
    sha = hashlib.sha256(data).hexdigest()

    hdr = run([READELF, '-h', '-l', '-S', '-A', str(BIN)])
    assert 'Class:                             ELF32' in hdr
    assert 'Machine:                           ARM' in hdr
    assert 'Flags:                             0x5000200' in hdr
    assert 'INTERP' not in hdr, 'Unexpected dynamic interpreter'
    assert 'DYNAMIC' not in hdr, 'Unexpected dynamic segment'
    assert 'GNU_STACK' in hdr and 'RWE' not in hdr, 'Executable stack detected'
    assert 'Value: arm1176jz-s' in hdr, 'Unexpected CPU_name'
    assert 'Description: ARM v6' in hdr, 'Unexpected CPU_arch'

    pt_load_memsz = 0
    for line in hdr.splitlines():
        if line.strip().startswith('LOAD '):
            pt_load_memsz += int(line.split()[5], 16)

    sections = {}
    for line in hdr.splitlines():
        m = re.match(r'\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+[0-9a-f]+\s+[0-9a-f]+\s+([0-9a-f]+)', line)
        if m:
            sections[m.group(1)] = int(m.group(2), 16)

    # Disassembly audit for ARMv7/VFP instructions and syscalls
    dis = run([OBJDUMP, '-d', '--triple=armv6-none-eabi', str(BIN)]).splitlines()
    bad = [l.strip() for l in dis if FORBIDDEN_INSNS.search(l)]
    assert not bad, f'Forbidden ARMv7/VFP/unknown instructions: {bad[:5]}'

    syscalls = set()
    for idx, line in enumerate(dis):
        if '\tsvc\t#0x0' not in line:
            continue
        for back in range(1, 20):
            if idx - back < 0:
                break
            m = re.search(r'\bmov\tr7, #(\d+)', dis[idx - back])
            if m:
                val = int(m.group(1))
                for fwd in range(idx - back + 1, idx):
                    mo = re.search(r'\borr\tr7, r7, #(\d+)', dis[fwd])
                    if mo:
                        val |= int(mo.group(1))
                    ma = re.search(r'\badd\tr7, r7, #(\d+)', dis[fwd])
                    if ma:
                        val += int(mo.group(1))
                syscalls.add(val)
                break

    post = sorted(n for n in syscalls if n > 369)
    for n in post:
        assert n in ALLOWED_POST_2638, f'Unapproved post-2.6.38 syscall: {n}'
        name, fallbacks = ALLOWED_POST_2638[n]
        if fallbacks:
            assert fallbacks & syscalls, f'Syscall {n} ({name}) missing fallback {fallbacks}'

    # Object file symbol audit for pthread / clone
    objs = glob.glob(str(ROOT / '*.o'))
    assert objs, 'No ARM object files found'
    nm_out = run([NM, '-u', *objs])
    bad_syms = [
        l.strip() for l in nm_out.splitlines()
        if re.search(r'\b(pthread_|__clone|clone)\b', l) and 'mbedtls_' not in l
    ]
    assert not bad_syms, f'Unexpected thread symbols: {bad_syms}'

    print(f'ARM ELF audit passed: {BIN.name}')
    print(f'  Size: {len(data)} bytes | SHA-256: {sha}')
    print(f'  .text: {sections.get(".text", 0)} B | .rodata: {sections.get(".rodata", 0)} B | '
          f'.data: {sections.get(".data", 0)} B | .bss: {sections.get(".bss", 0)} B')
    print(f'  PT_LOAD MemSiz: {pt_load_memsz} bytes ({pt_load_memsz / 1024:.1f} KiB)')
    print(f'  ARMv6 ISA: 0 forbidden ARMv7/VFP/unknown instructions across {len(dis)} lines')
    print(f'  Threads: 0 pthread/clone symbols in {len(objs)} object files')
    print(f'  Syscalls > 369 (all fallback-verified or ARM-private): {post}')


if __name__ == '__main__':
    main()
