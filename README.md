# HackiOS for Redmi Note 9 Pro (`joyeuse` / `miatoll`) — iPadOS 18.7.12

Port of **iPadOS 18.7.12 (`22H390`, `iPad7,11`, plain `arm64`)** to **Xiaomi Redmi Note 9 Pro (`joyeuse` / `miatoll`, Qualcomm SM7125 Snapdragon 720G, Adreno 618, 6 GB RAM, 128 GB UFS)** built on **HackiOS** (`xnu-12377.121.6`, Darwin 18, 26, and 27).

On top of Apple's open-source XNU release, this repository provides the UEFI loader (`arch/arm64/boot/`), hardware drivers (`drivers/`), APFS and RAM filesystems (`fs/`), the **Arcturus Engine** Metal GPU stack (`graphics/arcturus/`), the Adreno 618 OpenGL ES fallback (`graphics/adreno618/`), and user-space runtime shims (`darwin/`, `components/`, `userland/`).

> **No Apple or vendor files are in this repository:** no IPSW, no dyld shared cache, no Qualcomm firmware, no device backups, and no phone-specific GPT GUIDs. Everything proprietary is unpacked or pulled on your own machine and verified excluded by `tools/check-publishable.sh`.

- **Full port & build guide:** [Documentation/joyeuse-ipados18.md](Documentation/joyeuse-ipados18.md)
- **Board package notes (`miatoll`):** [arch/arm64/boot/dts/miatoll/README.md](arch/arm64/boot/dts/miatoll/README.md)
- **All documentation:** [Documentation/README.md](Documentation/README.md) ([中文](Documentation/README.md#中文))

---

## Status

"Seen on a phone", "runs in QEMU", and "passes the host tests" are kept strictly separate here.

### Verified on Hardware (`joyeuse` — iPadOS 18.7.12 `22H390`, plain `arm64`)

| Subsystem | Boot-arg(s) | State on `joyeuse` |
| --- | --- | --- |
| **UEFI & `xnuloader`** | Mu-Silicium 3.6 + `loader.efi` | Built with LLVM 18.1.8 (`-flto`); `5106 MB` contiguous RAM, `1080x2400` framebuffer. |
| **XNU 12377 SMP + `cpufreq`** | `cpus=8 bootcpu=7 cpufreq=1 buttons=1` | All 8 cores (`RRRRRRRR`), GICv3, virtual timer PPI 19, up to 1804 / 2323 MHz, power & volume keys. |
| **Metal GPU (Arcturus Engine)** | `a618=8 metal=1 gl=0` | `Adreno 618 (Arcturus Engine 2.0, chip 0x6010800)` built with `A618=1` + Mesa 25.0.7 AIR→NIR→ir3. Hardware wallpaper, frosted glass blur, widgets, Dock, live UI (`~102` submissions / 5 s, 0 hangs, 0 SMMU faults). |
| **OpenGL ES 3.2 (fallback)** | `a618=8` (without `metal=1`) | Plain `arm64` Mesa 25.0.7 FD618 (`libOSMesa.8.dylib` + `libdarwin-gl.dylib`) with `22H390` `QuartzCore` hooks (`106/106` functions resolved). |
| **UFS Storage & `var_store`** | `ufs=2 root_apfs=ufs_darwin ufs_write=1 var_store=1` | 5.6 GiB `--metal` system APFS image on `/dev/block/sda19` (`darwin`), booted via 4 MB `flashboot.apfs` (~1 s USB upload). Read/write verified (`260 MB`, 63 writes, 0 refused). |
| **Wi-Fi (`WCN3990`)** | `modem=1 modem_after=45 wifi=1 if_attach_nx=3` | `ath10k.o` linked into XNU (`KCONFIG_FRAGMENTS="darwin ios18"`), QRTR WLFW + `en0` `UP RUNNING` + `wifid`/`apple80211` scanning, 0 SMMU faults. |
| **Touch & Backlight** | `ft8756=1 backlight=2` | FocalTech FT8756 (`1080x2400`) + PM6150L WLED brightness slider hooked into `SpringBoard` and `backboardd`. |
| **Audio, Battery, Haptic, Torch** | `adsp=1 adsp_after=15 sound=4 qg=1 charge=1 aw8624=5 torch=3` | ADSP (11 services) + TAS2562 speaker path, real `PM6150 QG` % + charging bolt in iPadOS status bar (`22H390` hooks), AW8624 haptics, PMIC torch. |

### Upstream HackiOS Targets & Emulation

| Target | State |
| --- | --- |
| **Darwin 27.2 (`24B119`) / 26.6.2 (`23G90`)** | Supported upstream on Snapdragon 778G/780G (`redwood`/`renoir`, `arm64e` + `pacstrip`) and in QEMU. See [Documentation/darwin26-boot.md](Documentation/darwin26-boot.md) and [Documentation/metal-plugin.md](Documentation/metal-plugin.md). |
| **QEMU (`virt`, aarch64)** | Full boot & self-test suite via `make qemu` ([Documentation/qemu.md](Documentation/qemu.md)). |
| **Host Checks** | Lint, board/Kconfig validation, boot-args sync, and driver/tool unit tests via `make check`. |

---

## Quick Start (`joyeuse` / iPadOS 18.7.12)

See [Documentation/joyeuse-ipados18.md](Documentation/joyeuse-ipados18.md) for complete setup, IPSW unpacking, firmware staging, local `DARWIN_DEVICES` UFS override, and partitioning steps.

### 1. Build on Linux

```bash
export XNU_CLANG_DIR=/usr/bin
export THEOS=$HOME/theos
export IOS=/path/to/work/ipados18
export DARWIN_DEVICES=/path/to/local/devices   # external board.dts with your phone's storage { } GUID
export DARWIN_ARCH=arm64

# Wi-Fi driver (WCN3990) & XNU 12377 (Skywalk v18)
JOBS=1 bash kernel/lx/build-ath10k.sh
KCONFIG_FRAGMENTS="darwin ios18" JOBS=1 bash kernel/build.sh -j1

# UEFI loader (must use genuine LLVM 18.1.8 matching Mu-Silicium 3.6)
PATH="/path/to/llvm18/bin:$PATH" BOARD=miatoll IDENTITY="$IOS/DeviceTree.bin" bash arch/arm64/boot/build.sh

# Plain-arm64 userland + Arcturus Engine Metal (Adreno 618) + ramdisks + UFS system image
bash darwin/userland/inj26.sh
A618=1 JOBS=1 bash darwin/userland/arcturus.sh
env -u JOBS BOARD=miatoll SETUP=0 APFS_JOBS=1 bash darwin/userland/root26-darwin.sh
LAUNCHDAEMONS="$IOS/jobs26" WALLPAPER=blue MODEM_FW="$MODEM_FW" APFS_JOBS=1 \
  python3 darwin/tools/mkimage26.py --metal "$IOS/system18-ipad7-flash.apfs"
```

### 2. Boot from Fastboot (UFS + Arcturus Metal)

```bash
export BENCH_HOME=fastboot

./bench enter
./bench ramdisk "$IOS/flashboot.apfs"

BENCH_SECS=0 BENCH_CMDLINE="ufs=2 root_apfs=ufs_darwin ufs_write=1 var_store=1 var_save_secs=90 \
  a618=8 metal=1 gl=0 ft8756=1 backlight=2 qg=1 charge=1 aw8624=5 torch=3 \
  adsp=1 adsp_after=15 sound=4 modem=1 modem_after=45 wifi=1 if_attach_nx=3 \
  launchd_unsecure_cache=1 island=0 ipc_opted_out=1 cpus=8 bootcpu=7 cpufreq=1 buttons=1" \
  ./bench run
```

### 3. Host Verification & QEMU

```bash
make check          # lint + boards + kconfig + boot-args + host unit tests
make qemu           # boot the built kernel in QEMU and run self-tests
```

For the generic OpenCore/OpenDuet packaging workflow (`envsetup.sh` / `lunch` / `mka`) and porting new Snapdragon devices, see [Documentation/building.md](Documentation/building.md), [Documentation/porting.md](Documentation/porting.md), and [Documentation/porting-checklist.md](Documentation/porting-checklist.md).

---

## Repository Layout

| Directory | Contents |
| --- | --- |
| `arch/arm64/` | UEFI loader (`boot/`), board & SoC descriptions (`boot/dts/`, including `miatoll/`), platform kernel code (`kernel/`), defconfigs & Kconfig (`configs/`), `pacstrip` (`tools/`) |
| `boot/opencore/` | **Darwin OpenCore** & **OpenDuet** UEFI boot kit (portable Snapdragon ADB dumper, `EFI/` builder, `boot.img` packager) |
| `components/` | Darwin userland subsystems (`apple-id`, `audio`, `brightness`, `camera`, `icons`, `island`, `location`, `sep`, `statusbar`, `tweaks`, `wallpaper`) and pinned upstream manifest (`upstream.dts`) |
| `crypto/`, `security/` | Kernel cryptography stand-in (`minicrypto`) and AMFI/Sandbox policy replacements |
| `darwin/` | User-space build scripts (`userland/`: `inj26.sh`, `arcturus.sh`, `root26-darwin.sh`, `ssh.sh`) and IPSW/APFS image tools (`tools/`: `unpack.sh`, `mkimage26.py`, `ramdisk-root.py`) |
| `device/` | Declarative device and SoC product manifests (`device/common/`, `device/qcom/`, `device/xiaomi/redwood/`) |
| `Documentation/` | Port guides, architecture, drivers, boot-args reference, and troubleshooting ([index](Documentation/README.md)) |
| `drivers/` | Qualcomm hardware drivers (`board/`, including `adreno618.c` and `miatoll_*.c`) and IOKit replacements (`iokit/`) |
| `fs/` | Read/write APFS driver and in-memory `ramfs` |
| `graphics/arcturus/` | **Arcturus Engine** Metal GPU driver, PM4/GMEM scheduler, AIR→NIR→ir3 compiler (A635 & `A618=1`), runtime plugin, and Rust helper |
| `graphics/adreno618/` | Adreno 618 OpenGL ES 3.2 fallback builder (Mesa 25.0.7 FD618 + `libdarwin-gl.dylib`) |
| `include/`, `init/`, `lib/` | Shared kernel/user headers, `stage0`/`init`/`var_store`, and `libmini` |
| `kernel/` | Apple `xnu-12377.121.6` pin (`UPSTREAM`), topic patches (`patches/`), overlay, build system, and LinuxKPI Wi-Fi layer (`lx/`, `ath10k` & `ath11k`) |
| `tools/`, `scripts/`, `workbench/` | Build/validation tools, operator scripts, and host unit test suite |
| `userland/` | First-generation user-space sources shared by the current injected libraries (`userland/userland/src/`) |

The full directory map is in [Documentation/layout.md](Documentation/layout.md); subsystem ownership is in [MAINTAINERS](MAINTAINERS).

---

## Contributing

- Edit sources at their canonical location (e.g. `drivers/board/thermal.c`), not inside an assembled kernel tree.
- `make check` must pass before every commit; for kernel edits also run `kernel/verify.sh` and `kernel/syntax-check.sh`.
- Never commit Apple binaries/files, OEM firmware, device dumps, or personal GPT GUIDs (`tools/check-publishable.sh` enforces this).
- Keep commits focused and clearly state what was verified (compile / host test / live hardware).

More: [CONTRIBUTING.md](CONTRIBUTING.md).

---

## Credits & Upstream Developers

Built on upstream **HackiOS**:

- `@oodze`
- `@netusd`
- `@chainarb`
- `@wryzzew`
- `@hxfuxyyXD`
- `@hualuo520`, Rhaenja Hun｜杭润嘉, Developer / Sponsor
- `@qdizax-w` (`miatoll` / SM7125 bring-up foundation)

---

## Licence

Original project code and documentation are licensed under the **MIT License** ([LICENSES/preferred/MIT](LICENSES/preferred/MIT)). Code extending Apple's XNU kernel or derived from Darwin is licensed under **APSL 2.0** ([LICENSES/other/APSL-2.0](LICENSES/other/APSL-2.0)). Third-party attribution and per-directory licensing details are listed in [NOTICE.md](NOTICE.md).
