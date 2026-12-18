#!/bin/bash
# OpenGL ES for iOS 26/27 applications, drawn by Mesa on the Adreno: $OBJ/eagl/libhakios-eagl.dylib (eagl_app.m,
# which says how) and $OBJ/eagl/libOSMesa.8.dylib (15 MB), each with the install name $EAGL_DIR/NAME. kern.exec_inject puts the
# first into the applications named for it; it loads the second by that name.
#
#   EAGL_DIR    where the two are on the phone (default /private/var/hakios/eagl, on the data volume, put there by the
#               device's install step, sunfish: ios27/install-eagl.sh): the small image has no room for Mesa (it is at the loader's 64 MB). (Not in $OBJ itself: root26-darwin.sh puts
#               every $OBJ/*.dylib into the image, and with these the boot no longer fit the loader, 12-18.)
#
# OSMesa is the one components/metal/plugin/tools/mk-mesa.sh configures (softpipe and freedreno, with the patches in
# components/metal/plugin/tools/mesa, osmesa-es-profile and freedreno-darwin among them) and does not build: the
# plug-in's build (metal.sh) only wants the compiler's archives, so this asks ninja for the library in the same
# directory. The table of mkeagl.py is made from Darwin's slots (userland/userland/src/eagl_slots.txt, iOS 16.5's,
# the same in 27.3), Mesa's gl.xml and what this OSMesa exports.
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
EAGL_DIR=${EAGL_DIR:-/private/var/hakios/eagl}
M=$IOS_REPO/components/metal/plugin
B=$XNUDEPS/build/mesa
export IOS_ARCH=arm64e
E=$OBJ/eagl
mkdir -p "$E"
"$M/tools/mk-mesa.sh" > "$OBJ/mk-mesa.log" 2>&1 || { tail -20 "$OBJ/mk-mesa.log" >&2; exit 1; }
ninja -C "$B/build-$IOS_ARCH" src/gallium/targets/osmesa/libOSMesa.8.dylib > "$OBJ/eagl/ninja.log" ||
	{ tail -20 "$OBJ/eagl/ninja.log" >&2; exit 1; }
llvm-strip -x -o "$E/libOSMesa.8.dylib" "$B/build-$IOS_ARCH/src/gallium/targets/osmesa/libOSMesa.8.dylib"
install_name_tool -id "$EAGL_DIR/libOSMesa.8.dylib" "$E/libOSMesa.8.dylib" 2>/dev/null ||
	"$XNUDEPS/host/bin/install_name_tool" -id "$EAGL_DIR/libOSMesa.8.dylib" "$E/libOSMesa.8.dylib"
VERSION=$(cd "$B" && ls -d mesa-*/ | sed 's|mesa-||; s|/||' | sort -V | tail -1)
llvm-nm -gU "$E/libOSMesa.8.dylib" | awk '$3 ~ /^_gl/ { print substr($3, 2) }' | sort -u > "$OBJ/eagl/exported.txt"
"$US/mkeagl.py" "$US/src/eagl_slots.txt" "$B/mesa-$VERSION/src/mapi/glapi/registry/gl.xml" "$OBJ/eagl/exported.txt" \
	"$RN/userland/eagl_app.m" > "$OBJ/eagl/eagl_gen.h"
$DYN -dynamiclib -fobjc-arc -DGL_GLEXT_PROTOTYPES -I"$B/mesa-$VERSION/include" -I"$OBJ/eagl" -framework Foundation \
	-framework QuartzCore -framework IOSurface -framework CoreGraphics "$E/libOSMesa.8.dylib" \
	-install_name "$EAGL_DIR/libhakios-eagl.dylib" -o "$E/libhakios-eagl.dylib" "$RN/userland/eagl_app.m"
for f in libOSMesa.8.dylib libhakios-eagl.dylib; do
	pac_strip "$E/$f"
	"$LDID" -S "$E/$f"
done
echo "eagl26.sh: $E/libhakios-eagl.dylib and libOSMesa.8.dylib ($(stat -c %s "$E/libOSMesa.8.dylib") bytes), for $EAGL_DIR"
