# iPadOS 18.7.12 (`22H390`, `iPad7,11`) on Xiaomi Redmi Note 9 Pro (`joyeuse` / `miatoll`)

Port of **iPadOS 18.7.12 (`22H390`)** from **iPad 7 (`iPad7,11` / `J171AP`, A10 Fusion, plain `arm64` without PAC)** to **Xiaomi Redmi Note 9 Pro (`joyeuse` / `miatoll`, Qualcomm SM7125 Snapdragon 720G, Adreno 618, 6 GB RAM, 128 GB UFS)** on top of HackiOS (`xnu-12377.121.6`).

## Contents

- [Why iPad 7 (`22H390`, plain `arm64`)](#why-ipad-7-22h390-plain-arm64)
- [Verified Hardware Status (`joyeuse`)](#verified-hardware-status-joyeuse)
- [Key Engineering Notes](#key-engineering-notes)
- [Optional iPhone UI Layout (`iPhone11,8` / `22H390`)](#optional-iphone-ui-layout-iphone118--22h390)
- [Reproducible Build Steps (Linux Host)](#reproducible-build-steps-linux-host)
- [Flashing to UFS `darwin` and Booting](#flashing-to-ufs-darwin-and-booting)
- [Troubleshooting & Known Constraints](#troubleshooting--known-constraints)

---

## Why iPad 7 (`22H390`, plain `arm64`)

1. **Zero PAC stripping:** Snapdragon 720G's Cortex-A76/A55 cores (ARMv8.2) lack Pointer Authentication. Using the plain `arm64` iPad 7 IPSW lets `dyld_shared_cache_arm64` and every system Mach-O run unmodified without `pacstrip` or `fips26.py`.
2. **Native Metal shader libraries:** iPadOS 18.7.12 ships `QuartzCore.framework/default.metallib` and system `.metallib` archives with AIR bitcode, enabling hardware-accelerated **Arcturus Engine Metal** on Adreno 618 alongside an OpenGL ES 3.2 fallback.
3. **Untouched UI:** Runs the native iPadOS `1620x2160 @2x` virtual canvas scaled cleanly to `joyeuse`'s `1080x2400` panel without custom UI layout patches.

---

## Verified Hardware Status (`joyeuse`)

All rows below have been verified directly on real `joyeuse` hardware:

| Subsystem | Boot-arg(s) | Verified behavior |
| --- | --- | --- |
| **UEFI & `xnuloader`** | Mu-Silicium 3.6 + `loader.efi` | Built with **LLVM 18.1.8** (`clang` + `lld-link` 18.1.8). `5106 MB` contiguous free RAM (`0xC0000000..0x1FF27D000`), `1080x2400` framebuffer at `0x9C000000`, payload base `0xB0000000` (`arch/arm64/boot/dts/miatoll/loader.cflags`). |
| **XNU 12377 SMP, `cpufreq` & Memory** | `cpus=8 bootcpu=7 cpufreq=1 l3=1 llcc=2 buttons=1` | All 8 cores (`RRRRRRRR`), GICv3, virtual timer PPI 19, OSM CPU scaling up to 1804 / 2323 MHz, SM7125 OSM L3 scaling (`1209 → 1459 MHz`), RPMh DDR bandwidth vote (`ddr-rpmh`, MC0/SH0 max `16383`), SC7180/SM7125 LLCC (`slice 1` 256 KB active, `2 MB` chase `81.36 → 70.97 ns`), Clutch heterogeneous big-core preference (`sched_big`, opt-out `sched_big=0`), power and volume keys. |
| **Display & Scanout** | `MiniIOMobileFramebuffer` (`display-scan`, `fb_flip`, `fb_scanout`) | `1620x2160 @2x` iPad 7 canvas (or `828x1792 @2x` `iPhone11,8` canvas via `BENCH_IDENTITY`, nearly 1:1 aspect ratio) on `1080x2400` Huaxing video-mode panel with **SM7125 DPU 6.2 hardware VSync, atomic page-flipping (`ctl0 = 0x0ae02000`), and QSEED3LITE zero-copy hardware scaling (`sspp_vig0 = 0x0ae05000`)** — zero tearing, **0 underruns**, up to **60 FPS**. |
| **Metal GPU (Arcturus Engine)** | `a618=8 a618_level=6 metal=1 gl=0` | `Adreno 618 (Arcturus Engine 2.0, chip 0x6010800)` built with `A618=1` and Mesa 25.0.7 AIR→NIR→ir3 compiler, running up to factory **750 MHz** (speed bin `0x9f` @ VLVL 384; `610 MHz` on bin `0x82`, `504 MHz` on bin `0x6b`) with `TABLES = 1028u` covering the full 2 GiB GPU IOVA window (`drivers/board/adreno618.c`). Native iOS 17 HEIC wallpapers, frosted-glass blur, shader cache warmup (`312` stages persisted in `var_store`), **System Check v1.11 Metal: 120 PASS / 8 FAIL / 0 CRASH** (up from 54 PASS / 32 FAIL / 1 CRASH; SpriteKit, SceneKit, MPS Matrix/Blur/Histogram/Scale, MSAA, Stencil, Compute, SIMD all passing), **0 hangs, 0 SMMU faults**. |
| **OpenGL ES 3.2 (fallback)** | `a618=8` (without `metal=1`) | Plain `arm64` `libOSMesa.8.dylib` + `libdarwin-gl.dylib` (Mesa 25.0.7 FD618) with `22H390` `QuartzCore` profile in `userland/userland/src/ca18_hook.c` (`106/106` CA functions resolved). |
| **UFS Storage & `var_store`** | `ufs=2 root_apfs=ufs_darwin ufs_write=1 var_store=1` | Boots 5.6 GiB `--metal` APFS system image (`1,466,930` × 4K blocks, 189,803 files) from `/dev/block/sda19` (`darwin`, 24 GiB carved from end of `userdata`) via 4 MB `flashboot.apfs` (~1 s USB upload). Read/write verified (`260 MB`, 63 writes, 0 refused). |
| **Wi-Fi (`WCN3990`)** | `modem=1 modem_after=15 wifi=1 if_attach_nx=3` | `ath10k.o` linked into XNU (`KCONFIG_FRAGMENTS="darwin ios18"`), modem + QRTR WLFW + `en0` `UP RUNNING` + `wifid`/`apple80211` scanning cleanly across 2.4/5 GHz with 0 SMMU faults. |
| **Bluetooth (`WCN3991`)** | `bt=2` (optional `bt_after=N`) | WCN3991 (`ROM 0x302`, `SoC 0x40014320`) on QUP0 SE3 (`0x0088c000`, 3.2 Mbit/s, `crbtfw32.tlv` + `crnv32.bin`, `ldoc10 = 3.3 V`, `SW_CTRL` GPIO 73) running alongside Wi-Fi; early `"bluetooth"` IORegistry publish + `BlueTool` wait avoids early `bluetoothd` exits. Verified in Settings & Control Center: live Classic/LE discovery, pairing, and connection (HUAWEI FreeBuds 5i) with 0 packet drops. |
| **Touch (`FT8756`)** | `ft8756=1` | FocalTech FT8756 (`1080x2400`) firmware loaded and registered in `backboardd` (use `nt36675=1` for Tianma panels). |
| **Backlight (`PM6150L WLED`)** | `backlight=2` | Live brightness slider hooked into `SpringBoard` and `backboardd`. |
| **Audio (`ADSP` + `TAS2562` + `WCD9375`)** | `adsp=1 adsp_after=15 sound=4` | Stereo playback (`FL` top `WCD9375` earpiece via Bolero `RX_MACRO` + SoundWire `swr2`/`swr1` + `RX_CDC_DMA_RX_0` `0xb030`, `FR` bottom `TAS2562` via `TERTIARY_MI2S_RX` `0x1004`, dual-COPP in Q6ADM, automatic mono fallback) boosted to `-3.0 dB` (`sound_below=24`) with low-latency `5 x 10 ms` DSP queue + 10 ms ring jitter cushion (`0` underflows), `500 Hz` earpiece HPF + `-5.0 dBFS` limiter, and `DarwinAudio.driver` HAL latency reporting. |
| **Battery (`PM6150 QG`)** | `qg=1 charge=1` | Real SoC %, voltage, current, and charging bolt displayed in iPadOS status bar via `22H390` `UIDevice` / `_UIBatteryView` hooks (`userland/userland/src/inject_sb.c`). |
| **Haptic & Torch** | `aw8624=5 torch=3` | AW8624 haptic motor (CoreHaptics taps & synchronized ringtone/notification vibrations aligned with speaker output via `kAudioDevicePropertyLatency`, plus snappy standalone UI feedback) and PMIC flashlight (with Control Center toggle). |
| **Cameras (`S5KGW1` + `DW9800` + `OV16A1Q`)** | `cam=5 cam_after=5 metal_procs=cameracaptured` | Back wide `S5KGW1` (4640×3472 RAW10, 3-trio C-PHY, `DW9800` SAC4 autofocus + tap-to-focus) and front `OV16A1Q` (2304×1728 RAW10, 4-lane D-PHY) via SM7125 CamSS (`CSIPHY v1.2.2`, `CSID-lite170`, `IFE-lite170`, SMMU ctx 6, 0 ECC/CRC/SMMU faults), live GPU-rotated `PrimaryCaptureRect` viewfinder, continuous & tap-to-focus AF, and 4:3 HEIC capture (12 MP `4032×3024` back, 7 MP `3088×2316` front). |
| **Passcode & Face ID** | `cam=5 cam_after=5` (automatic via `inject.conf` + `faceunlockd`) | Software device passcode (`libdarwin-passcode.dylib`, PBKDF2-HMAC-SHA512 + `MiniAppleCredentialManager`) and software Face ID (`faceunlockd` Vision CPU faceprint engine on `OV16A1Q` + `libdarwin-faceid.dylib` + `mg_extra` `PearlIDCapability`) with Settings enrolment UI, BFU passcode-after-restart gating, native Lock Screen padlock (`CSProudLockViewController`), and native swipe-up Face ID animation (`SBUIPasscodeBiometricAuthenticationView`). |
| **Dropbear SSH** | `SSH_KEYS=/path/to/ssh` (in `root26-darwin.sh`) | Key-only `dropbear` SSH server + `scp` + `mksh` on port 22 over Wi-Fi (`en0`), keeping host/client keys strictly outside the git repository. |
| **Rootless JB & IPA Installer** | `JB_DIR=/path/to/jb` (in `mkimage26.py`) | Procursus rootless bootstrap (`/var/jb` via `/private/preboot/jb-rw/procursus`) with **Sileo 2.5.1**, **ElleKit 0.4.5**, `ldid`/`unzip`, and native UIKit on-device `.ipa`/`.tipa` installer **DarwinInstaller.app** (plus `/var/jb/usr/bin/ipa-install` CLI). |

---

## Key Engineering Notes

- **Adreno 618 (`a6xx_gen1`) in Arcturus Engine (`A618=1`):**
  - `graphics/arcturus/include/arcturus-engine/a6xx.hpp` provides the Adreno 618 chip table (`0x06010800`, `gpu_id=618`, `kHasLpac=false`, `kHasTexFilterCubic=false`, `kNumCcu=1`, `kNumSpCores=1`, `kFibersPerSp=128*16`, `kInstrCacheSize=64`, `kTileAlignH=32`, and A618 magic registers).
  - Hardware bicubic sampling falls back to linear (`A6XX_TEX_LINEAR`) on `a6xx_gen1` (`graphics/arcturus/src/texture.cpp`).
  - GMEM, hardware binning, and the draw-count GMEM threshold (`hm_gmem_on()`, `hm_binning_on()`, `hm_gmem_draws()`) all default to `0` under `ARCTURUS_ENGINE_A618` in `graphics/arcturus/runtime/ArcturusEngineCA.m`: A618 requires `CP_REG_WRITE` tracking for `RB_RENDER_CNTL` during binning passes, so sysmem rendering avoids SMMU faults (`FAR = 0x3c000`). Override for experiments with `metal_gmem=1`, `metal_gmem_binning=1`, or `metal_gmem_draws=N`.
  - **Arcturus Engine 2.0 & AIR→NIR conformance fixes (System Check v1.11: `54 → 120 PASS`, `32 → 8 FAIL`, `1 → 0 CRASH`):**
    - *AIR→NIR shader compiler (`graphics/arcturus/tools/mesa/air/`):* bitcode `BLOCKINFO` and program-scope constant array handling (`metal.const.array` crash fixed); sub-32-bit `ctz`/`popcount` and extra math/pack/unpack intrinsics (`atanh`, `asinh`, `acosh`, `sinpi`, `cospi`, `hadd`, `rhadd`, `unpack_snorm4x8`); full SIMD-group/quad-group intrinsics (`get_simdgroup_size`, `simd_vote_all`/`any`, `quad_vote_all`/`any`, `quad_shuffle_down`, `thread_index_in_quadgroup`); per-alloca `nir_var_function_temp` lowering (`AIR_PTR_LOCAL`, cutting `metal.perf.arrays` from `2088.65 ms` to `94.00 ms`, `22.2×` faster and `0.9×` vs. constant buffers); and RPO back-edge preservation in `resolve_pointer_phi` so loop-carried pointer PHIs advance properly (`metal.mps` `MatrixMultiplyNN`, `mps.histogram` BGRA).
    - *Core GPU & runtime (`graphics/arcturus/src/`, `graphics/arcturus/runtime/ArcturusEngineCA.m`):* standalone `Stencil8` RB depth programming (`DEPTH6_32` with zero base/pitch, stencil-only default viewport & dummy MRT), 16-bit packed formats (`ABGR4Unorm`/`BGR5A1Unorm`), `zeroMissingUbos` runtime option, `NEAREST` sampler override on all-32-bit-float stages matching Apple GPU `!supports32BitFloatFiltering` semantics (`mps.scale` `bilinear_scale_r_fp32`), and `MTLArgument` subclassing + `vertexArguments`/`fragmentArguments`/`arguments` reflection (`metal.spritekit`, `metal.scenekit`).
    - *Remaining 8 FAILs on `joyeuse` (all non-driver / hardware-profile limits):* `metal.triangle.{offscreen,layer}` (System Check looks up an iOS 16 `AppleMetalGLRenderer` vertex function absent on iPadOS 18), `metal.refused.skip` (expects fragment SSBO at offset 4 to be refused), `metal.simdmatrix` (Apple 32-lane SIMD matrix hardware), `metal.perf.{control,arrays,toon}` (K40 Adreno 650 6-SP timing gates vs. Adreno 618), and `metal.mem.room` (768 MB kernel allocator ceiling without K40 `gpu_umem=1`).
- **Adreno 618 SMMU page-table pool & factory OPP (`drivers/board/adreno618.c`):**
  - `CLIENT_SIZE` spans 2 GiB (`0x80000000..0xFFFFFFFF`), which needs up to 2 L2 + 1024 L3 = 1026 4 KiB page tables. `TABLES` is raised to `1028u` so `a618_gpu_map()` never exhausts page tables during long interactive sessions (previously `512u` hit `512 of 512 tables used` → `ENOMEM` at `0xbfe00000`).
  - Per-bin factory top frequency: speed bin `0x9f` runs up to **750 MHz @ VLVL 384** (`a618_level=6`, matching stock `qcom,gpu-pwrlevels-5`), bin `0x82` up to 610 MHz @ VLVL 320, and bin `0x6b` up to 504 MHz @ VLVL 256.
- **SM7125 DPU 6.2 `display-scan` & QSEED3LITE zero-copy scanout (`arch/arm64/boot/dts/miatoll/`, `drivers/iokit/MiniIOMobileFramebuffer.cpp`):**
  - `miatoll/soc.dtsi` and `miatoll/board.dts` declare SM7125/atoll GCC/DISPCC display clock offsets (`0x0b00c`, `0x3000`, `0x2080`, `0x2004`, `0x200c`), `intf1 = 0x0ae6b800`, `scanout-pipe = 0x0ae05000` (`sspp_vig0` with `qseedv3lite` at `+0xa00`), `ctl0 = 0x0ae02000` (DPU 6.2 active-config control path), `"display-scan"`, and `flip-region = 0x1700000` (`cont_splash_region@9c000000`).
  - `MiniIOMobileFramebuffer.cpp` adapts DPU 5/6 interface indexing (`(intfOff - 0x6b000) >> 11`) and underrun checks (`MDP_SSPP_TOP0_INTR` at `mdp_top + 0x014/0x018`, bit `24 + 2 * intf`), eliminating both horizontal tearing and the ~10–13 ms/frame CPU software scaling bottleneck.
- **iOS 18 `MiniIOSurface` ABI & 100% zero-copy scanout (`drivers/iokit/MiniIOSurface.cpp`, `drivers/iokit/BoardGPU.cpp`):**
  - `extendedPixels[4]` follows Apple's `IOSurfaceClientGetExtendedPixelsOfPlane` field order `[right, bottom, left, top]` and accounts for extended padding in default plane `bytesPerRow`/`size`, fixing `videocodecd` `OOB destination` failures on non-512-aligned HEIC wallpaper tiles (`154x120`, `500x500`, `920x504`).
  - `methodSetBulkAttachments` / `trapRemoveBulkAttachments` / `kSurfaceMethodSetYCbCrMatrix` detect the client's bulk-attachment layout from `SetBulkAttachments` size, supporting iOS 18 (`0x90`-byte request, `0x74` bytes at `shared + 0x30`, `YCbCrMatrix` at `shared + 0x6a`) alongside iOS 26/27 (`0xa0` bytes at `shared + 0x34`) and iOS 16.5 (`0x88` bytes at `shared + 0x30`).
  - `MiniIOSurfaceCreateSimple()` requests `"PurpleGfxMem"` so `IOMobileFramebuffer::defaultSurface()` (`surface 2`) also receives a contiguous `lowdma` scanout slot, bringing hardware QSEED3LITE zero-copy scanout from 50% to 100% of frames.
  - `BoardGPU.cpp` atomically increments `MiniIOSurface::shared()->seed` on GPU-write submissions (`MSM_SUBMIT_BO_WRITE`) while `MiniIOSurface::cpuSeed` tracks CPU-only writes separately for cache flush/snapshot bookkeeping, ensuring `backboardd`'s `CAImageQueue` compositor observes every GPU-rendered `cameracaptured` preview surface update in real time.
- **SM7125 CamSS cameras & iOS 18 `N841` `CMCapture` integration (`drivers/board/miatoll_camera.c`, `components/camera/src/{camera_device.c,inject_capture.c}`, `components/camera/tools/{camsensor.py,camtuning.py}`, `graphics/arcturus/src/{compiler.cpp,compute.cpp}`):**
  - `miatoll_camera.c` drives SM7125 CamSS (`CSIPHY v1.2.2`, `CSID-lite170`, `IFE-lite170`, SMMU streams `0x820`/`0x840`/`0x860` disjoint from MDSS `0x800`/`0x801`, PM6150L SPMI camera LDO GPIOs, CamCC PLL0/PLL3, CCI bit-banged I2C) for both rear `S5KGW1` (`4640×3472`, 3-trio C-PHY, `upside_down=1`) + `DW9800` actuator (`0x0c`, SAC4 `0x06=0x80`, `0x07=0x6a`, start `0xb4`) and front `OV16A1Q` (`2304×1728`, 4-lane D-PHY, `upside_down=1`), with converted vendor register/tuning blobs in gitignored `firmware/miatoll/fw/camera-*.{tab,isp}`.
  - `graphics/arcturus` serializes `hasGridConstants` in the kernel disk cache (bumping `kKernelCacheMagic` to `"HMCI"`) and detects nullable compute SSBOs via NIR walk, preventing `VTMTSComputeFunction` / `lanczos` shader refusals after `cameracaptured` restarts.
  - `inject_capture.c` patches iOS 18 `FigCaptureSourceBackings` (`StillImageNoiseReductionAndFusionScheme` clamped to `2` / GNR, ANE depth/segmentation keys stripped) and replaces `BWPreviewStitcherNode`'s Core Image pass with a single zero-copy GPU `VTPixelRotationSessionRotateSubImage` call (~4 ms/frame) honoring `PrimaryCaptureRect` (`828×1104` at `primaryCaptureRectCenterX` for 4:3, plus 16:9 / 1:1) and `FinalCropRect` zoom crops.
  - `camera_device.c` (`DARWIN_IOS18_N841`) exposes `N841` 4:3 `Photo` formats (`4032×3024` back, `3088×2316` front), unions multi-rect `AutoFocusModeMatrix` `AFWindowParams` with `upside_down` coordinate inversion, performs full-range `DW9800` `AF_SWEEP` (`32..864`) + fine search, and reports live `AFStatus` (`2`/`4`), `AFStable`, `AFLocked`, `CurrentFocusPosition`, `LogicalFocusLensPosition`, and `FocusNowCommandID` so repeated tap-to-focus requests complete cleanly.
- **Software Passcode & Face ID with native Lock Screen UI (`drivers/iokit/MiniAppleCredentialManager.cpp`, `components/passcode/passcode.m`, `components/faceid/{faceid.m,faceunlockd.m}`, `darwin/userland/mg_extra.c`, `darwin/tools/select-system.py`):**
  - `MiniAppleCredentialManager.cpp` provides an `AppleCredentialManager` IOKit stand-in (`CONFIG_IOKIT_CREDENTIAL_MANAGER=y`) so `LAContext` / Settings passcode flows succeed without a Secure Enclave.
  - `passcode.m` implements software `SBFMobileKeyBag` + `ManagedConfiguration` + iOS 18 `PreferencesUI` (`PSUIPasscodeLockController` / `LAPSPasscodeType` / `SBFSecureDisplayCoordinator -setSecureMode:postNotification:`) and iOS 26/27 `PasscodeAndBiometricsSettings` hooks, storing salted PBKDF2-HMAC-SHA512 hashes in `com.darwin.passcode.plist` (`0600`), refusing wipe/permanent lockout, supporting `nopin=1` escape, and exposing `EnablePasscodeBioUnlock()` (extended keybag state `BIO_UNLOCKED = 7` so `SBUIBiometricResource` emits native `SBUIBiometricEventBioUnlocked = 4`).
  - `faceunlockd.m` (`com.darwin.faceunlockd`) captures upright `512×384` frames from the front `OV16A1Q` via `/dev/darwin-camera` only during active `SCAN <ms> [FACES]` / `ENROLL` requests from `SpringBoard` or `Preferences` (checked via `LOCAL_PEERPID`), computes 128-float Vision CPU faceprints (`VNCreateFaceprintRequest` revision `3737841667`, models included by `select-system.py`), and emits `FACE 1`/`FACE 0` presence updates before `MATCH`/`NOMATCH`/`NOFACE`. `miatoll_camera.c` skips redundant stream resets when the requested sensor/mode is already streaming concurrently.
  - `faceid.m` + `mg_extra` (`PearlIDCapability`) hook `BiometricKit` (`BKDevicePearl` / `BKDeviceManager` / `BKDevice` with `DarwinFacePearlStandIn`, `DarwinFaceMatchOperation`, `DarwinFacePresenceOperation`, and `DarwinFaceEnrollOperation`) in both `SpringBoard` and `Preferences`. In `SpringBoard`, reporting real `BKLockoutState` (`1` unlocked, `2` passcode-required-after-restart before first unlock) and syncing `_SBUIBiometricKitInterface` with the Settings unlock toggle drives the native Lock Screen padlock (`CSProudLockViewController`), face-in-view tracking (`Event 13`), swipe-up Face ID interstitial animation (`SBUIPasscodeBiometricAuthenticationView`), match-failure shake/PIN fallback (`Event 10`/`15`), and native bio-unlock (`Event 4`).
- **WCN3991 Bluetooth alongside Wi-Fi (`drivers/board/bt_wcn6750.c`, `drivers/board/wifi.c`, `darwin/userland/inject_bluetool.c`):**
  - On `miatoll`, WCN3990/WCN3991 shares `ldoc1`, `ldoc2`, `ldoc10` (`3300 mV`), and `rfclka2` with the modem/Wi-Fi subsystem. `bt_thread()` automatically waits for `darwin_wifi_miatoll_ready()` (+1 s; override via `bt_after=N`) so the modem cold-boots WCN3990 cleanly first without breaking Wi-Fi RF scans, while publishing the `"bluetooth"` IORegistry service up front (`board_bt_publish()`) so `bluetoothd` never exits `"No bluetooth on this device"` during early boot and instead waits cleanly in `BlueTool` (`kern.darwin.bt_state == 1`, up to 90 s).
  - `power_pulse()` performs Linux `msm_geni_serial.c` two-step `SE_UART_MANUAL_RFR`, waits for wire drain, and re-enables flow control + `uart_restart_rx()` (`RFR = 0`) *before* the 100 ms controller boot wait so the WCN3991 ROM can answer `EDL_PATCH_GETVER` (`ROM 0x302`, `SoC 0x40014320`).
  - `firmware()` passes `BT_QCA_NVM_SPEED_THIRD` only for WCN3990 (`digits < 0x30`, `crnv21.bin`) and uses byte offset 1 for WCN3991 (`crnv32.bin`), matching Linux `btqca.c`.
- **Audio / Taptic Engine latency synchronization (`drivers/board/sound.c`, `drivers/board/miatoll_speaker.c`, `drivers/board/miatoll_haptic.c`, `drivers/board/audio.c`, `components/audio/audio_plugin.c`):**
  - On `miatoll`, `sound.c` uses a `5 x 480`-frame (`50 ms`) ADSP queue instead of `8 x 960` (`160 ms`), and `miatoll_speaker.c` keeps `TAS_PAGE = 2` selected across its fade ramp while skipping the inaudible `-110..-60 dB` tail, cutting `TAS2562` wake-up from ~59 ms to ~23 ms with 0 ADSP underflows.
  - `miatoll_haptic.c` trims tap trigger latency (`SETTLE_US = 5 ms`, combined `AW_SYSCTRL` write, `AW_WAVSEQ2` initialized once, `2 ms` active poll) and reports its effective actuator latency (`31 ms`, `1488` frames) alongside `sound.c`'s speaker pipeline latency (`45 ms`, `2160` frames; override via `sound_latency_ms=MS`) through `DARWIN_AUDIO_GET_LATENCY` on `/dev/darwin-audio`.
  - `DarwinAudio.driver` exposes both latencies via `kAudioDevicePropertyLatency` (output/global scope, notifying CoreAudio via `PropertiesChanged` once the ADSP comes up) so `VirtualAudio.plugin` and `AudioToolbox`'s `MultiOutputHapticSynth` delay synchronized ringtone/notification haptics to match acoustic speaker exit while keeping standalone UI haptics instant.
- **Stereo audio (`WCD9375` top earpiece + `TAS2562` bottom speaker) and volume boost (`drivers/board/miatoll_earpiece.c`, `drivers/board/miatoll_speaker.c`, `drivers/board/sound.c`):**
  - On `miatoll`, `sound.c` defaults to `sound_below=24` (`-3.0 dB` under Android's level, +27 dB louder than the generic `-30.0 dB` fallback) with a 1-period (`10 ms`) ring jitter cushion and 32-frame declick fade-out to prevent CoreAudio callback jitter crackles, while keeping the `TAS2562` at its stock `16.5 dB` analog gain and relying on `board/guard.c` (200 Hz high-pass filter, 0.2 s/3 s/60 s RMS thermal limits, and `-3 dB` peak limiter) to protect both transducers.
  - `miatoll_earpiece.c` brings up the `WCD9375` codec (`ldoa10`/`ldoa15` via RPMh, `LPASS_HW_MACRO`/`LPASS_HW_DCODEC` + `0x30c`/`0x30d` AFE clocks, `gpio58` reset, LPI pins `0,1,2,14,3,4,5`, Bolero VA/TX/RX macros, SoundWire `swr2` control + `swr1` RX datapath, `CLS_H_HIFI` Class-H + `RDAC3` + `EAR PA`), and `sound.c` routes ASM session 1 simultaneously to `TERTIARY_MI2S_RX` (`0x1004`, right channel `FR` on `TAS2562`) and `RX_CDC_DMA_RX_0` (`0xb030`, left channel `FL` on `WCD9375` earpiece, with a dedicated 500 Hz HPF and Bolero-matched `-5.0 dBFS` smooth peak limiter on `FL` to prevent bass buzz and EAR PA clipping). Any earpiece error falls back cleanly to mono `(L+R)/2` downmix on the bottom `TAS2562`. Configurable via `earpiece=0|1`, `earpiece_gain=0..16` (default `0` = `+6.0 dB`), `earpiece_boost=N` (default `72` = `+9.0 dB`), `earpiece_trim=N`, and `sound_below=N`.
- **Rootless Jailbreak (`Sileo` + `ElleKit`) and on-device `.ipa`/`.tipa` installer (`components/tweaks/installer/`, `components/tweaks/tools/mk-jb.sh`, `darwin/tools/mkimage26.py`, `darwin/userland/inj26.sh`, `darwin/userland/root26-darwin.sh`, `init/init.c`):**
  - `mk-jb.sh` re-signs `Sileo`, `giveMeRoot` (`4755`), `libellekit.dylib`, and `TweakLoader.dylib` with `CS_ADHOC` (preserving entitlements so HackiOS's AMFI stand-in grants `CS_PLATFORM_BINARY` on iOS 18), preinstalls `ldid`, `libplist3`, and `unzip`, and runs `/Applications/DarwinInstaller.app/installhelper restore` from `/var/jb/prep.sh`.
  - `root26-darwin.sh` creates `/jb-rw` in `flashboot.apfs` and `init/init.c` mounts the writable `/var/jb` graft onto `/private/preboot/jb-rw/procursus` even on UFS flash-booted images where `/var/jb` comes from `/flash/var/jb`.
  - `DarwinInstaller.app` + setuid-root `installhelper` (built in `inj26.sh`, bundled by `mkimage26.py`, also symlinked as `/var/jb/usr/bin/ipa-install`) installs `.ipa`/`.tipa` archives directly on device via UIKit document picker or Files share sheet, ad-hoc re-signing binaries/frameworks/extensions with `ldid` and registering them in `LaunchServices`.
- **`var_store` write offset (`write-first = <2097152>`):**
  - `init/var_store.c` writes `/private/var` starting at `STORE_AT = 8589934592` (8 GiB = 4K block `2097152`), safely past the ~5.7 GiB system image (`0..1,484,482`).
  - Setting `write-first = <2097152>` in your external `DARWIN_DEVICES` `board.dts` permits `var_store=1` writes while keeping the system volume strictly read-only. Passing `var_save_ms=60000` gives `/darwin/bin/var_store watch` enough time on graceful `./bench stop` to save the initial ~260 MB snapshot (default `20000` ms is too tight).
- **SM7125 memory, cache & heterogeneous scheduling (`arch/arm64/boot/dts/miatoll/board.dts`, `drivers/board/cpufreq.c`, `kernel/patches/0004-mach.patch`):**
  - Enabling `"ddr-rpmh"` in `miatoll/board.dts` votes maximum DDR bandwidth (`16383`) on MC0 (`0x50000`) and SH0 (`0x5003c`).
  - `drivers/board/cpufreq.c` adds SM7125 OSM L3 support (`L3_OSM_ATOLL = 0x18321000`, `1209 → 1459 MHz` with `l3=1`, safe OSM probe that avoids XPU holes) and the SC7180/SM7125 LLCC v1.1 slice table (`llcc_slices_sc7180`: `CPUSS` 256 KB slice 1, `GPUHTW` 128 KB slice 11, `GPU` 128 KB slice 12, `bonus_ways = 0xf`), cutting 2 MB random pointer-chase latency from `81.36 ns` to `70.97 ns` (-12.8%) under `llcc=2`.
  - `kernel/patches/0004-mach.patch` + `sched_big_core_mask` (`sched_big=0` opt-out) steers interactive/UI threads (`MAX(base_pri, sched_pri) >= BASEPRI_USER_INITIATED`) onto the 2× Cortex-A76 big cores even after Clutch timeshare decay while keeping `<= BASEPRI_UTILITY` background work on the 5× Cortex-A55 small cores.
- **iPadOS 18 userland & UI pacing (`darwin/userland/root26-darwin.sh`, `init/init.c`, `userland/userland/src/inject_sb.c`, `components/wallpaper/inject_wallpaper.m`):**
  - `com.apple.dmd` is included in `ALLOW` in `root26-darwin.sh` so iPadOS 18's `appprotectiond`, `linkd`, `chronod`, and `BackgroundShortcutRunner` do not spin >150% CPU querying DeviceManagement; `init/init.c` also supports bind-mounting `/darwin/xpc` onto `/System/Library/xpc` when `/darwin/xpc/launchd.plist` is present in the RAM boot image.
  - `inject_sb.c` recognizes iPadOS 18's Swift `UIKit.InProcessAnimationManager` for full-rate display links, caches `AnimationKit` caller PCs to avoid repeated `dladdr()` walks, installs surviving iPadOS 18 `home_screen_pages()` hooks, avoids allocations in `sb_add_modifier()`, short-circuits `battery_power_source()` before `sysctl_int()`, skips redundant `-[STUIStatusBar reinitializeStatusBar]` visual-provider rebuilds (`sb_status_reinit=1` opt-out), and paces `-[PBUIPosterWallpaperViewController setUnlockProgress:]` with a 12 ms leading-edge + trailing-timer window (`sb_poster_pace=0` opt-out) so Cover Sheet drags and spring animations do not flood poster extensions with 2–4 ms (up to 350 Hz) XPC bursts while keeping endpoints immediate.
  - `inject_wallpaper.m` upgrades 0-rate layered CAML `CALayer` animations to `80..120` Hz (`wallpaper_anim_max=0` opt-out), removes sub-60 `CADisplayLink` caps (`dl_max=0` opt-out), scans the `MH_EXECUTE` image for `PRRenderingDelegate` classes, accelerates `CollectionsPoster` Cover Sheet `unlockProgress` updates with a bit-exact `CA_interpolateValue:byFraction:` / `setValue:forKeyPath:` scalar fast-path (`~0.5–1.5 ms` vs. `10–17 ms` SwiftUI rebuilds) plus explicit `[CATransaction flush]` and 10 ms leading-edge + trailing-timer pacing (`poster_fast=0` opt-out), and dynamically scales `MercuryPosterExtension`'s `CAMetalLayer` to a 400k-pixel budget (`414×896` = `1.0x` on `iPhone11,8`, cutting Adreno 618 sysmem GPU time from `27–38 ms` to `8.3–11 ms` for locked 60 FPS) during Cover Sheet motion while restoring native `2.0x` Retina resolution synchronously on `CADisplayLink` pause / endpoint settle (`wallpaper_metal_scale=0` opt-out).
  - Optional Frida server autostart: `root26-darwin.sh` installs `/darwin/bin/frida-start` (launched from `rc.jobs`), which restores symlinks from `/private/var/frida/{frida-server,frida-agent.dylib}` (persisted across reboots via `var_store=1`, opt-out via `/private/var/frida/disable`) and starts `frida-server -l 0.0.0.0:27042` whenever staged; `components/tweaks/tools/mk-jb.sh` also accepts `FRIDA=1` to preinstall thinned plain `arm64`, ad-hoc signed `frida-server` and `frida-agent.dylib` into `/var/jb`.
  - System-service QOL fixes (ported from `melvincarroz/ios-hyper` / `NX789J` and adapted for iPadOS 18.7.12):
    - *AirPlay (`components/airplay/inject_airplay.c`):* stages `AirPlayHalogen.driver` in `/darwin/lib/` and redirects `AirPlaySender.framework`'s HAL path when absent from the system image.
    - *Storage (`components/storage/{space_idle.m,storage_page.m}`):* keeps `spaceattributiond` idling instead of crash-looping every 10 s and measures installed app/group containers in Settings (`SAAppSizer` / `SAVolumeSizer`, supporting both iOS 18 `updateAppSet:withAppSize:` and iOS 26/27 `updateBundleIDs:withAppSize:`, plus combined APFS `/` + `ramfs` `/private/var` capacity reporting).
    - *Spotlight (`components/spotlight/inject_spotlight.m`):* spoofs `NSURLFileProtectionNone` to class C in `spotlightknowledged*` and sets `com.apple.SpotlightKnowledge` `PipelineCompletenessOverride = "complete"`.
    - *Wi-Fi (`components/wifi/inject_wifid.c`):* unblocks `wifid`'s synchronous `PKPassLibrary -passesOfType:` query to `passd`, filters blank `(null, null)` associated networks, and overrides `AlreadyAssoc` (error 37) on both iOS 18 (`-__calloutToAllowAutoJoinWithTrigger:error:`) and iOS 26/27 (`-__calloutToAllowAutoJoinWithTrigger:error:reason:`) when `en0` reports `ENXIO`.
    - *Device Name (`components/name/{inject_name.c,inject_name_settings.c}`, `userland/userland/src/net_test.m`):* prevents `lockdownd` from resetting the owner's device name on early boot and adds a 2 s `SetDeviceName` timeout with `/darwin/bin/net_test namewatch` fallback in Settings.
    - *Screen Time (`components/screentime/inject_screentime.m`):* unblocks `UsageTrackingAgent`'s `IDSDaemonController` deadlock and `ContextKit` Code=7 errors, disables `ScreenTimeAgent`'s `DMFConnection` reconnect storm when `com.apple.dmd` is absent, and loads `com.apple.ScreenTimeAgent` via `/darwin/bin/load-daemons` (`ENABLE_SCREENTIME=0` to disable).
    - *Powerlog & Battery Health (`components/power/{inject_powerlog.m,battery_health.m}`):* curates `PerfPowerServices`/`powerlogHelperd` to battery/usage `PLOperator` subclasses with a 3 × 10 s @ 85% CPU watchdog (pass `exec_deny=` in `BENCH_CMDLINE` to let `PerfPowerServices` run; `ENABLE_POWERLOG=0` to disable), and feeds real `PM6150 QG` `IOPMPowerSource` capacity (`5020 mAh` design) into Settings > Battery & Battery Health with an automatic fallback graph when `PerfPowerServices` is unavailable.
- **Plain `arm64` userland auto-detection:**
  - `darwin/userland/env.sh` automatically selects `DARWIN_ARCH=arm64` when `$IOS/dyld/dyld_shared_cache_arm64` exists without `dyld_shared_cache_arm64e`, skipping `pacstrip` in `pac_strip()`, `darwin/tools/mkimage26.py`, and `darwin/tools/ramdisk-root.py`.
  - `arch/arm64/boot/mkidentity.py` resolves iPad 7's zero `artwork-device-subtype` (`1620x2160 @2x`) and tolerates the absence of `/product/haptics`.

---

## Optional iPhone UI Layout (`iPhone11,8` / `22H390`)

iPadOS 18.7.12 (`22H390`) shares the full iOS 18 iPhone UI engine (`SpringBoard`, `UIKitCore`, `ControlCenterUI`, `CoverSheet`) inside its plain `arm64` `dyld_shared_cache_arm64`. Using a matching `iPhone11,8_18.7.12_22H390_Restore.ipsw` (iPhone XR, `N841AP`, `828x1792 @2x` / `414x896` pt):

1. **Identity blob (`BENCH_IDENTITY`):** Build a payload identity blob from `Firmware/all_flash/DeviceTree.n841ap.im4p` using `arch/arm64/boot/mkidentity.py --arm64 --no-watch --no-gps`. `--arm64` patches `app-macho-architecture` from `arm64e` to `arm64`; `--no-watch` and `--no-gps` strip `/product/watch-companion` and `/product/gps-capable` so `donotdisturbd`, `PosterBoard`, `locationd`, and `timed` do not deadlock inside `NanoRegistry` waiting for a `nanoregistryd` daemon absent from `iPad7,11` `22H390` (which previously froze the Control Center Focus widget and prevented `PosterBoard` from creating default wallpapers). This switches `MobileGestalt` to `DeviceClass = iPhone`, `828x1792 @2x` (2.36× fewer pixels than `1620x2160` and nearly 1:1 aspect ratio on `1080x2400`), enables `/product/haptics` (`closed-loop`) for CoreHaptics on `aw8624=5`, and enables `/product/camera/flash` for Control Center Flashlight on `torch=3`. Pass `poster_collections=1` in `BENCH_CMDLINE` so `PosterBoard` uses the native iOS 17 (`7565`) `CollectionsPoster` wallpaper cleanly on Metal.
2. **Rootfs overlay (`OVERLAY=DIR` + `LOCTABLE_IPHONE=1` in `darwin/tools/mkimage26.py`):**
   - Extract missing `~iphone` resources and `N841` configs from the matching `22H390` `iPhone11,8` rootfs (kept outside git): `System/Library/EventTimingProfiles/N841.{Default,Touch}.plist` (eliminates the "Misconfigured Device" UIKit alert), `Library/Audio/Tunings/N841/`, `System/Library/PrivateFrameworks/MediaExperience.framework/N841/`, `System/Library/PrivateFrameworks/TextInputUI.framework/KBLayouts_iPhone.dat`, `System/Library/CoreServices/SpringBoard.app/DefaultIconState*~iphone.plist`, `Library/Wallpaper/DefaultWallpapers~iphone.plist`, and `Library/Wallpaper/Collections/*~iphone*`.
   - Optionally overlay `MobilePhone.app`, `Passbook.app` (Wallet), `Compass.app`, `MobilePhoneSettings.bundle`, `CompassSettings.bundle`, and their `AppPlaceholders`: all 10 Mach-Os link exclusively against frameworks already present in iPad 7's `22H390` `dyld_shared_cache_arm64` and run natively after `arm64e` → `arm64` translation + ad-hoc `ldid` signing with preserved entitlements and `platform-application`.
   - Pass `OVERLAY=/path/to/iphone11_8/overlay LOCTABLE_IPHONE=1 WALLPAPER=stock` to `darwin/tools/mkimage26.py --metal`; `LOCTABLE_IPHONE=1` synthesizes plain locale tables from `~ipad`-only `.loctable` files without modifying the unpacked IPSW.

---

## Reproducible Build Steps (Linux Host)

Keep all Apple IPSW extractions, Qualcomm firmware dumps, partition backups, and device-specific GPT GUIDs **outside** the git repository.

> **Low-RAM hosts:** Pass `JOBS=1` (for Make, Ninja, and `build-ath10k.sh`) and `APFS_JOBS=1` (for `mkimage26.py` and `mkapfs.py`). Always run `root26-darwin.sh` with `env -u JOBS` because `root26-darwin.sh` uses `JOBS` for its launchd daemon list.

### 1. Unpack IPSW & Stage Firmware

- Unpack `iPad_10.2_18.7.12_22H390_Restore.ipsw` into `$IOS` (`rootfs/`, `cryptex/{os,app}/`, `dyld/dyld_shared_cache_arm64*`, `var.skel`, `DeviceTree.bin`) via `darwin/tools/unpack.sh`.
- Place your phone's extracted GPU, touch, haptic, Bluetooth (`crbtfw32.tlv`, `crnv32.bin`), and ADSP blobs (`a615_zap.*`, `a618_gmu.bin`, `a630_sqe.fw`, `ft8756.bin`, `nt36675.bin`, `aw8624_haptic.bin`, `adsp.*`) into gitignored `firmware/miatoll/fw/`.
- Keep your phone's `/vendor/firmware_mnt/image` dump (containing `modem.mdt`, `modem.b*`, `wlanmdsp.mbn`, `bdwlan.*`, `modem_pr/`) outside the repo as `$MODEM_FW`.
- Place your built Mu-Silicium 3.6 `SILICIUM_UEFI.fd`, `BootShim.bin`, and `device-tree.dtb` (compiled with genuine LLVM 18.1.8) into gitignored `firmware/miatoll/uefi/`.

### 2. Local UFS `storage { }` Override (Outside Git)

Never commit your phone's unique partition GUID to `arch/arm64/boot/dts/miatoll/board.dts`. Copy `arch/arm64/boot/dts/miatoll/{board.dts,soc.dtsi}` into an external directory `$LOCAL_DEVICES/miatoll/`, add your `storage { }` block (with `write-first = <2097152>`), and export `DARWIN_DEVICES=$LOCAL_DEVICES`. `tools/boards.py` gives `DARWIN_DEVICES` precedence over built-in board files.

### 3. Build `ath10k.o`, XNU 12377 (`ios18`), and `loader.efi`

```bash
export XNU_CLANG_DIR=/usr/bin
export THEOS=$HOME/theos
export DARWIN_DEVICES=/path/to/local/devices

# Wi-Fi driver (WCN3990)
JOBS=1 bash kernel/lx/build-ath10k.sh

# XNU kernel with Skywalk v18 + ath10k.o
KCONFIG_FRAGMENTS="darwin ios18" JOBS=1 bash kernel/build.sh -j1

# UEFI loader (must use genuine LLVM 18.1.8 matching Mu-Silicium 3.6)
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
#    See graphics/adreno618/README.md for Mesa + Bergamota patch preparation:
# GLES_WORK=/path/to/gles BERGAMOTA_PATCH=/path/to/bergamota-mesa-25.0.7.patch python3 graphics/adreno618/merge.py
# GLES_WORK=/path/to/gles DARWIN_ARCH=arm64 JOBS=1 bash graphics/adreno618/mesa.sh
# GLES_WORK=/path/to/gles DARWIN_ARCH=arm64 bash graphics/adreno618/shim18.sh

# 4. Small ramdisk (root26-darwin.apfs) + 4 MB flashboot.apfs
#    IMPORTANT: unset JOBS so it does not override root26-darwin.sh's launchd list
env -u JOBS BOARD=miatoll SETUP=0 APFS_JOBS=1 bash darwin/userland/root26-darwin.sh

# 5. Full --metal + MODEM_FW system image (~5.6 GiB) for UFS partition "darwin"
LAUNCHDAEMONS="$IOS/jobs26" WALLPAPER=blue MODEM_FW="$MODEM_FW" APFS_JOBS=1 \
  python3 darwin/tools/mkimage26.py --metal "$IOS/system18-ipad7-flash.apfs"
```

---

## Flashing to UFS `darwin` and Booting

### 1. Partition & Flash (`darwin`)

1. Back up critical partitions and the primary GPT header before modifying the partition table (never touch `boot`, `recovery`, `abl`, `xbl`, `persist`, `modemst1/2`, `fsg`, or `fsc`).
2. In recovery (e.g. OrangeFox with `sgdisk` long flags `--print`, `--delete`, `--new`, `--typecode`, `--partition-guid`, `--change-name`), shrink `userdata` and carve a 24 GiB GPT partition named `darwin` at the end of `/dev/block/sda` (e.g. `/dev/block/sda19`), then reboot recovery so the kernel re-reads the GPT.
3. Flash the system APFS image to `darwin`:
   - **Fastboot (recommended):** convert the APFS image to an Android sparse image sized to `darwin`'s exact block count (`DONT_CARE` past the image so `var_store` at block `2097152` stays untouched) and run `fastboot flash darwin <image.sparse>` directly from `joyeuse` fastboot (~2m45s).
   - **OrangeFox recovery (alternative):** write directly to `/dev/block/sda19` and **verify a full SHA-256 checksum over the exact image size** (`head -c <bytes> /dev/block/sda19 | sha256sum`):
     > **Warning:** Piping multi-gigabyte images over `adb exec-in "dd of=/dev/block/sda19 bs=4M"` can truncate the final partial block at EOF. Always verify full SHA-256 and push/seek any missing tail blocks if it disagrees.

### 2. Boot from Fastboot

Always set `BENCH_HOME=fastboot` so `./bench` never auto-reboots into an unbootable Android install on error.

```bash
export BENCH_HOME=fastboot

./bench enter
./bench ramdisk "$IOS/flashboot.apfs"

# Unlimited interactive session (BENCH_SECS=0) with Arcturus Engine Metal (750 MHz on bin 0x9f) + UFS + Wi-Fi + all peripherals
# Add BENCH_IDENTITY=/path/to/n841ap-arm64.idnt and poster_collections=1 when booting the optional iPhone11,8 UI layout image.
BENCH_SECS=0 BENCH_CMDLINE="ufs=2 root_apfs=ufs_darwin ufs_write=1 var_store=1 var_save_ms=60000 \
  a618=8 a618_level=6 metal=1 gl=0 ft8756=1 backlight=2 qg=1 charge=1 aw8624=5 torch=3 \
  adsp=1 adsp_after=15 sound=4 modem=1 modem_after=15 wifi=1 if_attach_nx=3 bt=2 \
  launchd_unsecure_cache=1 island=0 ipc_opted_out=1 cpus=8 bootcpu=7 cpufreq=1 buttons=1" \
  ./bench run
```

For a timed debug run that returns cleanly to `xnuloader` and saves the kernel log + screenshot:

```bash
BENCH_SECS=180 BENCH_CMDLINE="ufs=2 root_apfs=ufs_darwin ufs_write=1 var_store=1 var_save_ms=60000 \
  a618=8 a618_level=6 metal=1 gl=0 ft8756=1 backlight=2 qg=1 charge=1 aw8624=5 torch=3 \
  adsp=1 adsp_after=15 sound=4 modem=1 modem_after=15 wifi=1 if_attach_nx=3 bt=2 \
  launchd_unsecure_cache=1 island=0 ipc_opted_out=1 cpus=8 bootcpu=7 cpufreq=1 buttons=1" \
  ./bench run

./bench screenshot ../logs/screen.png
```

To boot with the **OpenGL ES 3.2 fallback** instead of Arcturus Metal, drop `metal=1 gl=0` from `BENCH_CMDLINE` (with `libdarwin-gl.dylib` and `libOSMesa.8.dylib` staged in `$OBJ` before building `root26-darwin.apfs`).

---

## Troubleshooting & Known Constraints

| Symptom | Cause | Fix |
| --- | --- | --- |
| Second kernel run hangs at early boot | On `miatoll`, launching a second kernel inside an already-used `xnuloader` session hangs early. | Reboot to fastboot and run a fresh `./bench enter` for every kernel run. |
| Screen looks frozen after a timed run (`BENCH_SECS=180`) | When `BENCH_SECS` expires, XNU returns cleanly to `xnuloader` without clearing the framebuffer, leaving the last iPadOS frame on screen. | Check `./bench state` (it is back in `xnuloader fastboot`). Use `BENCH_SECS=0` for interactive sessions. |
| UEFI hangs before `XnuLoaderMain` | EDK2 `CLANGPDB` uses `-flto`; mixing LLVM/LLD versions between Mu-Silicium 3.6 and `loader.efi` breaks LTO link/entry. | Build Mu-Silicium 3.6, `BootShim.bin`, and `loader.efi` with genuine **LLVM 18.1.8**. |
| `var_store: Read-only file system` at `8589934592` | `storage { write-first }` in your external `board.dts` was set past 8 GiB (e.g. `3145728` = 12 GiB). | Set `write-first = <2097152>` (8 GiB, matching `STORE_AT` in `init/var_store.c`), then rebuild `loader.efi` and the kernel board table. |
| `root26-darwin.sh` fails on daemon `1` | `JOBS=1` exported in the shell overrides `root26-darwin.sh`'s launchd daemon list variable (`JOBS`). | Invoke with `env -u JOBS ... bash darwin/userland/root26-darwin.sh`. |
| Phone shuts down suddenly despite ~4.1 V shown in recovery | Recovery voltage reflects USB charging voltage, not resting cell SoC. | Check the kernel's `PM6150 QG` reading (`qg:`) and charge on a wall adapter before extended sessions. |
