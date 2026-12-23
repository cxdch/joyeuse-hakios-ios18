#!/bin/bash
# libdarwin-gl.dylib for iOS/iPadOS 18.7.x out of userland/userland/src/eagl.c, over Mesa 25.0.7 (out-$ARCH/libOSMesa.8.dylib.in).
# Environment: GLES_WORK (default: <repo>/../gles), DARWIN_ARCH (auto-detected via env.sh).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
# shellcheck source=../../darwin/userland/env.sh
source "$REPO/darwin/userland/env.sh"
W=${GLES_WORK:-$(cd "$REPO/.." && pwd)/gles}
ARCH=${DARWIN_ARCH:-arm64e}
U="$REPO/userland/userland"
O="$W/out18-$ARCH"
MESA_OUT="$W/out-$ARCH"
[ -f "$MESA_OUT/libOSMesa.8.dylib.in" ] || { echo "shim18.sh: no $MESA_OUT/libOSMesa.8.dylib.in (run graphics/adreno618/mesa.sh first)" >&2; exit 1; }
mkdir -p "$O/obj"
cd "$W"
CF="-O2 -fvisibility=hidden -I$U/src -I$O/obj -Wall -Wno-deprecated-declarations -Wno-unused-function -Wno-format-truncation"
llvm-nm --defined-only -g "$MESA_OUT/libOSMesa.8.dylib.in" | awk '$3 ~ /^_gl[A-Z]/ { print substr($3, 2) }' | sort -u > "$O/obj/exported-gl.txt"
python3 "$U/mkeagl.py" "$U/src/eagl_slots.txt" "$W/mesa/src/mapi/glapi/registry/gl.xml" "$O/obj/exported-gl.txt" "$U/src/eagl.c" > "$O/obj/eagl_gen.h"
$DYN $CF -c "$HERE/darwin_gl_setup.c" -o "$O/obj/setup.o"
for f in eagl gl_bergamota ca18_hook; do
	$DYN $CF -c "$U/src/$f.c" -o "$O/obj/$f.o"
done
$DYN $CF -fno-objc-arc -c "$U/src/ca18_context.m" -o "$O/obj/context.o"
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-gl.dylib -o "$O/libdarwin-gl.dylib.in" \
	"$O/obj"/{setup,context,eagl,gl_bergamota,ca18_hook}.o \
	-framework Foundation -framework CoreFoundation -framework IOKit -framework IOSurface -lobjc "$MESA_OUT/libOSMesa.8.dylib.in"
pac_strip "$O/libdarwin-gl.dylib.in" "$O/libdarwin-gl.dylib"
"$LDID" -S "$O/libdarwin-gl.dylib"
cp -f "$MESA_OUT/libOSMesa.8.dylib" "$O/"
llvm-otool -L "$O/libdarwin-gl.dylib" | tail -n +2
file -b "$O/libdarwin-gl.dylib" "$O/libOSMesa.8.dylib"
ls -lh "$O"/*.dylib
