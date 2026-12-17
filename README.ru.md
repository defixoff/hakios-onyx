# HakiOS — Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`, SM8735)

[English](README.md) · Русский

**iOS 16.5 (открытое ядро Apple Darwin / XNU 8796.121.2), работающая нативно на Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`, Qualcomm SM8735, Adreno 825)** — запуск полностью **в RAM** через `fastboot boot`, на телефон ничего не прошивается, обычная перезагрузка возвращает Android.

## Основные достижения порта Onyx (проверено на реальном устройстве, 2026-12-17 — `v58–v59`)

| Подсистема | Статус | Подробности |
|---|---|---|
| **Загрузка и загрузчик** | Работает | U-Boot (`onyx-boot.img`) → `xnuloader` → XNU 8796 (`hakios-kernel`) → `launchd` → `backboardd` (RT `THREAD_TIME_CONSTRAINT_POLICY`) → **iOS 16.5 SpringBoard**; 756-файловый предзапечённый кэш шейдеров (`m2v-cache-a825`), **0 shutdown panic** (чистая выгрузка `ath12k`) |
| **Экран (120 Гц + APPS SMMU Direct Scanout)** | Работает | DPU v10 `VIG0` + аппаратный скейлер **QSEED4 v3.4** (`1125×2436 → 1280×2772`) + **APPS SMMU Direct Scanout** (`fb_direct=1`, `smmu=1/0`, `12–14 мкс`, **0 CPU-копий / 0 мерцаний / 0 SMMU faults**), 3-буферный `QuartzCore` через `swapWaitPoll` (**`dsids=3`**, **`gsync=0.00 мс`**); **108.6 ср. / 110.5 мед. / 116.3 пик FPS** (`FB 110 мед. / 114 пик`), **98.7% `< 18 мс`**, до **87.2% `< 10 мс`** |
| **GPU (Adreno 825, `gen8_6_0`)** | Работает | `drivers/gpu/hakios.onyx_adreno.c` (**1150 МГц**, `adreno_speed=11`, `hub_clk=600 МГц`, **6-bit A8XX LLCC**, **UBWC 87%+**, динамический governor `gpu_gov=1`) + `HakiosGPU` (прогретый O(1) пул `gKept` + **320 МБ** фоновый `spareThread` со слотами 64 МБ, `0` промахов `>4M`) + `metal2vulkan` (**128-слотовый `FastDrawCache` 85.4%+**, **`simple_end` 99.5%**, `Kept::draw_fast`, TLS `final_pass` 100%, `DontCare::Discarded`, `BatchOrderPolicy::Ends`) → Mesa Turnip (GMEM + 1-draw `LOAD_OP_LOAD` SYSMEM fast-path, слияние IB, **`CB/sub = 1.08–1.16 мед.`**); **`GPU work` 3.57 мс ср. / 4.40 мс макс.**, **0 GPU faults/hangs** |
| **Wi-Fi 7 (Qualcomm WCN7750 `peach`)** | Работает | Linux 7.0.14 `ath12k` (`QCC2072` профиль) через WPSS `PAS_ID=6`, APPS SMMU SID `0x1400`, аппаратные **MSI IRQ** (GIC SPI `768..799`), изоляция на CPU 0 (`wifi_cpu=0`) — скан, WPA2-PSK 4-way handshake, CCMP, DHCP, интернет в Safari (`en0` + `HakiosWLAN`) |
| **CPU, память и термоконтроль** | Работает | **7 ядер** (6× Cortex-A720 + prime Cortex-X4, `bootcpu=1 cpus=7`), 4-доменный EPSS (`cpufreq_main_mhz=2550`, `prime=2000`, `silver=1800`), LPDDR5X макс. RPMh vote (`ddr=2`, **55.3 ГБ/с**), **TSENS 39/39** (`thermal=1`, DVFS с гистерезисом: **`gpu-2 72.0 °C мед.`**, **`cpu-2-0-1 78.5 °C мед.`**, **100% OPP 11**, 0 `thermal_stop`) |
| **Батарея (TI BQ27Z561)** | Работает | Нативный `IOPMPowerSource` через `TI BQ27Z561` (`0x55`, `battery=1`) — заряд %, напряжение, ток, температура |
| **Тачскрин (Novatek NT38771)** | Работает | `drivers/input/hakios.onyx_touch.c` — автозаливка прошивки CSOT, чистый THP streaming SPI (`1.42%` moves `> 13 мс`, `crc_bad=0`), адаптивный опрос 240+ Гц, `EINTR`-безопасный `inject.c` |
| **Аппаратные кнопки** | Работает | `drivers/input/hakios.buttons.c` (`buttons_board=onyx`) — Power, Vol+, Vol− через SPMI arbiter v7 (`125 Гц`, `7 мкс`/чтение) |

Подробная документация устройства, карта адресов SoC и руководство по запуску: **[devices/onyx/README.md](devices/onyx/README.md)** · **[devices/onyx/device.conf](devices/onyx/device.conf)** · **[WIFI-BRINGUP.md](WIFI-BRINGUP.md)**.

### Быстрая сборка и запуск из RAM

```bash
make onyx_defconfig
make kernel

EPOCH=$(date +%s)
python3 xnuloader/mkpayload.py -o run-onyx.bin \
  kernel=hakios-kernel \
  ramdisk=userland/root.apfs \
  --cmdline "rd=md0 bootcpu=1 cpus=7 cpufreq=1 ddr=2 gpu=1 adreno_speed=11 metal=1 metal_m2v=1 m2v_wcomp_sched=1 fb_direct=1 fb_measure=1 fb_hz=120 fb_ca_hz=120 ca_vbl=1 anim_max=1 buttons=1 buttons_board=onyx touchscreen=1 wifi=1 wifi_again=1 thermal=1 battery=1 launchd_quiet=1 wallpaper_freeze=1 loader_return_after=300 epoch=${EPOCH} caenv=CA_BACKDROP_SCALE=0p2 ca_metallib=/redwood/share/ca-share/QuartzCore-default.metallib"

fastboot boot onyx-boot.img          # подождать ~6с до product: xnuloader
fastboot oem ramdisk
fastboot stage userland/system.apfs
fastboot stage run-onyx.bin
fastboot oem run
```

> **Важно:**
> - Не передавайте `metal_all=1` (вызывает циклический `SIGABRT` в `SpringBoard` из-за отсутствующей `SiriUICore.framework/default.metallib`).
> - Не выполняйте `fastboot reboot-bootloader` из `xnuloader` (на `onyx` это перезагружает устройство в Android).
> - Длина `cmdline` строго `≤ 490` байт (из-за префикса `xnuloader` и лимита `BOOT_LINE_LENGTH = 608` байт).
---

## О проекте HakiOS

**Открытое ядро Apple Darwin (XNU, `xnu-8796.121.2`) на Android-смартфонах**: собственный загрузчик (`xnuloader`), драйверы, система конфигураций и версионирования. Это исследовательский стенд, а не прошивка — по умолчанию всё работает в RAM, и перезагрузка возвращает смартфон в Android.

Документация: [docs/](docs/index.md) · [docs/ru/](docs/ru/notes.md).

## Что приносите вы, и чего здесь никогда нет

В этом репозитории нет файлов Apple и нет проприетарных прошивок вендоров. Образ пользовательского пространства Darwin (`system.apfs`) вы собираете самостоятельно из IPSW, а прошивки GPU/тачскрина (`fw/gen80600_gmu.bin`, `fw/gen80000_sqe.fw`, `fw/gen80000_aqe.fw`, `fw/gen80000_zap.mbn`, `fw/novatek_nt38771_o10u_fw_csot.bin`) извлекаете со своего устройства. Сервисы Apple (активация, Apple ID, iCloud, App Store) не поддерживаются и не являются целью проекта.

## Лицензии и правовая информация

Патч XNU и производные от него файлы распространяются под Apple Public Source License 2.0 ([LICENSE.APSL](LICENSE.APSL)), остальной код — под MIT ([LICENSE](LICENSE)). Сторонние компоненты: [NOTICE](NOTICE), [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md), [COMPLIANCE.md](COMPLIANCE.md), [LEGAL.md](LEGAL.md).

HakiOS — независимый исследовательский проект, **не связанный с Apple и не одобренный Apple**.

## Авторы и благодарности

- Порт `onyx` (SM8735 / Adreno 825): **DEF1X**
- Основа [HakiOS](https://github.com/oosexgang/hakios-xnu-kernel): `@oodze`, `@netusd`, `@wannqn`, `@hxfuxyyXD`, Rhaenja Hun (杭润嘉), `hakios-metroid-sm8735`, Mesa Turnip (`a8xx` / `gen8_6_0`), `metal2vulkan`.
