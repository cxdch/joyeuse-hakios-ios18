# miatoll: Redmi Note 9S / 9 Pro / 9 Pro Max / Note 10 Lite, POCO M2 Pro (SM7125)

**Started on a phone on 22 December 2026** (Redmi Note 9 Pro, `joyeuse`, from RAM with `fastboot boot`): the loader, the
kernel on one core with its timer on interrupt 19, the temperature sensors, and the way back to the loader. Not tried yet:
more cores, the keys, the clocks, the storage. The iOS 16.5 port that does run on this phone is the branch `hakios`
of this fork with [hakios-sm7125](https://github.com/qdizax-w/hakios-sm7125); the addresses below that are not in the
device tree are from it.

| | |
| --- | --- |
| Described, with a driver in this kernel | cores and their clocks (OSM), interrupt controller, virtual timer on interrupt 19, PMIC arbiter, power and volume keys, RTC, temperature sensors, UFS controller, the firmware's framebuffer |
| Not described on purpose | the pins: this SoC has them in separate tiles, the drivers take one address |
| Needs a driver carried over from `hakios` | touch (FT8756, NT36675), backlight (PM6150L WLED), battery (PM6150), speaker (TAS2562), vibration (AW8624), torch (PM6150L), Wi-Fi (WCN3990 on ath10k), GPU (Adreno 618) |

The kernel never writes the storage: `board.dts` names no `storage { }`. The loader does, whatever `bench` says of itself: its
log goes raw into the partition `logdump`, unless it is built with `-DLOADER_LOG_IN_RAM`, as here. The payload is at `0xB0000000` in this phone's UEFI, so
the loader is built with `LOADER_CFLAGS="-DPAYLOAD_BASE=0xB0000000ULL -DLOADER_LOG_IN_RAM" arch/arm64/boot/build.sh`, as
`.github/workflows/miatoll.yml` does.

## iOS 18

Seen in QEMU (Cortex-A76, which has no pointer authentication either) on 22 December 2026, with this kernel and the restore
ramdisk of iOS 18.7.8 (22H352, iPhone XR), made into a root by `darwin/tools/ramdisk-root.py`:

- its dyld and libSystem run its programs: `/bin/expr 6 * 7` says 42;
- its launchd, as the first process, goes through its boot tasks and starts services. The ramdisk's `driverkitd` then
  ends the run ("environment where driverkitd is unavailable"): this kernel has no DriverKit.

On the phone the same day, from RAM: that launchd (without the ramdisk's restore, imaging and DriverKit services) and
three jobs of its: `expr` says 42, `cat` the version file (18.7.8, 22H352), `mount` the root. No panic in 60 seconds.

Not tried: the full system (SpringBoard), which needs the 7 GB system image, and libraries of `darwin/userland` made for
22H352 (they know 26.x and 27.x). 