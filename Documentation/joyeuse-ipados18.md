# iPadOS 18.7.12 (`22H390`, `iPad7,11`) on Xiaomi Redmi Note 9 Pro (`joyeuse` / `miatoll`)

Port of **iPadOS 18.7.12 (`22H390`)** from **iPad 7 (`iPad7,11` / `J171AP`, A10 Fusion, plain `arm64` without PAC)** to **Xiaomi Redmi Note 9 Pro (`joyeuse` / `miatoll`, Qualcomm SM7125 Snapdragon 720G, Adreno 618, 6 GB RAM, 128 GB UFS)** on top of HackiOS (`xnu-12377.121.6`).

Using the plain `arm64` iPad 7 IPSW avoids PAC stripping on the dyld shared cache and system Mach-O binaries on ARMv8.2 Cortex-A76/A55 cores, and ships native `QuartzCore.framework/default.metallib` plus system `.metallib` libraries for hardware-accelerated **Arcturus Engine Metal** on Adreno 618.

---

## Verified Hardware Status (`joyeuse`)

| Subsystem | Boot-arg(s) | Verified behavior |
| --- | --- | --- |
| UEFI & `xnuloader` | Mu-Silicium 3.6 + `loader.efi` | Built with **LLVM 18.1.8** (`clang` + `lld-link` 18.1.8 — EDK2 `CLANGPDB` uses `-flto`; mismatched LLVM/LLD versions fail before `XnuLoaderMain`). 5106 MB contiguous free RAM (`0xC0000000..0x1FF27D000`), `1080x2400` framebuffer at `0x9C000000`. |
| XNU 12377 SMP + cpufreq | `cpus=8 bootcpu=7 cpufreq=1 buttons=1` | All 8 cores (`RRRRRRRR`), GICv3, virtual timer PPI 19, up to 1804/2323 MHz, power/volume keys. |
| Display | `MiniIOMobileFramebuffer` | `1620x2160 @2x` iPad 7 virtual canvas on `1080x2400` Huaxing LCD panel (untouched iPadOS UI). |
| **Metal GPU (Arcturus Engine)** | `a618=8 metal=1 gl=0` | `Adreno 618 (Arcturus Engine 2.0, chip 0x6010800)` built with `A618=1` and Mesa 25.0.7 AIR+ir3 compiler. Hardware-accelerated wallpaper, frosted glass blur, widgets, Dock, live UI (`~102` submissions / 5 s, 0 hangs, 0 SMMU faults). GMEM and hardware bicubic stay disabled by default on `a6xx_gen1` (`A618=1`). |
| **OpenGL ES GPU (fallback)** | `a618=8` (without `metal=1`) | Plain `arm64` `libOSMesa.8.dylib` + `libdarwin-gl.dylib` (Mesa 25.0.7 FD618) with `22H390` `QuartzCore` hooks in `userland/userland/src/ca18_hook.c` (`106/106` CA functions resolved). |
| UFS storage & `var_store` | `ufs=2 root_apfs=ufs_darwin ufs_write=1 var_store=1` | Boots 5.6 GiB `--metal` APFS system image from `/dev/block/sda19` (`darwin`, 24 GiB carved from end of `userdata`) using 4 MB `flashboot.apfs` (1 s upload). Read/write verified (`260 MB`, 63 writes, 0 refused) with local `DARWIN_DEVICES` `storage { }` (`write-first = <2097152>`). |
| Wi-Fi (`WCN3990`) | `modem=1 modem_after=45 wifi=1 if_attach_nx=3` | `ath10k.o` linked into XNU (`KCONFIG_FRAGMENTS="darwin ios18"`), modem + QRTR WLFW + `en0` `UP RUNNING` + `wifid`/`apple80211` scanning cleanly with 0 SMMU faults. |
| Touch (`FT8756`) | `ft8756=1` | FocalTech FT8756 (`1080x2400`) firmware loaded and registered in `backboardd`. |
| Backlight (`PM6150L WLED`) | `backlight=2` | Live brightness control hooked into `SpringBoard` and `backboardd`. |
| Audio (`ADSP` + `TAS2562`) | `adsp=1 adsp_after=15 sound=4` | ADSP linked (11 services, audio services up), TAS2562 I2S 48 kHz 32-bit speaker path active, `DarwinAudio.driver` loaded. |
| Battery (`PM6150 QG`) | `qg=1 charge=1` | Real SoC %, voltage, current, and charging bolt displayed in iPadOS status bar via `22H390` `UIDevice`/`_UIBatteryView` hooks. |
| Haptic & Torch | `aw8624=5 torch=3` | AW8624 haptic driver and PMIC flashlight initialized cleanly. |

---

## Reproducible Build Steps (Linux Host)

Keep all Apple IPSW extractions, Qualcomm firmware dumps, backups, and device-specific GPT GUIDs **outside** the git repository. For low-RAM hosts, pass `JOBS=1` (for Make/Ninja/`build-ath10k.sh`) and `APFS_JOBS=1` (for `mkimage26.py`/`mkapfs.py`), and always `unset JOBS` when running `root26-darwin.sh` (which uses `JOBS` for its launchd daemon list).

### 1. Unpack IPSW & Stage Firmware

- Unpack `iPad_10.2_18.7.12_22H390_Restore.ipsw` into `$IOS` (`rootfs/`, `cryptex/{os,app}/`, `dyld/dyld_shared_cache_arm64*`, `var.skel`, `DeviceTree.bin`).
- Place your phone's extracted GPU/touch/haptic/ADSP blobs (`a615_zap.*`, `a618_gmu.bin`, `a630_sqe.fw`, `ft8756.bin`, `nt36675.bin`, `aw8624_haptic.bin`, `adsp.*`) into gitignored `firmware/miatoll/fw/`.
- Keep your phone's `/vendor/firmware_mnt/image` dump (containing `modem.mdt`, `modem.b*`, `wlanmdsp.mbn`, `bdwlan.*`, `modem_pr/`) outside the repo as `$MODEM_FW`.
- Place your built Mu-Silicium 3.6 `SILICIUM_UEFI.fd`, `BootShim.bin`, and `device-tree.dtb` (built with genuine LLVM 18.1.8) into gitignored `firmware/miatoll/uefi/`.

### 2. Local UFS `storage { }` Override (Outside Git)

Never commit your phone's unique partition GUID to `arch/arm64/boot/dts/miatoll/board.dts`. Copy `arch/arm64/boot/dts/miatoll/{board.dts,soc.dtsi}` into an external directory `$LOCAL_DEVICES/miatoll/`, add your `storage { }` block (with `write-first = <2097152>` for `var_store` at 8 GiB, past the 5.6 GiB system image), and export `DARWIN_DEVICES=$LOCAL_DEVICES`. `tools/boards.py` gives `DARWIN_DEVICES` precedence over built-in board files.

### 3. Build `ath10k.o`, XNU 12377 (`ios18`), and `loader.efi`

```bash
export XNU_CLANG_DIR=/usr/bin
export THEOS=$HOME/theos
export DARWIN_DEVICES=/path/to/local/devices

# Wi-Fi driver (WCN3990)
JOBS=1 bash kernel/lx/build-ath10k.sh

# XNU kernel with Skywalk v18 + ath10k.o
KCONFIG_FRAGMENTS="darwin ios18" JOBS=1 bash kernel/build.sh -j1

# UEFI loader (use genuine LLVM 18.1.8)
PATH="/path/to/llvm18/bin:$PATH" \
  BOARD=miatoll IDENTITY="$IOS/DeviceTree.bin" \
  bash arch/arm64/boot/build.sh
```

### 4. Build Userland, Arcturus Engine (`A618=1`), OpenGL ES, and Images

```bash
export IOS=/path/to/work/ipados18
export DARWIN_ARCH=arm64

# 1. Core userland dylibs + SpringBoard/battery 22H390 hooks + DarwinAudio
bash darwin/userland/inj26.sh

# 2. Arcturus Engine Metal (Adreno 618, plain arm64)
A618=1 JOBS=1 bash darwin/userland/arcturus.sh

# 3. Optional OpenGL ES 3.2 fallback (Mesa 25.0.7 FD618 + ca18_hook.c 22H390)
#    (requires Mesa 25.0.7 + Bergamota reference patches; see graphics/adreno618/mesa.sh)
# DARWIN_ARCH=arm64 JOBS=1 bash graphics/adreno618/mesa.sh
# DARWIN_ARCH=arm64 bash graphics/adreno618/shim18.sh

# 4. Small ramdisk (root26-darwin.apfs) + 4 MB flashboot.apfs
#    (IMPORTANT: unset JOBS so it does not override root26-darwin.sh's launchd list)
env -u JOBS BOARD=miatoll SETUP=0 APFS_JOBS=1 bash darwin/userland/root26-darwin.sh

# 5. Full --metal + MODEM_FW system image (~5.6 GiB) for UFS partition "darwin"
LAUNCHDAEMONS="$IOS/jobs26" WALLPAPER=blue MODEM_FW="$MODEM_FW" APFS_JOBS=1 \
  python3 darwin/tools/mkimage26.py --metal "$IOS/system18-ipad7-flash.apfs"
```

### 5. Flash to UFS `darwin` and Boot

After carving a 24 GiB GPT partition named `darwin` at the end of `/dev/block/sda` (e.g. `/dev/block/sda19` in recovery) and writing `system18-ipad7-flash.apfs` to it (verify full SHA-256!), boot from fastboot:

```bash
export BENCH_HOME=fastboot

./bench enter
./bench ramdisk "$IOS/flashboot.apfs"

# Arcturus Engine Metal + UFS + Wi-Fi + all peripherals
BENCH_SECS=180 BENCH_CMDLINE="ufs=2 root_apfs=ufs_darwin ufs_write=1 var_store=1 var_save_secs=90 \
  a618=8 metal=1 gl=0 ft8756=1 backlight=2 qg=1 charge=1 aw8624=5 torch=3 \
  adsp=1 adsp_after=15 sound=4 modem=1 modem_after=45 wifi=1 if_attach_nx=3 \
  launchd_unsecure_cache=1 island=0 ipc_opted_out=1 cpus=8 bootcpu=7 cpufreq=1 buttons=1" \
  ./bench run

./bench screenshot ../logs/screen.png
```

> **Note:** Always start a fresh `xnuloader` session (`./bench enter` from fastboot) for each kernel run on `miatoll`; running a second kernel inside an already-used loader session hangs at early boot.
