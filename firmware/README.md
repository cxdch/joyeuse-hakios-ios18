# firmware/

What belongs to one phone and is never published: its own files, kept here, by the phone's package name, for the tools
that look for them. Git ignores everything in this directory but this file and its translation (`.gitignore`), and
`tools/check-publishable.sh` and `tools/image.py publish` hold that line too.

```
firmware/NAME/
  uefi/SILICIUM_UEFI.fd     the phone's UEFI, built for it (Mu-Silicium: Build/<board>Pkg/RELEASE_CLANGPDB/FV/)
  uefi/BootShim.bin         the shim that starts it, built for the same memory map (its header says where the UEFI goes)
  uefi/device-tree.dtb      the phone's device tree, as its UEFI port has it
  fw/                       the phone's own hardware firmware blobs (GPU, touch, haptic, ADSP, optional Wi-Fi network file)
                            packed into the small image by darwin/userland/root26-darwin.sh
  wifi-mac                  the radio's own address, one line (./bench gives it to a run with wifi=)
  identity.bin              which iPhone/iPad Darwin is told it is, made from your IPSW (mkidentity.py --blob); ./bench sends
                            it with each run (BENCH_IDENTITY names another)
```

| Who reads it | What |
| --- | --- |
| `arch/arm64/boot/mkboot.py`, `./bench enter` | `uefi/`: the boot image `fastboot boot` takes, the loader in it (Documentation/porting.md, steps 2 and 3) |
| `tools/image.py build` | `uefi/`: an image's `boot.img` (Documentation/images.md); without it, the payload alone |
| `darwin/userland/root26-darwin.sh` | `fw/`: GPU, touch, haptic, and ADSP firmware blobs packed into `/darwin/fw/` of the small image |
| `./bench run` | `wifi-mac`, `identity.bin` |

For the earlier first-generation image builder (`userland/userland/build.sh`), firmware blobs are read from `userland/fw-*/` (`userland/README.md`).
