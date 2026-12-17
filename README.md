# HakiOS — Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`, SM8735)

English · [Русский](README.ru.md)

**iOS 16.5 (Apple's open-source Darwin / XNU 8796.121.2) running natively on Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`, Qualcomm SM8735, Adreno 825)** — 100% RAM-only via `fastboot boot`, nothing is flashed to the phone, and a reboot returns cleanly to Android.

## Onyx Port Highlights (verified on live hardware, 2026-12-17 — `v58–v59`)

| Subsystem | Status | Verified Details |
|---|---|---|
| **Boot & Loader** | Working | U-Boot (`onyx-boot.img`) → `xnuloader` → XNU 8796 (`hakios-kernel`) → `launchd` → `backboardd` (RT `THREAD_TIME_CONSTRAINT_POLICY`) → **iOS 16.5 SpringBoard**; 756-file pre-baked shader cache (`m2v-cache-a825`), **0 shutdown panic** (`ath12k` clean unload) |
| **Display (120 Hz + APPS SMMU Direct Scanout)** | Working | DPU v10 `VIG0` + **QSEED4 v3.4** (`1125×2436 → 1280×2772`) + **APPS SMMU Direct Scanout** (`fb_direct=1`, `smmu=1/0`, `12–14 µs` driver time, **0 CPU copies / 0 flicker / 0 SMMU faults**), triple-buffered `QuartzCore` via `swapWaitPoll` (**`dsids=3`**, **`gsync=0.00 ms`**); **108.6 avg / 110.5 med / 116.3 peak FPS** (`FB 110 med / 114 peak`), **98.7% `< 18 ms`**, up to **87.2% `< 10 ms`** |
| **GPU (Adreno 825, `gen8_6_0`)** | Working | `drivers/gpu/hakios.onyx_adreno.c` (**1150 MHz**, `adreno_speed=11`, `hub_clk=600 MHz`, **A8XX 6-bit LLCC**, **UBWC 87%+**, load + frame-budget governor `gpu_gov=1`) + `HakiosGPU` (pre-warmed O(1) `gKept` + **320 MB** background `spareThread` w/ 64 MB slots, `0` cold BO misses) + `metal2vulkan` (**128-slot `FastDrawCache` 85.4%+**, **`simple_end` 99.5%**, `Kept::draw_fast`, TLS `final_pass` 100%, `DontCare::Discarded`, `BatchOrderPolicy::Ends`) → Mesa Turnip (GMEM + 1-draw `LOAD_OP_LOAD` SYSMEM fast-path, IB coalescing, **`CB/sub = 1.08–1.16 med`**); **`GPU work` 3.57 ms avg / 4.40 ms max**, **0 GPU faults/hangs** |
| **Wi-Fi 7 (Qualcomm WCN7750 `peach`)** | Working | Linux 7.0.14 `ath12k` (`QCC2072` profile) over WPSS `PAS_ID=6`, APPS SMMU SID `0x1400`, hardware **MSI IRQ** (GIC SPI `768..799`), pinned to CPU 0 (`wifi_cpu=0`) — scan, WPA2-PSK 4-way handshake, CCMP, DHCP, live Safari browsing (`en0` + `HakiosWLAN`) |
| **CPU, Memory & Thermals** | Working | **7 cores** (6× Cortex-A720 + prime Cortex-X4, `bootcpu=1 cpus=7`), 4-domain EPSS (`cpufreq_main_mhz=2550`, `prime=2000`, `silver=1800`), LPDDR5X max RPMh vote (`ddr=2`, **55.3 GB/s**), **TSENS 39/39** (`thermal=1`, hysteresis GPU/CPU DVFS: **`gpu-2 72.0 °C med`**, **`cpu-2-0-1 78.5 °C med`**, **100% OPP 11**, 0 `thermal_stop`) |
| **Battery (TI BQ27Z561)** | Working | Native `IOPMPowerSource` via `TI BQ27Z561` (`0x55`, `battery=1`) — live SoC %, voltage, current, temperature |
| **Touchscreen (Novatek NT38771)** | Working | `drivers/input/hakios.onyx_touch.c` — CSOT firmware reload, pure THP streaming SPI (`1.42%` moves `> 13 ms`, `crc_bad=0`), adaptive 240+ Hz polling, `EINTR`-safe `inject.c` |
| **Hardware Buttons** | Working | `drivers/input/hakios.buttons.c` (`buttons_board=onyx`) — Power, Vol+, Vol− via SPMI arbiter v7 (`125 Hz`, `7 µs`/read) |

Full device documentation, SoC address map, and RAM-only boot guide: **[devices/onyx/README.md](devices/onyx/README.md)** · **[devices/onyx/device.conf](devices/onyx/device.conf)** · **[WIFI-BRINGUP.md](WIFI-BRINGUP.md)**.

### Quick Build & RAM-Only Boot

```bash
make onyx_defconfig
make kernel

EPOCH=$(date +%s)
python3 xnuloader/mkpayload.py -o run-onyx.bin \
  kernel=hakios-kernel \
  ramdisk=userland/root.apfs \
  --cmdline "rd=md0 bootcpu=1 cpus=7 cpufreq=1 ddr=2 gpu=1 adreno_speed=11 metal=1 metal_m2v=1 m2v_wcomp_sched=1 fb_direct=1 fb_measure=1 fb_hz=120 fb_ca_hz=120 ca_vbl=1 anim_max=1 buttons=1 buttons_board=onyx touchscreen=1 wifi=1 wifi_again=1 thermal=1 battery=1 launchd_quiet=1 wallpaper_freeze=1 loader_return_after=300 epoch=${EPOCH} caenv=CA_BACKDROP_SCALE=0p2 ca_metallib=/redwood/share/ca-share/QuartzCore-default.metallib"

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
