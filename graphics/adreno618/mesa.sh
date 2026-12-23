#!/bin/bash
# Mesa 25.0.7 (OSMesa with OpenGL ES contexts, softpipe + freedreno) for iOS/iPadOS arm64 or arm64e, on Linux.
# Environment: GLES_WORK (default: <repo>/../gles), DARWIN_ARCH (auto-detected via env.sh), JOBS (default: 1).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
# shellcheck source=../../darwin/userland/env.sh
source "$REPO/darwin/userland/env.sh"
W=${GLES_WORK:-$(cd "$REPO/.." && pwd)/gles}
[ -d "$W/mesa" ] || { echo "mesa.sh: no $W/mesa (set GLES_WORK and run graphics/adreno618/merge.py first)" >&2; exit 1; }
cd "$W"
CC="$XNUDEPS/host/bin/xnu-clang"
ARCH=${DARWIN_ARCH:-arm64e}
JOBS=${JOBS:-1}
[ -d "$W/venv/bin" ] && export PATH="$W/venv/bin:$PATH"
LD_ARGS=()
if [ -x "${DARWIN_LD:-}" ]; then
	LD_ARGS=("'--ld-path=$DARWIN_LD'")
fi
EXTRA_LD=$(IFS=,; echo "${LD_ARGS[*]}")
cat > cross.ini <<INI
[binaries]
c = ['$CC', '-arch', '$ARCH', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE'${EXTRA_LD:+, $EXTRA_LD}]
cpp = ['${CC}++', '-arch', '$ARCH', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE', '-fuse-cxa-atexit'${EXTRA_LD:+, $EXTRA_LD}]
objc = ['$CC', '-arch', '$ARCH', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE'${EXTRA_LD:+, $EXTRA_LD}]
ar = 'llvm-ar'
ranlib = 'llvm-ranlib'
strip = 'llvm-strip'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = '$ARCH'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI
BUILD_DIR="build-$ARCH"
[ -f "$BUILD_DIR/build.ninja" ] || meson setup "$BUILD_DIR" mesa --cross-file cross.ini --wrap-mode=nofallback \
	--prefix=/darwin --libdir=lib --buildtype=release -Db_ndebug=true \
	-Dplatforms= -Dgallium-drivers=softpipe,freedreno -Dfreedreno-kmds=msm -Dvulkan-drivers= -Dglx=disabled \
	-Degl=disabled -Dgbm=disabled -Dosmesa=true -Dllvm=disabled -Dshared-glapi=enabled -Dgles1=enabled \
	-Dgles2=enabled -Dopengl=true -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dshader-cache=enabled \
	-Dshader-cache-max-size=128M -Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools= \
	-Dgallium-vdpau=disabled -Dgallium-va=disabled -Dgallium-xa=disabled -Dlmsensors=disabled -Dbuild-tests=false
ninja -j"$JOBS" -C "$BUILD_DIR" src/gallium/targets/osmesa/libOSMesa.8.dylib
mkdir -p "$W/out-$ARCH"
llvm-strip -x -o "$W/out-$ARCH/libOSMesa.8.dylib.in" "$BUILD_DIR/src/gallium/targets/osmesa/libOSMesa.8.dylib"
INSTALL_NAME_TOOL=$(command -v install_name_tool || command -v llvm-install-name-tool || echo "$THEOS/toolchain/linux/iphone/bin/install_name_tool")
"$INSTALL_NAME_TOOL" -id /darwin/lib/libOSMesa.8.dylib "$W/out-$ARCH/libOSMesa.8.dylib.in"
pac_strip "$W/out-$ARCH/libOSMesa.8.dylib.in" "$W/out-$ARCH/libOSMesa.8.dylib"
"$LDID" -S "$W/out-$ARCH/libOSMesa.8.dylib"
file -b "$W/out-$ARCH/libOSMesa.8.dylib"
ls -lh "$W/out-$ARCH/libOSMesa.8.dylib"
