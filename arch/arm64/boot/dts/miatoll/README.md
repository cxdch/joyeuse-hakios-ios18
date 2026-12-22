# miatoll: Redmi Note 9S / 9 Pro / 9 Pro Max / Note 10 Lite, POCO M2 Pro (SM7125)

**Nothing here has been started on a phone yet.** The iOS 16.5 port that does run on this phone is the branch `hakios`
of this fork with [hakios-sm7125](https://github.com/qdizax-w/hakios-sm7125); the addresses below that are not in the
device tree are from it.

| | |
| --- | --- |
| Described, with a driver in this kernel | cores and their clocks (OSM), interrupt controller, virtual timer on interrupt 19, PMIC arbiter, power and volume keys, RTC, temperature sensors, UFS controller, the firmware's framebuffer |
| Not described on purpose | the pins: this SoC has them in separate tiles, the drivers take one address |
| Needs a driver carried over from `hakios` | touch (FT8756, NT36675), backlight (PM6150L WLED), battery (PM6150), speaker (TAS2562), vibration (AW8624), torch (PM6150L), Wi-Fi (WCN3990 on ath10k), GPU (Adreno 618) |

The storage is never written: `board.dts` names no `storage { }`. The payload is at `0xB0000000` in this phone's UEFI, so
the loader is built with `LOADER_CFLAGS="-DPAYLOAD_BASE=0xB0000000ULL" arch/arm64/boot/build.sh`, as
`.github/workflows/miatoll.yml` does.
