# Performance & First-Boot Optimization Plan (Onyx / SM8735)

Актуализировано по последнему штатному 3×-прогону (`1125×2436`) [`logs/release-2026-11-30/log-p0-fps-v7-4cpu.txt`](logs/release-2026-11-30/log-p0-fps-v7-4cpu.txt) (10 910 строк, **0 GPU faults/hangs**, **0 lost swaps**, **0 `backboardd` crashes**, **9 180 GPU GIC SPI IRQ**, **0 torn/close**, **0 `too late for the next scan`**, **0 `HostMemory` отказов**, **0 settle-повторов**) после внедрения шестой волны P0 (FPS + Старт) с `gpu_keep=2`.

---

## Итоги шестой волны P0 (FPS + Старт): `log-p0-fps-v6-4cpu.txt` → `log-p0-fps-v7-4cpu.txt`

В код интегрированы и проверены на устройстве в полном 3-минутном прогоне:
- `xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp`:
  - Исправлена маска версии QSEED в `dpuFlipProbe()`: `qseedMaj = (qseedVer >> 16) ? (qseedVer >> 16) : (qseedVer & 0xffffu)`. На SM8735 (`qseed=0x3004`, QSEED4 v3.4) активирован аппаратный скейлер **`hwscale=1125x2436->1280x2772(qseed=0x3004)`** + быстрая 64-байтная `ldp`/`stnp` копия строк (`fbCopyRowWC`) без повторных `settle`-проходов (`24 → 0`).
  - Добавлен чанковый `sysctl` `kern.hakios.sound_blob` (`loader_sound[3]`, 16 МБ) для выгрузки живого шейдерного кэша через `fastboot oem sound` при `m2v_cache_dump=1`.
- `userland/src/HakiosMetalCA.m` + `userland/build.sh`:
  - Откачен `TU_AUTOTUNE_ALGO=profiled` → штатный `bandwidth` (при сохранении `TU_AUTOTUNE_FLAGS=big_gmem` и патча **Turnip UBWC**).
  - **P0 (Старт):** снят живой кэш **360 файлов (`11 396 КБ`)** из `/private/var/tmp/m2v-u501` + `MESA_SHADER_CACHE_DIR` (`<m2v_cache>/mesa`), запечён со сжатием zlib в `userland/root.apfs` (`/redwood/share/m2v-cache-a825`, размер `root.apfs` вырос с 4.0 до 7.5 МБ). На старте `backboardd` кэш разворачивается в RAM за **`60.0 мс`**, сократив старт до первого кадра с **`53.5 с` → `27.0 с` (−26.5 с, −49.5%)**.
- `drivers/gpu/hakios.gpu.cpp`:
  - Добавлена гистограмма размеров новых GEM BO (`made_bins[6]`) и проверен SMMU-кэш `IOSurface` (`0 surf_hit` при `93 МБ` удержания → отключён по умолчанию `gpu_surf_cache=0`).
  - Подтверждено, что `gpu_keep=2` (обнуление переиспользуемых BO из `fKept`) полностью устранил `BV int 0x100` hang при `UBWC + bandwidth + big_gmem` (`9 180` GPU IRQ, `0` сбоев за 3 мин).

| Метрика (активные 5-сек окна `>= 20 FPS`) | `log-p0-fps-v6-4cpu.txt` (v6) | `log-p0-fps-v7-4cpu.txt` (v7) | Эффект |
|---|---:|---:|---|
| **Старт `launchd` → первый кадр `m2v`** | 53.5 с *(компиляция 51.4 с)* | **27.0 с** *(компиляция 25.0 с, seed 60.0 мс)* | **−26.5 с (−49.5% быстрее старт!)** |
| **Средний FPS** | 63.9 FPS *(23 окна)* | **76.7 FPS** *(20 окон: до 87–98 FPS)* | **+12.8 FPS (+20.0%!)** |
| **Пиковый FPS** | 100 FPS | **98 FPS** *(соседние окна 96 / 95 / 91 FPS)* | Стабильно ~90–98 FPS на активных сценах |
| **Всего кадров / сабмитов GPU за 3 мин** | 7 546 / 8 557 | **8 257 / 8 963** | **+711 кадров (+9.4%)** |
| **Render passes / draw calls (`metal2vulkan`)** | 89 119 / 952 319 *(F: 30 180)* | **102 419 / 908 183 *(F: 31 184)*** | **+14.9% render passes** (`p177 → p196`) |
| **Кадров `< 18 мс` (≥ 60 FPS)** | 74.4% (5 582 / 7 502) | **95.1% (7 348 / 7 729)** | **+20.7 п.п. (+1 766 плавных кадров!)** |
| **Длинных фризов `>= 35 мс`** | 76 | **38** | **−38 (−50.0%, вдвое меньше лагов!)** |
| **Аппаратный `fb_flip` + DPU скейлер** | `hwscale=off (qseed@a00=0x3004)` | **`hwscale=1125x2436->1280x2772 (qseed=0x3004)`** | **Активирован QSEED4 v3.4** |
| **Время в `MiniIOMobileFramebuffer`** (средн. / пик) | 1.00 мс / 1.32 мс (`24` settle) | **0.80 мс / 0.89 мс (`0` settle)** | **−20% средн. / −33% пик, 0 settle** |
| **`torn` / `close` / `too late for next scan`** | 0 / 0 / 0 | **0 / 0 / 0** | **0 разрывов, 0 промахов** |
| **Flush D-cache на сабмит (`HakiosGPU`)** | 1.36 МБ / 52 мкс | 1.84 МБ / 54 мкс | Сопоставимо (+15% пассов) |
| **Новые GEM BO (`made_tot` / `made_ms`)** | 2 206 / 800 мс *(пик kept 177 МБ)* | **1 388 / 579 мс** *(пик kept 132 МБ)* | **−37.1% аллокаций / −27.6% времени** *(98.8% ≤ 256 КБ)* |
| **Доля быстрых сабмитов GPU (`< 2 мс`)** | 6.4% (544 / 8 556) | **7.2% (647 / 8 963)** | **+0.8 п.п.** |
| **Время работы GPU на сабмит** (средн. / пик) | 9.40 мс / 13.83 мс | **5.91 мс / 9.70 мс** | **−3.49 мс (−37.1%!)** |
| **Ожидание GPU в `MiniIOMobileFramebuffer`** (средн. / пик) | 10.21 мс / 14.80 мс | **7.64 мс / 9.59 мс** | **−2.57 мс (−25.2%)** |
| **Ожидание GPU в `HakiosGPU` (`wait_us`)** (средн. / пик) | 9.69 мс / 13.90 мс | **5.88 мс / 9.70 мс** | **−3.81 мс (−39.3%!)** |
| **GPU IRQ (`GIC SPI 332`) / faults / hangs / lost swaps** | 8 678 / 0 / 0 / 0 | **9 180 / 0 / 0 / 0** | **100% стабильно (`gpu_keep=2`)** |

---

## Диагноз по `log-p0-fps-v7-4cpu.txt`: главные выводы для v8

1. **Прорыв по FPS, плавности и времени GPU:**
   - Средний FPS вырос с `63.9` до **`76.7 FPS` (+20%)**, доля кадров `< 18 мс` (≥ 60 FPS) взлетела с `74.4%` до **`95.1%`**, а длинные фризы `>= 35 мс` сократились **ровно вдвое (`76 → 38`)**.
   - Среднее время работы GPU на сабмит упало с `9.40` до **`5.91 мс` (−37.1%)**, а пиковое — с `13.83` до **`9.70 мс`**.
2. **`gpu_keep=2` решил проблему `BV int 0x100` hang:**
   - При первом прогоне `v7` без `gpu_keep=2` best-fit переиспользование необнулённого BO привело к `BV int 0x100` hang на 58-й секунде (плюс `gpu_recover=1` не смог восстановить GPU). С `gpu_keep=2` полный 3-минутный прогон прошёл чисто (**9 180 IRQ, 0 faults/hangs**). Нужно закрепить `gGPUKeep = 2` по умолчанию в коде и починить реальный сброс GPU в `gpu_recover=1`.
3. **98.8% всех новых GEM BO (`1 372` из `1 388`) — мелкие буферы `≤ 256 КБ`:**
   - Гистограмма `made_bins`: `[<=16K: 867, <=64K: 171, <=256K: 334, <=1M: 2, <=4M: 0, >4M: 14]`.
   - Практически все 579 мс kernel-аллокаций и SMMU-маппингов уходят на мелкие командные/стейджинг буферы.
4. **Оставшиеся узкие места на пути к 90–100+ FPS среднему:**
   - **`MiniIOMobileFramebuffer`** при активном DPU QSEED4 всё ещё тратит **`0.80 мс` × 3 ядра** на `fbCopyRowWC` (`1125×2436×4 = 10.9 МБ/кадр` в `cont_splash`).
   - **`25.0` IB/сабмит** (`224 078` command buffers на `8 963` сабмитов) и **`1.84 МБ/сабмит`** D-cache flush (`54 мкс`).
   - **Старт `27.0 с`:** кэш `m2v-cache-a825` покрывал `p131` (360 файлов), а в полном прогоне `backboardd` докомпилировал до `p196` (~25 с).

---

## Часть 1. Новые P0 (Стабильность + FPS) для v8 по результатам `log-p0-fps-v7-4cpu.txt`

### 1. [Новый P0 — Стабильность по умолчанию] Закрепить `gGPUKeep = 2` по умолчанию и починить `gpu_recover=1` (`hakios.gpu.cpp`, `hakios.onyx_adreno.c`)
- Сделать `gGPUKeep = 2` значением по умолчанию в `drivers/gpu/hakios.gpu.cpp` (либо обнулять `fKept` BO при переиспользовании для best-fit / `<= 256 КБ`), чтобы `BV int 0x100` hang не возникал без ручного boot-arg `gpu_keep=2`.
- В `drivers/gpu/hakios.onyx_adreno.c` починить `gpu_recover=1`: при `adreno: gpu: no answer` выполнять реальный GMU/soft reset Adreno 825 и продвигать зависший fence, чтобы `backboardd` никогда не зависал навсегда (включая переходы Power/Lock).

### 2. [Новый P0 — FPS] Быстрый пул / sub-allocator для мелких GEM BO `≤ 256 КБ` (`drivers/gpu/hakios.gpu.cpp`)
- **98.8%** (`1 372 / 1 388`) новых BO в 3-минутном прогоне — это `≤ 256 КБ` (`<=16K: 867`, `<=64K: 171`, `<=256K: 334`), на которые ушло `579 мс` (`~417 мкс` на каждый BO из-за `IOBufferMemoryDescriptor` + SMMU map + TLB invalidate).
- Добавить выделенные быстрые бакеты в `fKept` (или предмапленный slab-пул на 16/64/256 КБ) с немедленным возвратом без `hakios_gpu_mapped()` TLB flush.
- Ожидаемый эффект: срез `made_ms` с `579 мс → < 80 мс`, уменьшение оставшихся `38` фризов `>= 35 мс`.

### 3. [Новый P0 — FPS] Срезать `MiniIOMobileFramebuffer` `0.80 мс → < 0.25 мс` и проверить `tu_cmd_buffer` `disable_gmem` (`MiniIOMobileFramebuffer.cpp`, `tu_cmd_buffer.cc`)
- В `MiniIOMobileFramebuffer.cpp`: при `hwscale=1` сейчас копируется полный кадр `10.9 МБ` через 3 потока CPU (`fb_threads=3`). Проверить:
  1. Zero-copy direct scanout из физически-смежного `IOSurface` (или dirty-rect копирование только изменившихся строк).
  2. Снижение `fb_threads=2` при `hwscale=1` (чтобы оставлять 2 из 4 ядер свободными для `backboardd` + `SpringBoard`).
- В `tu_cmd_buffer.cc` / `metal2vulkan`: проверить долю `disable_gmem` из-за `VK_EXT_attachment_feedback_loop_layout` и возможность уменьшения числа IB/сабмит (`25.0` IB/сабмит).
- Ожидаемый эффект: средний FPS **`76.7 → 85–95+ FPS`**, пик **`105–120 FPS`**, доля `< 18 мс` **> 97%**.

### 4. [P1 / Исследование] Диагностика `bootcpu=7` (Cortex-X4) и `cpus=5..6`
- Снять ранний лог/причину ребута при `bootcpu=7` (`cpufreq_skip_prime=1`, проверка GIC redistributor / PSCI bringup для `cpu@700` и `cpu@200`), чтобы разблокировать 5–6 ядер для `backboardd` + `SpringBoard`.

---

## Часть 2. Изменения для ускорения первого запуска (обои, первый отклик тача и кнопок)

### 1. [P0 Старт — ВЫПОЛНЕНО (−26.5 с), расширение] Дособрать `m2v-cache-a825` до `p196+`
- Базовый кэш `360` файлов (`11.4 МБ → 7.5 МБ` в `root.apfs`) уже ускорил старт с **`53.5 с` → `27.0 с`**.
- Снять расширенный дамп `m2v_cache_dump=1` после 105-секундного прогрева с жестами и приложениями (`p196+`), чтобы убрать оставшиеся `~25 с` докомпиляции и стартовые статтеры.

### 2. [P0/P1 Старт] Убрать искусственные задержки старта (**экономия: ещё −12…−16 секунд**)
- Убрать `sb_delay=8` из cmdline (или поставить `sb_delay=0..1`).
- В `userland/src/init.c:main()`: запускать 36 самотестов (`test_files`, `test_writable`, `test_memory` 64 МБ, `test_processes`, `test_time`) только при `init_selftest=1`.
- В `drivers/input/hakios.onyx_touch.c`: снизить `start_delay` с `5` до `0..1` с.
- В `userland/src/inject.c`: снизить `usleep(1500000)` до `usleep(200000)` и шаг опроса `made->opened` со 100 мс до 10 мс.
- В `drivers/input/hakios.buttons.c`: ускорить опрос SPMI с 16 мс до 8 мс.
- Убрать дублирование `debug=0x8` в cmdline.

---

## Сводная дорожная карта (актуальная после `log-p0-fps-v7-4cpu.txt`)

| Приоритет | Изменение | Файл / место | Ожидаемый эффект |
|---|---|---|---|
| **P0 (Стабильность)** | Закрепить `gGPUKeep = 2` по умолчанию + починить реальный GMU/soft reset в `gpu_recover=1` | `hakios.gpu.cpp`, `hakios.onyx_adreno.c` | **0 зависаний** без ручного boot-arg и безопасное восстановление GPU |
| **P0 (FPS)** | Быстрый пул / sub-allocator для мелких GEM BO `≤ 256 КБ` (98.8% всех аллокаций) | `drivers/gpu/hakios.gpu.cpp` | Срез `made_ms` **579 мс → < 80 мс**, меньше фризов `>= 35 мс` |
| **P0 (FPS)** | Direct scanout / dirty-rect в `MiniIOMobileFramebuffer` + `tu_cmd_buffer` `disable_gmem` | `MiniIOMobileFramebuffer.cpp`, `tu_cmd_buffer.cc` | Срез FB **0.80 мс → < 0.25 мс**, средний FPS **→ 85–95+ FPS** |
| **P0 (Старт)** | Расширить `m2v-cache-a825` до `p196+` + убрать `sb_delay=8`, `init.c` 36 тестов, `touch_delay=5` | `userland/m2v-cache-a825/`, `init.c`, `inject.c`, `hakios.onyx_touch.c` | Старт до обоев **27 с → < 10 с** |
| **P1 (FPS)** | Диагностика `bootcpu=7` (Cortex-X4) / `cpus=5..6` с `cpufreq_skip_prime=1` | `psci_smp.c`, `hakios.cpufreq.c` | Разгрузка `backboardd` и `SpringBoard` |
| **P2 (Плавность)** | Нативный QUPv3 SE4 GPI SPI (19.2 МГц) вместо bitbang | `hakios.onyx_touch.c` | Честные 250 Гц тача при < 0.5% CPU |
