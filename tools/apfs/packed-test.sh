#!/bin/bash
# File-system compression on the writable volume (apfs_fs_unpack, apfs_fs_write_rsrc in fs/apfs/apfs_fsw.c), on an image
# on this machine: apfs-wtest's "packed" with packed-samples.tar.xz, then apfsck over what it left.
#
# The samples are what iOS 27.3.1's libAppleArchive (ParallelCompressionAFSCStream*) stored for made-up text, by each of
# its methods (zlib, LZVN, stored, LZFSE, LZBITMAP): .plain the contents, .cmpf com.apple.decmpfs, .head and .body the two
# parts it writes the resource fork in (the body first, at the head's length; then the head at 0).
#
#   APFSPROGS=DIR tools/apfs/packed-test.sh [DAMAGED]     (DIR: linux-apfs/apfsprogs, built; DAMAGED files, default 2000)
#   CC=clang TOOL_CFLAGS="-fsanitize=address" ...         with every access checked
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
APFSPROGS=${APFSPROGS:-$HERE/../../userland/xnu-deps/build/apfsprogs}
for p in mkapfs apfsck; do
	[ -x "$APFSPROGS/$p/$p" ] || { echo "packed-test.sh: no $APFSPROGS/$p/$p (APFSPROGS=)" >&2; exit 1; }
done
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
APFS_SRC=${APFS_SRC:-$HERE/../../fs/apfs} "$HERE/build-wtest.sh" "$WORK/apfs-wtest" > "$WORK/build.log" 2>&1 ||
	{ cat "$WORK/build.log"; exit 1; }
mkdir "$WORK/samples"
tar -xJf "$HERE/packed-samples.tar.xz" -C "$WORK/samples"
truncate -s 400M "$WORK/image"
"$APFSPROGS/mkapfs/mkapfs" "$WORK/image"
"$WORK/apfs-wtest" packed "$WORK/image" "$WORK/samples" "${1:-2000}" 2>&1 | grep -v '^apfs: '
"$APFSPROGS/apfsck/apfsck" -cuw "$WORK/image"
echo "packed-test.sh: apfsck finds the volume clean"
