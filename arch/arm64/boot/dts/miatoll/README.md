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
| Carried over from `hakios`, started with an argument, not yet seen with this kernel | touch (`ft8756=1` Huaxing panel, `nt36675=1` Tianma), backlight (`backlight=2`, the PM6150L's WLED), battery (`qg=1 charge=1`), torch (`torch=3`), vibration (`aw8624=N`; a joyeuse's Android has `qti-haptics` instead: look first, `aw8624=1`). `firmware/miatoll/fw/` has their files |
| Still to be carried over | speaker (TAS2562, with the audio DSP), USB network, Wi-Fi (WCN3990 on ath10k), GPU (Adreno 618) |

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

The whole system followed the same night (22H352's rootfs and cryptexes through `darwin/tools/mkimage26.py --prune`, 3.1 GB, in
RAM): the home screen, drawn by the processor, with `launchd_unsecure_cache=1 island=0 ipc_opted_out=1 cpus=8 cpufreq=1`.
