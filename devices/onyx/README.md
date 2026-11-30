# Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`, Qualcomm SM8735)

HakiOS device repository for **Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`)** running **iOS 16.5 (XNU 8796.121.2)** from RAM — nothing is flashed to the phone, and a reboot returns cleanly to Android.

| What | Value |
|---|---|
| Device | Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`) |
| SoC | Qualcomm SM8735 (`qcom,tuna`, Snapdragon 8s Gen 4) |
| GPU | Adreno 825 (`gen8_6_0`, chip ID `0x44030000`, up to 1150 MHz) |
| Display | 120 Hz AMOLED (`1125x2436` virtual / `2849`-line `8305 µs` scan, DPU `INTF_1` `0x0ae36000`) |
| Touchscreen | Novatek NT38771 on QUPv3 SE4 SPI (THP 18×39, CSOT firmware) |
| Buttons | PMK8550 PON (Power, Vol-) + PMXR2230 GPIO6 (Vol+) via SPMI arbiter v7 |
| Compatible | `qcom,tuna-mtp qcom,tuna qcom,tunap-mtp qcom,tunap qcom,mtp` |

## What Works (verified on live hardware, 2026-11-30)

- [x] **Boot & Loader**: U-Boot (`onyx-boot.img`, RAM-only via `fastboot boot`) → `xnuloader` → XNU 8796 (`hakios-kernel`) → `launchd` → `backboardd` → iOS 16.5 SpringBoard.
- [x] **CPU & Memory**: 4× Cortex-A720 SMP (`bootcpu=4 cpus=4 small_cores=0`), SM8735 4-domain EPSS (`drivers/power/hakios.cpufreq.c`, **2803 / 3014 MHz**), LPDDR5X **55.3 GB/s** aggregate write bandwidth.
- [x] **GPU (Adreno 825, `gen8_6_0`)**: `drivers/gpu/hakios.onyx_adreno.c` (**1150 MHz**, `adreno_speed=11`, `gfx.lvl 432`) + `HakiosGPU` + `metal2vulkan` → Mesa Turnip (`gen8_6_0`). Zero GPU faults/hangs and zero compositor deadlocks (`kernel_map` zero-copy remap in `hakios.gpu.cpp` and `MiniIOSurface.{h,cpp}`). Clean GMU slumber on return to `xnuloader`.
- [x] **Display (120 Hz + beam-sync)**: `MiniIOMobileFramebuffer.cpp` auto-detects `DPU_SM8735_INTF1 = 0x0ae36000`, enabling tear-free `fb_beam=1` and `fb_measure=1` (**121 refreshes/s**). **83–92 FPS** on home-screen swipes/scrolling (median `< 9 ms`, 95% `< 18 ms`, `0 pauses`), **47–68 FPS** in heavy blurred views (Settings).
- [x] **Touchscreen (Novatek NT38771)**: `drivers/input/hakios.onyx_touch.c` (`touchscreen=1`) uploads `fw/novatek_nt38771_o10u_fw_csot.bin` cleanly across warm reboots, 1468-byte RX-only bitbang SPI (~**63 Hz** / **15–16 ms** move cadence, `crc_bad=0`, TE/GPIO78 preserved) + `EINTR`-safe `userland/src/inject.c`.
- [x] **Hardware Buttons**: `drivers/input/hakios.buttons.c` (`buttons=1 buttons_board=onyx`) — Power, Volume Up, Volume Down via SPMI arbiter v7.
- [ ] **UFS Storage**: `baseband_guard` blocks writes to `/dev/block/sda`; everything runs in RAM.
- [ ] **Wi-Fi / Audio / Battery / Cellular / Camera / Haptics**: not yet ported.

## Quick Boot (RAM-only — never flashes any partition)

1. Build the kernel and root ramdisk:
   ```bash
   make onyx_defconfig
   make kernel
   ```
2. Pack a payload (`kernel` + `userland/root.apfs`):
   ```bash
   EPOCH=$(date +%s)
   python3 xnuloader/mkpayload.py -o run-onyx.bin \
     kernel=hakios-kernel \
     ramdisk=userland/root.apfs \
     --cmdline "bootcpu=4 cpus=4 loader_return_after=300 epoch=${EPOCH} sb_delay=8 debug=0x8 small_cores=0 cpufreq=1 adreno_speed=11 gpu=1 metal=1 metal_m2v=1 metal_fps=1 metal_defer=1 gpu_recover=1 anim_max=1 fb_hz=120 fb_ca_hz=120 fb_threads=3 fb_measure=1 ca_metallib=/redwood/share/ca-share/QuartzCore-default.metallib buttons=1 buttons_board=onyx touchscreen=1"
   ```
3. Boot `xnuloader` in RAM and run:
   ```bash
   fastboot boot onyx-boot.img
   # wait ~6s for product: xnuloader
   fastboot oem ramdisk
   fastboot stage userland/system.apfs
   fastboot stage run-onyx.bin
   fastboot oem run
   ```

> **Notes:**
> - Never pass `metal_all=1` (crashes `SpringBoard` on missing `SiriUICore.framework/default.metallib`).
> - Never run `fastboot reboot-bootloader` from `xnuloader` (reboots into Android on `onyx`).
> - Firmware blobs (`fw/gen80600_gmu.bin`, `fw/gen80000_sqe.fw`, `fw/gen80000_aqe.fw`, `fw/gen80000_zap.mbn`, `fw/novatek_nt38771_o10u_fw_csot.bin`) are pulled from your own phone and are never committed to this repository.

## The SoC Addresses (`soc.args`)

| Argument | Value | Against the reference (`sc7280`) |
|---|---|---|
| `soc_ipa_base` | `0x3e40000` | differs (`0x1e40000`) |
| `soc_gsi_base` | `0x3e04000` | differs (`0x1e04000`) |
| `soc_ipcc` | `0x406000` | differs (`0x408000`) |
| `soc_aoss` | `0xc300000` | same |
| `soc_rsc` | `0x17a20000` | differs (`0x18220000`) |
| `soc_apps_smmu` | `0x15000000` | same |
| `soc_cmd_db` | `0x81c60000` | differs (`0x80860000`) |
| `soc_mpss_mem` | `0x88100000` | differs (`0x8b800000`) |
| `modem_ipa_fw_at` | `0x94e90000` | differs (`0x8b710000`) |
| `soc_smem` | `0x81d00000` | differs (`0x80900000`) |
| `soc_imem` | `0x14600000` | same |
| `soc_ipa_stream` | `0x4a0` | differs (`0x480`) |
| `soc_ipa_stream_uc` | `0x4a2` | differs (`0x482`) |
| `soc_pas_ipa` | `0xf` | same |
| `soc_ipa_fw` | `ipa_fws` | differs (`yupik_ipa_fws`) |

## Repository Layout

| File | What |
|---|---|
| `device.conf` | Device metadata and per-subsystem status (`tools/hakios-device.py check onyx`) |
| `metal.args` | Verified 120 Hz Metal/GPU boot arguments for `tools/metal-run.sh` |
| `soc.args` | SM8735 physical addresses extracted from the device tree |
| `configs/onyx_defconfig` | Common kernel + SM8735 fragment + `onyx.config` (`make onyx_defconfig`) |
| `configs/onyx.config` | Onyx-specific driver selection (`CONFIG_HAKIOS_ONYX_ADRENO`, `CONFIG_HAKIOS_ONYX_TOUCH`, `CONFIG_HAKIOS_BUTTONS`, `CONFIG_HAKIOS_CPUFREQ`) |
| `soc/` | SM8735 SoC layer (`soc.conf`, `configs/sm8735.config`) |

## Credits

Built on [HakiOS](https://github.com/oosexgang/hakios-xnu-kernel) (`hakios-xnu-kernel`), `hakios-metroid-sm8735`, Mesa Turnip (`a8xx`/`gen8_6_0`), and `metal2vulkan`.
