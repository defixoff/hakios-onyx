# HakiOS — Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`, SM8735)

[English](README.md) · Русский

**iOS 16.5 (открытое ядро Apple Darwin / XNU 8796.121.2), работающая нативно на Xiaomi Redmi Turbo 4 Pro / POCO F7 (`onyx`, Qualcomm SM8735, Adreno 825)** — запуск полностью **в RAM** через `fastboot boot`, на телефон ничего не прошивается, обычная перезагрузка возвращает Android.

## Основные достижения порта Onyx (проверено на реальном устройстве, 2026-12-06 — `v17`)

| Подсистема | Статус | Подробности |
|---|---|---|
| **Загрузка и загрузчик** | Работает | U-Boot (`onyx-boot.img`) → `xnuloader` → XNU 8796 (`hakios-kernel`) → `launchd` → `backboardd` → **рабочий стол iOS 16.5 SpringBoard**; 756-файловый предзапечённый кэш шейдеров (`m2v-cache-a825`, старт ~31 с) |
| **GPU (Adreno 825, `gen8_6_0`)** | Работает | `drivers/gpu/hakios.onyx_adreno.c` (**1150 MHz**, `adreno_speed=11`, **`hub_clk=600 MHz`**, **LLCC**, **UBWC**) + `HakiosGPU` (O(1) BO-корзины, 15 мкс IRQ микро-спин) + `metal2vulkan` → Mesa Turnip (**100% GMEM** через `prefer_gmem` + `big_gmem,tune_small`); **пик `GPU work` 10.28 мс**, **0 GPU faults/hangs** (`9 341` IRQ, 86 мс GMU+GX+RSCC recovery) |
| **Экран (120 Гц + QSEED4 + 0 мерцаний)** | Работает | DPU v10 `VIG0` + аппаратный скейлер **QSEED4 v3.4** (`1125×2436 → 1280×2772`), тройная буферизация `cont_splash` (`fb_flip=1 fb_hwscale=1 fb_direct=0`, **`fb_threads=6`**, `832 мкс` ср. / `918 мкс` пик, **0 мерцаний / 0 тиринга**); **66.4 ср. FPS** (`8 153` кадров за 3 мин, **82.7% `< 18 мс`**, всего `46` кадров `>= 35 мс`) |
| **CPU и память** | Работает | **7 ядер**: 6× Cortex-A720 + prime **Cortex-X4** (`bootcpu=1 cpus=7 small_cores=0`), 4-доменный EPSS SM8735 (`drivers/power/hakios.cpufreq.c`, **2016 / 2803 / 2956–3206 / 3014 MHz**), LPDDR5X макс. RPMh vote (`ddr=2`, **55.3 ГБ/с**) |
| **Тачскрин (Novatek NT38771)** | Работает | `drivers/input/hakios.onyx_touch.c` — автоперезагрузка прошивки CSOT при тёплых ребутах, **двухфазное чтение заголовка 16 Б + развёрнутый 8× регистровый SPI** + адаптивный опрос **до 250 Гц** (**7 мс** ср. задержка, `crc_bad=0`, TE/GPIO78 сохранён), `EINTR`-безопасный `inject.c` |
| **Аппаратные кнопки** | Работает | `drivers/input/hakios.buttons.c` (`buttons_board=onyx`) — Power, Vol+, Vol- через SPMI arbiter v7 (`125 Гц`, `7 мкс`/чтение) |

Подробная документация устройства, карта адресов SoC и руководство по запуску: **[devices/onyx/README.md](devices/onyx/README.md)** · **[devices/onyx/device.conf](devices/onyx/device.conf)**.

### Быстрая сборка и запуск из RAM

```bash
make onyx_defconfig
make kernel

EPOCH=$(date +%s)
python3 xnuloader/mkpayload.py -o run-onyx.bin \
  kernel=hakios-kernel \
  ramdisk=userland/root.apfs \
  --cmdline "rd=md0 bootcpu=1 cpus=7 small_cores=0 cpufreq=1 ddr=2 fb_flip=1 fb_hwscale=1 fb_direct=0 fb_threads=6 gpu_hub_mhz=600 tu_autotune_algo=prefer_gmem tu_autotune_flags=big_gmem,tune_small tu_big_gmem=2 loader_return_after=300 epoch=${EPOCH} gpu=1 adreno_speed=11 metal=1 metal_m2v=1 gpu_recover=1 anim_max=1 fb_hz=120 fb_ca_hz=120 ca_metallib=/redwood/share/ca-share/QuartzCore-default.metallib buttons=1 buttons_board=onyx touchscreen=1"

fastboot boot onyx-boot.img          # подождать ~6с до product: xnuloader
fastboot oem ramdisk
fastboot stage userland/system.apfs
fastboot stage run-onyx.bin
fastboot oem run
```

> **Важно:**
> - Не передавайте `metal_all=1` (вызывает циклический `SIGABRT` в `SpringBoard` из-за отсутствующей `SiriUICore.framework/default.metallib`).
> - Не выполняйте `fastboot reboot-bootloader` из `xnuloader` (на `onyx` это перезагружает устройство в Android).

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
