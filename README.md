# UniXNU-j716f

Official UniXNU Format 2 device repository for the **Lenovo Xiaoxin Pad Pro 2021
(`TB-J716F`, Snapdragon 870 / SM8250-AC)** targeting **iPadOS 17.7.11 (`21H461`)**.

Companion repositories:
- Core build system & drivers: [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU)
- Board UEFI firmware (r38): [Denis0x00/uefi-j716f](https://github.com/Denis0x00/uefi-j716f)

## Repository Layout (UniXNU Format 2)

```text
board.toml                     # Format 2 board manifest (kernel, firmware, payload, bootimg, userdata)
feeds.toml                     # Local SM8250 SoC feed pointer (socs/sm8250)
unixnu.lock                    # Pinned upstream Apple OSS & mu_basecore commits
porting.toml                   # Structured UniXNU porting record (14 areas)
configs/
  j716f_defconfig              # Default Stage 7+ desktop (RAM Data + SystemOS union + GopFramebuffer + AppleKeyStoreState)
  j716f_stage6_defconfig       # Stage 6 minimal single-core CPU0 + DT panic region + read-only storage baseline
  j716f_stage7_defconfig       # Backwards-compatible alias of Stage 7+ desktop defconfig
dts/j716f.dts                  # Board device tree (overlays socs/sm8250/dts/sm8250.dtsi)
patches/xnu/                   # Board XNU patches (earlylog, verbose console, storage, APFS root probe, skip-setup, wifi/bt launchd overlay)
package/storage/               # SHNGROOT UFS window driver + volatile RAM / opt-in persistent UFS store + skip-setup plists
package/display/               # Board probes for upstream GopFramebuffer (CPU + fb-gpu=1 + DPU 6.0 dpu-scanout=2), RM692E6 DSI0 backlight & AppleKeyStoreState (aks=1)
package/input/                 # Unmodified NativeHidInput (21H461 IOHIDDevice) + Goodix GT7386 I2C + PM8150 buttons
package/power/                 # SM8250-AC EPSS 3-domain CPUfreq + L3 (cpufreq=4), PM8150B battery/OTG VBUS, PM8150 RTC, & PSCI shutdown/reset
package/gpu/                   # Adreno 650 v2.0 Phase 1..4c KMD (GMU, ArmSmmu4K, CP, TZ PAS 13 ZAP, Ring/IRQ, AGXAccelerator)
package/wireless/              # QCA6390 Wi-Fi 6 (ath11k + MHI/BHIe + QRTR/QMI + en0) & Bluetooth 5.2 (GENI UART6 IBS + Skywalk + BlueTool/Type0)
package/audio/                 # SM8250 ADSP/LPASS PIL + 4x CS35L41 + Bolero DMIC0..3 + QDSP6 APR v2 + J716fAudio CoreAudio IOService
package/sensors/               # SM8250 SLPI/SSC PIL + FastRPC read-only ext4 + QRTR/QMI/SEE (BMI220 accel/gyro, ALS, calibrated orient HID)
hal/                           # iPadOS 17 full-duplex CoreAudio AudioServerPlugIn (J716fAudio.driver: stereo speakers + mono mic)
package/usb/                   # Native Apple USB (AppleUSBXDCI/AppleUSBXHCI, usb=1) & bare-metal DWC3 CDC-ACM debug terminal (j716f-usb=1)
socs/sm8250/                   # SM8250 SoC config, DTSI, SMP/Edge patches, UFS HCI/SMMU & GENI UART library + host tests
scripts/
  build-j716f-storage-active.py    # Builds libJ716fStorageBringup.a (r41 storage + NativeRamBlock)
  build-j716f-display-keystore.py  # Audits 21H461 display/HID/GPU/USB ABIs & builds libNativeLegacyDisplay.late.a
  j716f-emit-prelink.py            # Classic 21H461 prelink wrapper adding !bundle.id exclusions for USB host kexts
  build-j716f-ath11k-wifi.py       # Builds freestanding arm64-apple-ios17.0 Linux v7.0.14 ath11k + mac80211 archive
  pack-j716f-gpu-addon.py          # Packs Phase 4b/4c NGPUADD2 gpuaddon.bin + owner-trust.bundle into boot.img
  pack-j716f-wifi-overlay.py       # Merges signed Wi-Fi/BT userland + iPadOS 17 launchd.plist cache into NGPUADD2
  j716f-usb-debug.py               # Host USB CDC-ACM CLI (monitor, exec, probe, shell, reboot, GSC1 PNG snapshot)
  package.sh                       # Standard UniXNU release entrypoint
  ci/                              # macOS Data seed tools, GPU/Wi-Fi packer & USB wire host unit tests (see README-data-runner.md)
```

## Bring-Up Status

- **UEFI & Display (`uefi-j716f` r38)**: Verified boot menu, volume/power key
  navigation, clean rendering, Advanced Logger QR export, retained early XNU
  RAM log (`JXLG`) across resets, 80 MiB initrd ReadyToBoot CRC32 checks, and
  SEC-to-XNU UFS/SMMU RAM handoff slot (`0xB007E000`).
- **Kernel & Early BSD (Stage 5 — verified on hardware)**: Verified CPU0
  bring-up through MMU enable, `arm_init`, `PE_init_iokit`, `machine_lockdown`,
  `StartIOKitMatching`, `bsd_init`, `sysctl_mib_init`, and `IOKitBSDInit`.
- **Storage & APFS Root Mount (Stage 6 — verified on hardware)**: Consolidated
  official `./unixnu` build verified `vfs_mountroot()` mounting the real iPadOS
  17.7.11 APFS OS root (`disk3s1`, `DawnUpdate21H461.J120J121J207J208OS`) and
  `SystemOS` (`disk1s1`), reading `/sbin/launchd` (`561,856 B`, Mach-O
  `0xfeedfacf`) and `SystemVersion.plist` (`574 B`) with zero UFS writes and
  zero I/O errors (`270` commands / `477` blocks, `quar=0`, `disp4=1`).
- **Desktop, Input, 8-Core SMP & CPUfreq (Stage 7+ — SpringBoard desktop verified on hardware)**:
  `configs/j716f_stage7_defconfig` links unmodified upstream `RamBlock`,
  `GopFramebuffer` (`NativeLegacyDisplay` + `NativeGOPPresenter`),
  `AppleKeyStoreState` (`aks=1`), and `NativeHidInput` (`IOHIDDevice`, 207-slot
  21H461 ABI verified) together with J716F board drivers:
  - **Storage, 8-Slot UFS / GIC SPI 265 & Built-In Apps (verified on hardware)**:
    Converged `R41UfsTransport` + `R41Entry` onto upstream `ShengUfs` semantics:
    **8-slot concurrent UTP queue** (even UTRD entries `0,2,...,14` for 64-byte
    cache-line isolation), **SM8250 GIC SPI 265** completion interrupts
    (`irq=1`, spin-then-sleep), standard `data-persist=1/2` and
    `log-reserve=<MiB>` boot-args, and exported `native_ufs_part_find`,
    `native_ufs_part_read`, `native_ufs_dme_get`, `native_ufs_slot_stats`, and
    `native_ufs_stats_text` C ABI while keeping r38 UEFI handoff, zero EL1 SMMU
    writes, and the one-shot immutable `WriteWindow` strictly between
    `SHNGROOT + 64 MiB` and `userdata_end - log_reserve`. Default boots remain
    strictly read-only on UFS (1024 MiB volatile sparse RAM store); opt-in
    **25 GiB persistent UFS Data** (`data-persist=2`) and **full built-in iPadOS
    apps** (`owner-staged-apps=1` read-only `bindfs` union of sealed OS
    `/private/var/staged_system_apps` over `/Applications` with `bindfs_vget` +
    dynamic LaunchServices cache refresh) are hardware-verified across fresh
    init and reboot resume into SpringBoard desktop (`DATA state=2 hdr=0 gpt=0/0
    wb=1 first_lba=23877426 present=87324 err=0`, `UFS slots=8/8 waits=952
    irq=1(236172/13330) err=0/0 quar=0`, `APPS union=5/0`). Contiguous XNU RAM
    is expanded to **4.25 GiB (`0x110000000`)** inside `uefi-j716f`'s merged
    `High RAM` window, with remaining free low/high DRAM exported via
    `/chosen/darwinboot-memory-outside` for the **~909 MiB dynamic GPU WC VRAM
    pool** and **64 MiB 32-bit WCN DMA arena**.
  - **Display & Backlight**: Zero-copy **SM8250 DPU 6.0 direct scanout**
    (`dpu-scanout=2`, Display APPS SMMU CB 4 Stage-1 4 KiB translation, 437/437
    VIG0+VIG1 flips, 0 SMMU faults) and **RM692E6 AMOLED DSI0 CoreBrightness
    backlight** (`j716f-backlight=1`, pure-MMIO TPG FIFO DCS `0x51` 11-bit,
    Control Center brightness slider verified on hardware).
  - **Input**: Goodix GT7386 GENI I2C touchscreen (`J716fTouchProbe.cpp`,
    adaptive 4 ms/7 ms polling) and PM8150 SPMI hardware keys (`J716fButtons.c`,
    Power/VolUp/VolDown + lock/wake) verified on hardware (`status=0x0`, `errs=0`).
  - **Skip-Setup**: `j716f-skip-setup.patch` (`j716f-skip-setup=1`) seeds the 5
    official binary preference plists into `/private/var` at mount time without
    requiring macOS `hdiutil`, booting straight to the iPadOS 17.7.11 SpringBoard
    desktop with wallpaper.
  - **8-Core SMP, EPSS CPUfreq & PM8150 RTC**: All 8 Kryo 585 cores (4× A55 E +
    4× A77 P) with native GICv3 SGI 0 IPIs and Edge cluster scheduling (`smp=1
    armcpu-self-ipi=1 armcpu-edge=1`), SM8250-AC EPSS 3-domain CPUfreq + L3
    scaling (`J716fCpuFreq.cpp`, `cpufreq=4`), and **SM8250 PM8150 SPMI v5 RTC**
    (`J716fRtc.cpp`, UFS `SHNGDATA` Block 0 tail offset persistence across
    reboots) verified on hardware. `-v` is omitted from default `kernel_args` so
    XNU stays in `kPEGraphicsMode` without scrolling text over SpringBoard.
  - **Native Apple USB, Clean Shutdown & PM8150B Battery (verified on hardware)**:
    Native Apple USB device mode (`usb=1`, `AppleUSBXDCI` + `AppleUSBDeviceMux`,
    Stage-1 WB-IS SMMU context for USB0 SID `0x0000`, PC iPad enumeration) and
    OTG Host 5V VBUS (`PM8150B` GPIO 2 + SMB5 DCDC boost) with Host↔Device
    hot-plug switching, fallback bare-metal DWC3 USB CDC-ACM diagnostic terminal
    (`j716f-usb=1`, pass `--kernel-arg=usb=0` for COM9), clean iPadOS
    Slide-to-Power-Off PSCI shutdown (`J716fPowerControl`, single-Power long-press
    chord, `j716f-union-root-checkdirs-refcount.patch`), and SPMI PM8150B fuel
    gauge / SMB5 charger `IOPMPowerSource` provider (`j716f-battery=1`).
  - **Adreno 650 GPU (Phase 1–4c Metal 3D acceleration, GMU DCVS & PrimeShaders verified on hardware)**:
    Hardware-verified GMU cold-start + HFI + GX 670 MHz power-on, KGSL SMMU
    `ArmSmmu4K` Bank 1/0 contexts, A650 SQE/CP Ring 0, retail TrustZone PAS 13
    ZAP authentication (`trust=1->0`), GPU SPI 300 IRQ, per-process TTBR0
    switching (`CP_SMMU_TABLE_UPDATE`), `NativeAdrenoMetal.bundle` + Mesa Turnip
    + `metal2vulkan` 3D Metal rendering of iPadOS 17.7.11 SpringBoard/Lock Screen,
    `fb-gpu=1` 90 Hz GPU scanout, RW-import hardware IO-coherence (submit
    latency cut 164× to ~21 us, 0 CP/SMMU faults), opt-in 7-OPP GMU XO
    busy-counter DCVS (`gpu-dcvs=1`, 305–670 MHz), and 164-library
    `PrimeShaders` persistent cache pre-warming. GPU addon CI is pinned to
    upstream `UniXNU@13774047` (`AdrenoMetal@bfb49d4e`).
  - **QCA6390 Wi-Fi 6 & Native Bluetooth 5.2 (verified on hardware)**:
    Hardware-verified QCA6390 PCIe0 (`17cb:1101`) MHI/BHIe Mission Mode, QRTR/QMI
    WLFW, freestanding Linux v7.0.14 `ath11k` + `mac80211/cfg80211` + `en0`
    Apple80211 bridge + signed `wpa_supplicant 2.12` WPA2/DHCP live internet, and
    QCA6390 GENI UART6 3.2 Mbps IBS TX/RX native Bluetooth 5.2 (`Skywalk`
    `com.apple.uart.sk.bluetooth` + `BlueTool` + `QcaBTType0.dylib`, live BLE
    extended scan and Classic Bluetooth pairing/connection).
  - **SM8250 ADSP / 4× CS35L41 Speakers & Bolero DMIC Full-Duplex CoreAudio (verified on hardware)**:
    Hardware-verified UFS LUN 4 `modem_a` split ADSP PIL boot (TZ PAS 1, ~100 ms),
    GLINK `apr_audio_svc`, 4× Cirrus Logic CS35L41 Rev B2 (`0x40..0x43`) stereo
    playback over `PRI_MI2S_RX`, built-in Bolero VA/TX Macro digital MEMS
    microphones (`DMIC0..DMIC3`, LPI GPIO 6/7/8/9, PM8150B GPIO 1/12) capture over
    `TX_CODEC_DMA_TX_3` (`Q6ASM` Session 2), and 4K-signed full-duplex iPadOS 17
    `J716fAudio.driver` CoreAudio AudioServerPlugIn (19.2 MHz clock patch,
    coexisting with `BTAudioHALPlugin.driver`; verified live stereo output +
    Safari WebKit microphone capture `in_pk=24514`, `in_miss=0`, `err=0`).
  - **ArmCpu Platform Sleep/Wake (verified on hardware, opt-in `platform-sleep=1`)**:
    Hardware-verified 4/4 consecutive sleep/wake cycles (`J716fSleep.cpp` +
    `patches/xnu/j716f-platform-sleep.patch`, PM8150 PON KPDPWR_N via SPMI v5 +
    PDC pin 1 -> GIC SPI 481 / INTID 513, backlight auto-restore, all 7
    secondary cores restored cleanly via PSCI `CPU_ON` + native SGI 0 IPIs).
  - **SM8250 SLPI/SSC Sensors (verified on hardware, default `j716f-sensors=2`)**:
    Hardware-verified UFS LUN 4 `modem_a` split SLPI PIL boot (TZ PAS 12, 127 ms,
    `stg=12 err=0`), FastRPC `apps_std` read-only ext4 `persist`/`vendor`
    calibration server (`J716fFastRpcCore.c` + `J716fExt4Ro.c`), QRTR v1 / QMI /
    SEE Protobuf live Bosch BMI220 accelerometer/gyroscope + ALS + calibrated
    orientation streams (`bad=0`), and 3 Apple HID sensor devices bound to
    `IOHIDEventDriver` (`sink=(1,1,1) drv=(1,1,1)`). Default `j716f-sensors=2`
    enables landscape-safe `0° ↔ 180°` + flat auto-rotation (full 4-way opt-in
    via `j716f-sensors=3` pending upstream `NativeAdrenoMetal`
    `MTLTextureDescriptor.rotation` support for 90°/270° portrait compositing).

All 14 structured areas in [porting.toml](porting.toml) are verified (12
`device-verified` + 2 `host-verified`). Remaining optional polish: full OTG USB
data device verification, splitting `socs/sm8250` into a standalone SoC feed,
migrating runtime overlays to `[payload.runtime]`, and 90°/270° Metal texture
rotation once upstream `NativeAdrenoMetal` supports it.

## Building with Official `./unixnu`

Place `UniXNU`, `UniXNU-j716f`, and `uefi-j716f` side-by-side on a Linux
(Ubuntu 24.04 x86_64) host with the UniXNU toolchain installed:

```bash
git clone https://github.com/UniXNU/UniXNU.git
git clone https://github.com/Denis0x00/UniXNU-j716f.git
git clone https://github.com/Denis0x00/uefi-j716f.git

cd UniXNU
# Verify Format 2 packaging & patch resolution directly against unmodified UniXNU/UniXNU
../UniXNU-j716f/scripts/package.sh --no-deps --check --os 17

# Default Stage 7+ desktop build (promoted to j716f_defconfig)
./unixnu defconfig j716f_defconfig -D ../UniXNU-j716f --os 17
./unixnu status --json --os 17
./unixnu tree --os 17
./unixnu build package --os 17
./unixnu build firmware --os 17 --uefi ../uefi-j716f
./unixnu build kernel --os 17

# Minimal Stage 6 single-core APFS root baseline (diagnostic fallback)
./unixnu defconfig j716f_stage6_defconfig -D ../UniXNU-j716f
./unixnu build kernel
```

### Full 27 port: iPadOS 27.0.1 + macOS 27.3 (SW-PAC)

The default profile stays the hardware-verified iPadOS 17.7.11 bring-up. Two
27 profiles are selected with `[os_overrides]`:

| Target | `--os` | Profile | Defconfig | Pages | Arch |
| --- | --- | --- | --- | --- | --- |
| iPadOS 27.0.1 (24A446) | `ipados-27` | `ipados-27.0.1-24A446` | `j716f_ipados27_defconfig` | 4 KiB | `arm64e` + SW-PAC |
| macOS 27.3 (26C5035r) | `macos-27` | `macos-27.3-26C5035r` | `j716f_macos27_defconfig` | 4 KiB | `arm64e` + SW-PAC |

SM8250-AC (Cortex-A77/A55, ARMv8.2-A) has no hardware `FEAT_PAuth`. Both 27
targets therefore enable `CONFIG_XNU_SW_PAC=y` (`HAS_SW_PAC`) and apply the
three-tier Software PAC layer ported from `UniXNU-pipa-macos27` (same
SM8250-AC SoC):

- Tier 1 (host): `scripts/rewrite-arm64e-pac.py` + `scripts/prepare-arm64e-rootfs.py`
  (ported with their unit tests; running them on the 27 rootfs is the post-link stage).
- Tier 2 (kernel): `package/swpac/PipaSwPacPatcher.cpp` trap-once in-place
  rewriter, `sw-pac-rewrite=1`, built by `scripts/build-j716f-swpac.py`.
- Tier 3 (kernel): `package/swpac/PipaSwPac.cpp` EL0+EL1 synchronous-trap
  emulator, `sw-pac=canonical|qarma|off`, plus the XNU 12377 SW-PAC patch
  series in `patches/xnu-12377/`.

The XNU series is layered in the official order: `arch:patches/xnu/series`,
`soc:patches/xnu-12377/series` (SM8250 `sheng-platform-power` +
`native-smp-secondary`), `os:patches/xnu/series`, then
`device:patches/xnu-12377/{ipados27,macos27}-series` (ending with the J716F
`j716f-swpac-probe.patch`, which calls `j716f_swpac_probe()` after
`IOKitBSDInit()`) and `device:patches/xnu-12377/j716f-27-storage-series`
(J716F storage bring-up, its incremental-link dependency and storage power
probe). The iPadOS series omits the macOS-only SW-PAC patches
(04/05/07/08/19, which depend on macOS 27 OS patches); the macOS series includes
all of them. pipa-specific scheduler/profiler patches (13/14/22) are not
selected.

Current stage (kernel foundation + J716F storage archive):

```bash
./unixnu defconfig j716f_ipados27_defconfig -D ../UniXNU-j716f --os ipados-27
./unixnu build kernel -D ../UniXNU-j716f --os ipados-27 --skip-prelink

./unixnu defconfig j716f_macos27_defconfig -D ../UniXNU-j716f --os macos-27
./unixnu build kernel -D ../UniXNU-j716f --os macos-27 --skip-prelink
```

The workflow `.github/workflows/j716f-27-kernel.yml` runs both targets on
`macos-26` (manual `workflow_dispatch` with `both`/`ipados-27`/`macos-27`, plus
path-limited `push` triggers, with cancel-in-progress concurrency). The profile
`[kernel.prelink]` spec
(`kits/XnuPrelink/emit_prelink.py`, roots, fileset reference) is inherited by the
27 targets; `j716f-emit-prelink.py` is now scoped to the iPadOS 17 override only.

This stage rebuilds the J716F storage archive
(`build-j716f-storage-active.py`) from the 24A446/26C5035r arm64e compile records
with the upstream 27 owner chain (`CONFIG_XNU_SOURCE_STORAGE`, native RamBlock,
root audit/trust, cache mount/startup, boot manifest, SystemOS union and scratch
Data mount) and maps only `RamBlock` as an embedded component for 27. This is
still not a bootable 27 port: the next stages port the J716F display/keystore
(GopFramebuffer + AppleKeyStoreState) archive to the 27 ABI, run the full
prelink, and build the Tier 1 PAC-rewritten rootfs, Data seed, payload and boot
image. The 17 board XNU patches that duplicate upstream 27 features
(`j716f-window-outside-memory-adoption`, `j716f-platform-sleep`,
`j716f-verbose-text-console` for macOS, and the 17 union/staged-apps variants)
are intentionally not applied to 27.

To assemble a full-featured `payload.img` and `boot.img` directly with official
unmodified `./unixnu` (no wrapper script or extra environment variables needed),
place optional local firmware/archives under `package/firmware/` (see
[proprietary-files.txt](proprietary-files.txt)) and create `unixnu.local.toml`
inside `UniXNU`:

```toml
[build]
device = "../UniXNU-j716f"
uefi = "../uefi-j716f"
dtb = "../UniXNU-j716f/package/firmware/j716f-stock-base00-overlay01-normalized.dtb"
kernelcache = "out/ipsw/21H461/kernelcache.decompressed"
data_ramdisk = "/path/to/data-21H461-25g.dbr"
gpu_addon = "/path/to/gpuaddon-wifi-bt-audio.bin"
owner_trust_cache = "/path/to/owner-trust.bundle"
unique_chip_id = "<your-16-hex-chip-id>"
target = "DEBUG"
jobs = 4
```

Then run either the single-command official release flow or individual steps:

```bash
# Single-command official build + pack + manifest verification
../UniXNU-j716f/scripts/package.sh --no-deps --os 17

# Or step by step
./unixnu build kernel --os 17
./unixnu build payload --os 17
./unixnu bootimg --os 17
```

For generating a fresh iPadOS Data seed on macOS via GitHub Actions, see
[README-data-runner.md](README-data-runner.md).

## Running Host Tests

All C++ storage/SMMU unit tests and Python seed-tool tests run locally and in
GitHub Actions (`j716f-ci.yml`) with AddressSanitizer and UndefinedBehaviorSanitizer:

```bash
# Python CI seed helper tests
PYTHONPATH=scripts/ci python3 -m unittest discover -s scripts/ci -p 'test_*.py' -v
```

## License

Original source files carry SPDX license headers; repository license is in
[LICENSE](LICENSE). Proprietary vendor firmware, IPSW contents, and device
identities are excluded from this repository.
