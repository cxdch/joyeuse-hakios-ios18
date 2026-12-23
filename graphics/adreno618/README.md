# Adreno 618 OpenGL ES 3.2 Fallback (iOS / iPadOS 18.7.x)

Builds `/darwin/lib/libdarwin-gl.dylib` and `/darwin/lib/libOSMesa.8.dylib` (Mesa 25.0.7 `freedreno` FD618) for `miatoll` (kernel boot-arg `a618=8`, without `metal=1`).

> For hardware-accelerated **Metal** on Adreno 618 (`a618=8 metal=1 gl=0`), use [Arcturus Engine](../arcturus/README.md) built with `A618=1` (`darwin/userland/arcturus.sh`), which is the primary GPU path for iPadOS 18.7.12 (`22H390`).

## Files

| File | Purpose |
| --- | --- |
| `merge.py` | Patches Mesa 25.0.7 with Bergamota's patch (MIT) plus this repository's `freedreno-darwin.patch`, `darwin-sdk.patch`, `darwin-drm/`, and `darwin_hw_drm.c`. |
| `darwin_hw_drm.c` | IOSurface-backed DRM buffer glue over the kernel's `DarwinGPU` service. |
| `mesa.sh` | Configures and cross-builds `libOSMesa.8.dylib` for `DARWIN_ARCH` (`arm64` or `arm64e`, auto-detected via `darwin/userland/env.sh`). |
| `darwin_gl_setup.c` | Library constructor: console logging and on-disk Mesa shader cache setup. |
| `shim18.sh` | Compiles and links `libdarwin-gl.dylib` from `userland/userland/src/{eagl,gl_bergamota,ca18_hook}.c` and `ca18_context.m` against `libOSMesa.8.dylib`. |

## Building

Unpack Mesa 25.0.7 into `$GLES_WORK/mesa` (default `GLES_WORK`: `<repo>/../gles`) and point `BERGAMOTA_PATCH` at `bergamota-mesa-25.0.7.patch`:

```bash
export GLES_WORK=/path/to/gles
export BERGAMOTA_PATCH=/path/to/bergamota-mesa-25.0.7.patch
export IOS=/path/to/work/ipados18
export DARWIN_ARCH=arm64    # or arm64e for iPhone11,8 / 18.7.8

python3 graphics/adreno618/merge.py
JOBS=1 bash graphics/adreno618/mesa.sh
bash graphics/adreno618/shim18.sh
```

Output binaries are written to `$GLES_WORK/out18-$DARWIN_ARCH/{libdarwin-gl.dylib,libOSMesa.8.dylib}`.

## QuartzCore 18.7.x Hook Profiles

CoreAnimation's OpenGL ES renderer in iOS/iPadOS 18.7.x lacks built-in shaders for `ds8` (backdrop blur downsample), `vcm` (vibrant layers), `vrd`/`vrb` (variable-radius blur), `c4p`, and several related functions. `userland/userland/src/eagl.c` supplies them, and `userland/userland/src/ca18_hook.c` matches all 106 functions by name against runtime-verified `QuartzCore` profiles:

- **iOS 18.7.8 (`22H352`, `iPhone11,8`, `arm64e`)**
- **iPadOS 18.7.12 (`22H390`, `iPad7,11`, plain `arm64`)**
