#!/usr/bin/env python3
"""corecrypto's FIPS self test passing again on the rewritten dyld shared cache.

usage: [PACSTRIP=FILE] fips26.py CACHE_DIR [compute | STORED COMPUTED]   (darwin26/dyld-strip, after pacstrip cache)

At boot launchd runs /usr/libexec/cc_fips_test (boot task "fips", RequireSuccess: a failure stops the
system). Its integrity test computes an HMAC over corecrypto's code and compares it with the value
stored in the library. pacstrip rewrote PAC instructions in that code, so the computed value differs,
and the boot ends with "FIPS_POST failed!". The rewrite is deterministic: the value corecrypto
computes from the rewritten code is printed by the test ("MAC generated: ..."), and put here in place
of the stored one ("In variable: ..."); then the file's page hashes are made again (pacstrip resign).

The values below belong to Darwin 26.6.2 (23G90, iPhone12,1) and to the pacstrip that rewrote the cache.
For another build (Darwin 27.2, 24B119) or another pacstrip, boot once, read the two lines from the log
("In variable" is STORED, "MAC generated" is COMPUTED) and give them as arguments.

Or without a boot, for any build: `compute`. The MAC is HMAC-SHA256 with a key of zeros over libcorecrypto's __TEXT,__text and the
stored one is the 32 bytes of its __TEXT,__fips_hmacs; both values of 24B119 come out of it (Apple's and the rewritten cache's).

PACSTRIP: the pacstrip that resigns, by default arch/arm64/tools/pacstrip (darwin/userland/env.sh builds it).
Run again over a cache that already has the computed value, it makes the page hashes of those files again:
a run that stopped between the two steps is finished, not taken for done.
"""
import hashlib
import hmac
import os
import struct
import subprocess
import sys

STORED = bytes.fromhex('B06786FCC46A8BBCF25DDD5C1CCD33E732292939A0C1CA59BA62F05C634772B2')
COMPUTED = bytes.fromhex('03BB3661D3F751049F94095E02F1DA842595709E6F8610943C2A6A7626548434')
REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PACSTRIP = os.environ.get('PACSTRIP') or os.path.join(REPO, 'arch/arm64/tools/pacstrip')


def compute(directory):
    """(the HMAC in this cache's libcorecrypto, the one its code has now)"""
    files, maps = {}, []
    for name in sorted(os.listdir(directory)):
        with open(os.path.join(directory, name), 'rb') as f:
            head = f.read(0x18)
            if head[:5] != b'dyld_' or name.endswith('.symbols'):
                continue
            offset, count = struct.unpack_from('<II', head, 0x10)
            f.seek(offset)
            table = f.read(32 * count)
        maps += [struct.unpack_from('<QQQ', table, 32 * i) + (name,) for i in range(count)]

    def read(address, size):
        for start, length, offset, name in maps:
            if start <= address and address + size <= start + length:
                f = files.setdefault(name, None) or open(os.path.join(directory, name), 'rb')
                files[name] = f
                f.seek(offset + address - start)
                return f.read(size)
        sys.exit(f'fips26: {address:#x} is not in this cache')

    base = min(m[0] for m in maps)
    images, count = struct.unpack('<II', read(base + 0x1c0, 8))
    for i in range(count):
        address, _, _, path, _ = struct.unpack('<QQQII', read(base + images + 32 * i, 32))
        if read(base + path, 35) == b'/usr/lib/system/libcorecrypto.dylib':
            break
    else:
        sys.exit('fips26: no libcorecrypto in this cache')
    header = read(address, 0x2000)
    found, at = {}, 32
    for _ in range(struct.unpack_from('<I', header, 16)[0]):
        command, size = struct.unpack_from('<II', header, at)
        if command == 0x19:    # LC_SEGMENT_64
            for s in range(at + 72, at + 72 + 80 * struct.unpack_from('<I', header, at + 64)[0], 80):
                key = header[s + 16:s + 32].rstrip(b'\0') + b',' + header[s:s + 16].rstrip(b'\0')
                found[key] = read(*struct.unpack_from('<QQ', header, s + 32)) if key in (b'__TEXT,__text', b'__TEXT,__fips_hmacs') else None
        at += size
    if len(found.get(b'__TEXT,__fips_hmacs') or b'') != 32 or not found.get(b'__TEXT,__text'):
        sys.exit('fips26: libcorecrypto has no __text or no __fips_hmacs of 32 bytes: not as this knows it')
    return found[b'__TEXT,__fips_hmacs'], hmac.new(bytes(32), found[b'__TEXT,__text'], hashlib.sha256).digest()


def main():
    global STORED, COMPUTED
    if len(sys.argv) not in (2, 3, 4) or (len(sys.argv) == 3 and sys.argv[2] != 'compute'):
        sys.exit(__doc__)
    directory = sys.argv[1]
    if len(sys.argv) == 3:
        STORED, COMPUTED = compute(directory)
        print(f'fips26: stored {STORED.hex()}, the code as it is {COMPUTED.hex()}')
    if len(sys.argv) == 4:
        STORED, COMPUTED = bytes.fromhex(sys.argv[2]), bytes.fromhex(sys.argv[3])
    # (before a byte is written: a value replaced and its pages not hashed again is a cache dyld refuses)
    if not os.access(PACSTRIP, os.X_OK):
        sys.exit(f'fips26: no pacstrip at {PACSTRIP} (darwin/userland/env.sh builds it; or PACSTRIP=FILE)')
    changed = []
    for name in sorted(os.listdir(directory)):
        path = os.path.join(directory, name)
        with open(path, 'r+b') as f:
            data = f.read()
            at = data.find(STORED)
            if at < 0:
                continue
            if data.find(STORED, at + 1) >= 0:
                sys.exit(f'fips26: {name}: the stored value is there more than once')
            f.seek(at)
            f.write(COMPUTED)
            changed.append(path)
            print(f'fips26: {name} at {at:#x}: stored HMAC replaced')
    if not changed:
        # replaced by an earlier run, which may have stopped before its resign: those files are resigned again
        # (it makes the same hashes of the same pages)
        for name in sorted(os.listdir(directory)):
            with open(os.path.join(directory, name), 'rb') as f:
                if COMPUTED in f.read():
                    changed.append(os.path.join(directory, name))
        if not changed:
            sys.exit('fips26: the stored value is not in this cache')
        print(f'fips26: the computed value is there already ({len(changed)} files): their page hashes made again')
    subprocess.run([PACSTRIP, 'resign'] + changed, check=True)


if __name__ == '__main__':
    main()
