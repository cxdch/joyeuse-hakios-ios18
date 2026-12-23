# miatoll: Redmi Note 9S / 9 Pro / 9 Pro Max / Note 10 Lite, POCO M2 Pro (SM7125)

Device package for the Qualcomm SM7125 (`miatoll`) family, verified on **Xiaomi Redmi Note 9 Pro (`joyeuse`, 6 GB RAM, 128 GB UFS)**.

For the complete **iPadOS 18.7.12 (`22H390`, `iPad7,11`, plain `arm64`) + Arcturus Engine Metal + UFS** build and boot guide, see [Documentation/joyeuse-ipados18.md](../../../../../Documentation/joyeuse-ipados18.md).

## Hardware Support

| Category | Status |
| --- | --- |
| **Board/SoC data drivers** | All 8 cores (6× A55 + 2× A76) and OSM clocks (`cpufreq=1`), GICv3, virtual timer PPI 19, SPMI arbiter, PM6150/PM6150L power & volume keys (`buttons=1`), RTC, TSENS thermal sensors, UFS controller (`ufs=2`, `ufs_write=1`), UEFI framebuffer (`0x9C000000`, `1080x2400`). |
| **Not in `soc.dtsi` on purpose** | `pins { }`: SM7125 splits TLMM GPIOs across separate tiles (west `0x03500000`, north `0x03900000`, south `0x03d00000`), whereas the generic pin helper takes a single base. |
| **SM7125 carryover drivers** | Touch (`ft8756=1` Huaxing panel, `nt36675=1` Tianma), backlight (`backlight=2`, PM6150L WLED), battery & charger watchdog (`qg=1 charge=1`), torch (`torch=3`), haptics (`aw8624=5`), audio DSP & TAS2562 speaker (`adsp=1 adsp_after=15 sound=4`), WCN3990 Wi-Fi via `ath10k.o` (`modem=1 modem_after=45 wifi=1 if_attach_nx=3`), Adreno 618 GPU (`a618=8`). Vendor blobs live in gitignored `firmware/miatoll/fw/`. |
| **Not yet verified / open** | USB CDC-ECM networking, WCN3990 Bluetooth (`bt=2`), camera, Adreno 618 GMEM binning (`metal_gmem=1`), GPU hang recovery. |

## Loader & Storage Safety

- `arch/arm64/boot/dts/miatoll/board.dts` intentionally omits `storage { }` so nothing is ever written to flash by default.
- To enable UFS writes (`ufs_write=1 var_store=1`) for your own carved `darwin` partition, copy `arch/arm64/boot/dts/miatoll/{board.dts,soc.dtsi}` into an external directory outside git, add your phone's unique GPT `storage { }` block (with `write-first = <2097152>` for `var_store` at 8 GiB), and export `DARWIN_DEVICES=/path/to/external/devices`. `tools/boards.py` gives `DARWIN_DEVICES` precedence over built-in packages.
- `arch/arm64/boot/dts/miatoll/loader.cflags` sets `-DPAYLOAD_BASE=0xB0000000ULL -DLOADER_LOG_IN_RAM` so the loader keeps its log in RAM instead of writing to `logdump` and leaves ~5.1 GiB contiguous RAM for XNU. Always build the loader with `BOARD=miatoll arch/arm64/boot/build.sh` using **LLVM 18.1.8** (matching Mu-Silicium 3.6's `-flto`).

## Verified OS Builds

### iPadOS 18.7.12 (`22H390`, `iPad7,11`, plain `arm64`) — Primary Target

Verified live on `joyeuse` from the 24 GiB UFS `darwin` partition (5.6 GiB `--metal` APFS system image, 4 MB `flashboot.apfs`):

- **Arcturus Engine Metal (`A618=1`, `a618=8 metal=1 gl=0`):** Full hardware-accelerated iPadOS 18.7.12 home screen (`1620x2160 @2x`), gradient wallpaper, frosted-glass blur on Dock and widgets, real `PM6150 QG` battery % and charging bolt in status bar, ~102 Metal submissions / 5 s, 0 hangs, 0 SMMU faults.
- **OpenGL ES 3.2 fallback (`a618=8`):** Plain `arm64` Mesa 25.0.7 FD618 (`libOSMesa.8.dylib` + `libdarwin-gl.dylib`) with `22H390` `QuartzCore` profile (`106/106` functions resolved).
- **Peripherals & storage:** `ufs=2 root_apfs=ufs_darwin ufs_write=1 var_store=1` (260 MB written & read back cleanly), `WCN3990` Wi-Fi (`en0` `UP RUNNING` + scanning), `FT8756` touch, `PM6150L` WLED backlight, `ADSP` + `TAS2562` speaker, `AW8624` haptics, torch.

### iOS 18.7.8 (`22H352`, `iPhone11,8`, `arm64e` + `pacstrip`)

Verified earlier on `joyeuse` from RAM (3.1 GiB pruned image) with software rendering and Adreno 618 OpenGL ES (`a618=8`), touch, battery, wallpaper gallery, dark/tinted icons, Control Center brightness/torch, Notes, Wi-Fi WPA2 join + Safari, and ADSP/TAS2562 audio.

### Kernel Configuration

iOS/iPadOS 18's `libsystem_kernel` expects Skywalk channel layout version 18 (whereas Darwin 26/27 uses version 19). Always build the kernel with:

```bash
KCONFIG_FRAGMENTS="darwin ios18" bash kernel/build.sh
```
