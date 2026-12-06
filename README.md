# HakiOS — Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`, SM8735)

English · [Русский](README.ru.md)

**iOS 16.5 (Apple's open-source Darwin / XNU 8796.121.2) running natively on Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`, Qualcomm SM8735, Adreno 825)** — 100% RAM-only via `fastboot boot`, nothing is flashed to the phone, and a reboot returns cleanly to Android.

## Onyx Port Highlights (verified on live hardware, 2026-12-06 — `v17`)

| Subsystem | Status | Verified Details |
|---|---|---|
| **Boot & Loader** | Working | U-Boot (`onyx-boot.img`) → `xnuloader` → XNU 8796 (`hakios-kernel`) → `launchd` → `backboardd` → **iOS 16.5 SpringBoard**; 756-file pre-baked shader cache (`m2v-cache-a825`, ~31s cold start) |
| **GPU (Adreno 825, `gen8_6_0`)** | Working | `drivers/gpu/hakios.onyx_adreno.c` (**1150 MHz**, `adreno_speed=11`, **`hub_clk=600 MHz`**, **LLCC**, **UBWC**) + `HakiosGPU` (O(1) BO buckets, 15 µs IRQ micro-spin) + `metal2vulkan` → Mesa Turnip (**100% GMEM** via `prefer_gmem` + `big_gmem,tune_small`); **peak `GPU work` 10.28 ms**, **0 GPU faults/hangs** (`9 341` IRQ, 86 ms GMU+GX+RSCC recovery) |
| **Display (120 Hz + QSEED4 + 0 Flicker)** | Working | DPU v10 `VIG0` + hardware **QSEED4 v3.4** (`1125×2436 → 1280×2772`), triple-buffered `cont_splash` (`fb_flip=1 fb_hwscale=1 fb_direct=0`, **`fb_threads=6`**, `832 µs` avg / `918 µs` peak, **0 flicker / 0 tearing**); **66.4 avg FPS** (`8 153` frames in 3 min, **82.7% `< 18 ms`**, only `46` frames `>= 35 ms`) |
| **CPU & Memory** | Working | **7 cores**: 6× Cortex-A720 + prime **Cortex-X4** (`bootcpu=1 cpus=7 small_cores=0`), SM8735 4-domain EPSS (`drivers/power/hakios.cpufreq.c`, **2016 / 2803 / 2956–3206 / 3014 MHz**), LPDDR5X max RPMh vote (`ddr=2`, **55.3 GB/s**) |
| **Touchscreen (Novatek NT38771)** | Working | `drivers/input/hakios.onyx_touch.c` — CSOT firmware reload on warm boot, **header-first 16B `seq` check + 8×-unrolled register-pinned SPI** + adaptive **250 Hz** polling (**7 ms** avg latency, `crc_bad=0`, TE/GPIO78 preserved), `EINTR`-safe `inject.c` |
| **Hardware Buttons** | Working | `drivers/input/hakios.buttons.c` (`buttons_board=onyx`) — Power, Vol+, Vol- via SPMI arbiter v7 (`125 Hz`, `7 µs`/read) |

Full device documentation, SoC address map, and RAM-only boot guide: **[devices/onyx/README.md](devices/onyx/README.md)** · **[devices/onyx/device.conf](devices/onyx/device.conf)**.

### Quick Build & RAM-Only Boot

```bash
make onyx_defconfig
make kernel

EPOCH=$(date +%s)
python3 xnuloader/mkpayload.py -o run-onyx.bin \
  kernel=hakios-kernel \
  ramdisk=userland/root.apfs \
  --cmdline "rd=md0 bootcpu=1 cpus=7 small_cores=0 cpufreq=1 ddr=2 fb_flip=1 fb_hwscale=1 fb_direct=0 fb_threads=6 gpu_hub_mhz=600 tu_autotune_algo=prefer_gmem tu_autotune_flags=big_gmem,tune_small tu_big_gmem=2 loader_return_after=300 epoch=${EPOCH} gpu=1 adreno_speed=11 metal=1 metal_m2v=1 gpu_recover=1 anim_max=1 fb_hz=120 fb_ca_hz=120 ca_metallib=/redwood/share/ca-share/QuartzCore-default.metallib buttons=1 buttons_board=onyx touchscreen=1"

fastboot boot onyx-boot.img          # wait ~6s for product: xnuloader
fastboot oem ramdisk
fastboot stage userland/system.apfs
fastboot stage run-onyx.bin
fastboot oem run
```

---

# HakiOS

**Apple's open-source Darwin kernel (XNU, xnu-8796.121.2) on Android phones**, the way Android is Linux on phones: a boot loader of its
own, drivers of its own, a configuration system and a version of its own. The same kernel runs in QEMU with nothing of Apple's and
nothing of any phone's (`make qemu-open`). A research bench, not a ROM: by default it runs from RAM, and a reboot gives the phone back to
Android.

**Documentation:** [docs/](docs/index.md), and the site, [hackios-web.vercel.app](https://hackios-web.vercel.app).

**News, 4 November 2026:** on the POCO X5 Pro 5G the window server draws through Metal on the Adreno 642L, two ways. hakios-metal: page
swipes 110 to 115 frames a second, Settings' scroll 118, the home button 106, rendering at 828x1792 stretched to the panel; 101, about 90 and about 90 at the full 1125x2436. UniXNU's Metal on Vulkan: swipes 50 to 57, scroll 41. The panel is 120 Hz,
and **120 frames a second has not been reached**. [Metal on the Adreno](docs/reference/metal.md),
[the measurements](docs/reference/metal-measurements.md).

Start with [Getting started](docs/getting-started/index.md), [On the phone](docs/getting-started/phone.md) or
[Port a device](docs/porting/index.md). What works, part by part: [the documentation's front page](docs/index.md#what-works).

## Repositories

| Repository | Contents |
|---|---|
| [hakios-xnu-kernel](https://github.com/oosexgang/hakios-xnu-kernel) | **common**: the kernel port, every common driver, the loader, user space, the tools, this documentation, and `devices/qemu` |
| [`hakios-metal/`](hakios-metal) | Metal's command model on the Adreno, through the kernel's GPU driver |
| [hakios-sm7325](https://github.com/oosexgang/hakios-sm7325) | POCO X5 Pro 5G: its defconfig, status, UEFI platform, firmware script, and its SoC's layer (Qualcomm SC7280 family) |
| [hakios-mt6768](https://github.com/oosexgang/hakios-mt6768) | Infinix Hot 20 (MediaTek Helio G85): an experimental port with its own loader. Not in this repository's manifest |
| [hakios-uefi](https://github.com/oosexgang/hakios-uefi) | the firmware that starts the loader: Mu-Silicium with HakiOS's boot path, banner and name, and HakiOS's U-Boot |
| [hackios-web](https://github.com/oosexgang/hackios-web) | the website |
| [hackios-xnu-userland](https://github.com/oosexgang/hackios-xnu-userland) | old: a pointer kept for its links. User space is `userland/` here |

How they fit: [the repositories](docs/porting/repositories.md).

## What you bring, and what is never here

Nothing of Apple's and no vendor's firmware is in these repositories. The Darwin user space, if you want it, you lay out yourself from an
IPSW you get yourself, and the firmware comes off your own phone; nothing is downloaded for you, decrypted or circumvented. Apple's
services (activation, Apple ID, iCloud, the App Store) are not supported and not a goal.
[What is in the repository, and what never is](docs/index.md#what-is-in-the-repository-and-what-never-is).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) and [COMMUNITY.md](COMMUNITY.md).

## License and legal

The XNU patch and the files derived from it are under the Apple Public Source License 2.0 ([LICENSE.APSL](LICENSE.APSL)), the rest under
MIT ([LICENSE](LICENSE)), as the file headers say. Third parties: [NOTICE](NOTICE),
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md), [COMPLIANCE.md](COMPLIANCE.md). What is and is not distributed: [LEGAL.md](LEGAL.md).
None of this is legal advice.

HakiOS is an independent research project. It is **not affiliated with or endorsed by Apple**; "Darwin", "iPhone", "XNU" and "Apple" are
named only to describe what the code works with. If you believe a file here infringes anyone's rights, open an issue and it will be
removed.

## Team

hakios is an experimental project focused on bringing darwin to android hardware. our goal is to make hakios free and accessible to everyone.

@oodze - founder, @netusd - advertising / ceo-dev, @wannqn - dev, @hxfuxyyXD - dev, Rhaenja Hun（杭润嘉） - developer / sponsor

tym sicilium for the sources!
