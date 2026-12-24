#!/usr/bin/env python3
"""CoreMotion's motion capabilities without the iPhone's sensor processor, in our copy of the shared cache.

usage: [PACSTRIP=FILE] motion26.py CACHE_DIR [check]      (darwin26/dyld-strip, after pacstrip cache; run again: nothing to do)

CoreMotion's motion capabilities are a constant for each iPhone, and the iPhone 11's have three bits for its sensor processor's
own fusion: 5 (deviceMotion6Service), 6 (deviceMotionService) and 7 (the one with the compass). There is no such processor
here, and with one of them set CMDeviceMotion never comes (components/location/inject_coremotion.c has the whole account).
That library clears them in every process it is inserted in; but dyld keeps no launch data, and no table of the Swift
conformances, for a program with DYLD_INSERT_LIBRARIES (dyld, PathOverrides::dontUsePrebuiltForApp()), and it went into every
application: Spotify's start took a quarter more of the processor for it. Here the getter's own way out clears them:

    adrp x8, P; add x8, x8, #F; ldur x0, [x8, #0xaf]; ldrb w1, [x8]; ret
    adrp x8, P; ldr x0, [x8, #V]; ldrb w1, [x8, #F]; and x0, x0, #~0xe0; ret

The getter is found by its code, once in the cache or nothing is written.
"""
import mmap
import os
import re
import struct
import subprocess
import sys

BITS = 0xe0


def and_imm(value):
    """AND x0, x0, #VALUE for a VALUE whose zeros are one run (N=1, 64-bit elements)."""
    zeros = [i for i in range(64) if not value >> i & 1]
    assert zeros == list(range(zeros[0], zeros[-1] + 1)) and zeros[0] > 0 and zeros[-1] < 63
    ones, rotate = 64 - len(zeros), 64 - (zeros[-1] + 1)       # ones run from the bit after the zeros, around
    return 0x92400000 | rotate << 16 | (ones - 1) << 10


def main():
    if len(sys.argv) < 2 or (len(sys.argv) > 2 and sys.argv[2] != 'check'):
        sys.exit(__doc__.split('\n\n')[1])
    names = sorted(n for n in os.listdir(sys.argv[1]) if re.fullmatch(r'dyld_shared_cache_arm64e(\.\d+)?', n))
    word = lambda w: re.escape(struct.pack('<I', w))
    # adrp x8; ldr x8, [x8, #once]; cmn x8, #1; b.ne +0x18; adrp x8; then five words to the ret
    head = re.compile(b'(?s)' + word(0xb100051f) + word(0x540000c1) + b'(...[\x90\xb0\xd0\xf0])(....)(....)(....)' + word(0xd65f03c0))
    old, new = [], []
    for name in names:
        path = os.path.join(sys.argv[1], name)
        if os.path.getsize(path) == 0:
            continue
        with open(path, 'rb') as f, mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ) as m:
            for hit in head.finditer(m):
                if hit.start() % 4:
                    continue
                adrp, a, b, c = (struct.unpack('<I', hit.group(i))[0] for i in range(1, 5))
                if adrp & 0x1f != 8:
                    continue
                if a & 0xffc003ff == 0x91000108 and b == 0xf84af100 and c == 0x39400101:
                    old.append((path, hit.start(2), a >> 10 & 0xfff))
                elif a & 0xffc003ff == 0xf9400100 and b & 0xffc003ff == 0x39400101 and c == and_imm(~BITS & (1 << 64) - 1):
                    new.append((path, hit.start(2), 0))
    print(f'motion26: the capabilities\' getter as Apple has it: {len(old)}, with the bits cleared: {len(new)}')
    if len(old) + len(new) != 1:
        sys.exit('motion26: not once in this cache: nothing written')
    if new or len(sys.argv) > 2:
        return
    path, at, flag = old[0]
    value = flag + 0xaf
    if value % 8 or value > 0xff8:
        sys.exit(f'motion26: the value at {value:#x} of its page cannot be loaded by one instruction: nothing written')
    code = struct.pack('<3I', 0xf9400100 | value // 8 << 10, 0x39400101 | flag << 10, and_imm(~BITS & (1 << 64) - 1))
    with open(path, 'r+b') as f:
        f.seek(at)
        f.write(code)
    print(f'motion26: {os.path.basename(path)} at {at:#x}: {code.hex(" ", 4)}')
    pacstrip = os.environ.get('PACSTRIP') or os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'arch/arm64/tools/pacstrip')
    subprocess.run([pacstrip, 'resign', path], check=True)


main()
