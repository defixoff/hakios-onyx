# Performance & First-Boot Optimization Plan (Onyx / SM8735)

Актуализировано по последнему 3×-прогону (`1125×2436`) [`logs/release-2026-11-30/log-p0-fps-v8-4cpu.txt`](logs/release-2026-11-30/log-p0-fps-v8-4cpu.txt) (11 046 строк, **0 GPU faults/hangs**, **0 lost swaps**, **0 `backboardd` crashes**, **9 276 GPU GIC SPI IRQ**, **0 torn/close**, **0 `too late for the next scan`**, **0 `not taken`**, **8 047 / 8 051 (99.95%) Zero-copy Direct Scanout** за **9 мкс**, пиковый FPS **104 FPS**) в сравнении с эталоном `v7` [`logs/release-2026-11-30/log-p0-fps-v7-4cpu.txt`](logs/release-2026-11-30/log-p0-fps-v7-4cpu.txt).

---

## Итоги седьмой волны P0 (FPS + Стабильность): `log-p0-fps-v7-4cpu.txt` → `log-p0-fps-v8-4cpu.txt`

В код интегрированы и проверены на устройстве в полном 3-минутном прогоне:
- `xnu/files/iokit/Kernel/MiniIOSurface.{h,cpp}` + `MiniIOMobileFramebuffer.cpp`:
  - **Zero-copy Direct Scanout (`fb_direct=1`):** оба полноэкранных swapchain `IOSurface` (`1125×2436 'BGRA'`) выделяются напрямую из слотов 1 и 2 `cont_splash_region` (`0xfd600000` / `0xfe400000`, `kIOMapWriteCombineCache`) и сканируются DPU `VIG0` + QSEED4 без `dc civac` и `fbCopyRowWC` (`8 047 / 8 051` кадров = **99.95%**). Время в драйвере FB упало в **88× (`796 мкс → 9 мкс`)**, пиковый FPS вырос до **`104 FPS`**.
- `drivers/gpu/hakios.gpu.cpp`:
  - Закреплён `gGPUKeep = 2` по умолчанию, поднят `GPU_SUBMIT_CMDS` со `128 → 512` (массивы сабмита перенесены со стека ядра в `HakiosGPUUserClient`), добавлен `gpu_slab=1` (`GPU_KEPT=1024`), поднят `GPU_PUSH_AGAIN_MS` (`100 → 250 мс`, объём flush снижен `1.87 → 1.68 МБ/sub`).
- `drivers/gpu/hakios.onyx_adreno.c`:
  - Реализован `hakios_gpu_recover()` (GX collapse + GMU re-grant + `step_core_start()` + продвижение fence), `GPUCC_HUB_DIV = 0` (`hub_clk = 400 MHz`, `gpu_hub_mhz=400`), батчинг SMMU TLB flush (`gpu_tlb_batch=1`) и 2 МБ `PTE_BLOCK` (`hakios_gpu_map_range`, `gpu_smmu_2m=1`).
- `xnu-deps/build/mesa-a8xx/mesa/src/freedreno/vulkan/tu_cmd_buffer.cc`:
  - Уточнён `tu_pipeline_update_rp_state()` (отключение GMEM только при совпадении флага пайплайна и `subpass->feedback_loop_*`) + добавлена телеметрия `turnip: rp_mode`.

| Метрика (активные 5-сек окна `>= 20 FPS`) | `log-p0-fps-v7-4cpu.txt` (v7) | `log-p0-fps-v8-4cpu.txt` (v8) | Эффект |
|---|---:|---:|---|
| **Стабильность** (`faults / hangs / not taken / crashes / lost / missed`) | `0 / 0 / 0 / 0 / 0 / 0` | **`0 / 0 / 0 / 0 / 0 / 0`** | **100% стабильно**, `9 276` GPU IRQ |
| **Zero-copy Direct Scanout (`fb_direct=1`)** | `0 / 8 257` | **`8 047 / 8 051` (99.95%)** | Оба swapchain `IOSurface` в `cont_splash` |
| **Время в `MiniIOMobileFramebuffer`** (средн. / пик) | `796 мкс` / `889 мкс` | **`9 мкс` / `14 мкс`** | **−98.9% (в 88× быстрее!)**, 0 копий |
| **Пиковый FPS** | `98 FPS` (`98 / 96 / 95`) | **`104 FPS` (`104 / 103 / 99`)** | **Пробит барьер 100 FPS на 3×!** |
| **Средний FPS** | **76.7 FPS** *(20 окон)* | `68.4 FPS` *(23 окна)* | Тяжелее сцены (`+50k` draws) + `71.8%` SYSMEM |
| **Доля быстрых сабмитов GPU (`< 2 мс`)** | `7.2%` (`647 / 8 963`) | **`10.5%` (`965 / 9 197`)** | **+3.3 п.п.** |
| **Flush D-cache на сабмит (`HakiosGPU`)** | `1.87 МБ` / `57.7 мкс` | **`1.68 МБ`** / `60.3 мкс` | **−10.2% объёма flush** |
| **Новые GEM BO (`made_tot` / `made_ms`)** | `1 388` / `579.5 мс` | `2 665` / `910.5 мс` *(kept hits `3 034`)* | Проверить `gpu_slab=0` vs `1` |
| **Время работы GPU на сабмит** (средн. / пик) | `7.40 мс` / `9.70 мс` | `8.30 мс` / `13.15 мс` | Главный узкий узел: **71.8% SYSMEM** |
| **`GPUCC_HUB_DIV` (`hub_clk`)** | `300 MHz` | **`400 MHz`** (`hub_div=0`) | Работает стабильно |
| **Turnip GMEM vs SYSMEM** *(новая телеметрия)* | *(не измерялось)* | **`gmem=27 677` / `sysmem_auto=70 323` (`sysmem_fb=0`)** | **71.8% пассов в SYSMEM от `tu_autotune`!** |

### Главные выводы по `log-p0-fps-v8-4cpu.txt` и `log-p0-fps-v8b-4cpu.txt` (`tu_debug=gmem` + `gpu_slab=0`)

- **Прогон `v8b` ([`log-p0-fps-v8b-4cpu.txt`](logs/release-2026-11-30/log-p0-fps-v8b-4cpu.txt), 10 838 строк, 0 ошибок, 8 154 IRQ):**
  - Пиковый FPS: **`105 FPS`** (`fb_direct=1`: `7 217 / 7 231`, драйвер FB **`10 мкс`** средн. / `16 мкс` пик).
  - Средний FPS: **`62.5 FPS`** (против `68.4` в `v8` и `76.7` в `v7`), `GPU work`: `8.07 мс` средн. / `14.39 мс` пик.
  - **`gpu_slab=0`** снизил `made_tot` с `2 665 → 1 664` (`910 → 838 мс`) и `flush` до **`1.52 МБ / 52.7 мкс`** (`−19%` к `v7`).
  - **Вывод по `tu_debug=gmem`:** принудительный GMEM на 100% пассов **ухудшил** средний FPS (`68.4 → 62.5`) и пик GPU work (`13.15 → 14.39 мс`) — штатный `TU_AUTOTUNE_ALGO=bandwidth` + `big_gmem` оптимальнее для мелких пассов CoreAnimation. `tu_debug=gmem` не включать.
1. **Zero-copy Direct Scanout (`fb_direct=1`) полностью решил узкое место FB:** `796 → 9–10 мкс`, 0 `dc civac`, 0 CPU-копий, пик вырос до **104–105 FPS**.
2. **Причина роста `peak GPU work` в `v8/v8b` (`9.70 → 13.15 мс`) — проверить A/B:** `fb_direct=0` vs `fb_direct=1` и `gpu_hub_mhz=300` vs `400` (возможно `cont_splash` не кэшируется в LLCC/SLC или конкурирует с DPU за банк DDR).
3. **`smmu_2m_blocks = 0` из-за 16 КБ сдвига `PAGE_SIZE`:** пиксели `IOSurface` начинаются с `0xfd604000` (`+16 КБ`), а IOVA выравнивается по 2 МБ (`+0 КБ`), поэтому `(iova + off) & 0x1fffff` и `(phys + off) & 0x1fffff` никогда не совпадают.
4. **Следующий тест для 110–120 FPS — `fbscale=2` (`/tmp/run-v8-fb2.bin`, P0 #4):** `750×1624` + QSEED4 `hwscale=1` + `fb_direct=1` (в 2.25× меньше пикселей для GPU).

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

## Часть 1. Новые P0 (цель 110–120 FPS) для v9 по результатам `v8` / `v8b`

После `v8` драйвер дисплея больше не является узким местом (**`9 мкс`** вместо `796 мкс` благодаря `fb_direct=1`, пик **`104–105 FPS`**), а стабильность закреплена (`gGPUKeep=2`, `GPU_SUBMIT_CMDS=512`, `gpu_recover=1`, `gpu_tlb_batch=1`, `hub_clk=400 MHz`). Главный фокус для `v9` — снять оставшиеся 3–4 мс с `GPU work` (`7.4–8.3 мс → 3.5–5.5 мс`) и убрать просадку среднего FPS:

### 1. [P0 — GPU / Главный резерв] Проверить `fbscale=2` (`750×1624`) / `900×1948` с QSEED4 `hwscale=1` + `fb_direct=1`
- Аппаратный скейлер DPU QSEED4 v3.4 (`hwscale=1`) + Direct Scanout (`fb_direct=1`, 9 мкс) бесплатно растягивают любой вход в `1280×2772`.
- Готовый payload `/tmp/run-v8-fb2.bin` (`fbscale=2`, `1.22 Мпикс` — в **2.25×** меньше пикселей, чем `1125×2436`) или промежуточный `900×1948` (`1.75 Мпикс`, в **1.56×** меньше) должен срезать `GPU work` до **~3.5–5.0 мс** и вывести на **110–120 FPS**.

### 2. [P0 — GPU / A/B-диагностика `v7` vs `v8`] Выяснить причину роста `peak GPU work` (`9.70 → 13.15 мс`) в `v8`
- Прогнать A/B-сравнение на 3× (`1125×2436`) с `gpu_slab=0`:
  1. `fb_direct=0` vs `fb_direct=1` — проверить, кэшируется ли `cont_splash_region` (`0xfd600000`) в 6 МБ **LLCC/SLC** так же, как обычная DRAM (или конкурирует с DPU `VIG0` за тот же банк DDR).
  2. `gpu_hub_mhz=300` vs `gpu_hub_mhz=400` vs `gpu_hub_mhz=600` — замерить реальное влияние `GPUCC_HUB_DIV` на `GPU work`.
- Если причина в отсутствии LLCC на `cont_splash`, выделить физически смежные `< 4 ГБ` DRAM-буферы (`IOBufferMemoryDescriptor::inTaskWithPhysicalMask`) либо вернуть `fb_direct=1` только для `fbscale=2`.

### 3. [P0 — GPU / Turnip `tu_autotune`] Точечный тюнинг `tu_autotune` вместо глобального `tu_debug=gmem`
- Телеметрия `v8` показала: `sysmem_fb = 0`, но **`71.8%` пассов (`70 323 / 98 000`) уходят в SYSMEM по решению `tu_autotune`**, а глобальный `tu_debug=gmem` (`v8b`) замедлил мелкие однопроходные пассы (`68.4 → 62.5 FPS`).
- **План:** добавить в `tu_autotune.cc` порог по размеру render area / числу draw calls, чтобы крупные полноэкранные пассы (`1125×2436` с overdraw/blur) гарантированно шли в 2.4 МБ GMEM, а мелкие однопроходные пассы оставались в SYSMEM.

### 4. [P0 — GPU HW: SMMU 2 МБ `PTE_BLOCK`] Починить выравнивание IOVA под сдвиг `PAGE_SIZE` (`hakios.onyx_adreno.c`, `MiniIOSurface.cpp`)
- В `v8` `smmu_2m_blocks = 0`, потому что пиксели `IOSurface` начинаются с `0xfd604000` (`+16 КБ` после `minisurf_shared`), а IOVA выравнивается по 2 МБ (`+0 КБ`), из-за чего `((address + off) | (phys + off)) & 0x1fffff` никогда не равен `0`.
- **План:** в `MiniIOSurface.cpp` размещать `minisurf_shared` в конце 14 МБ слота (`slotPhys + slotSize - PAGE_SIZE`), чтобы пиксели начинались ровно с `0xfd600000` / `0xfe400000` (2 МБ-выровнены), либо в `hakios_gpu_address()` выравнивать IOVA с сохранением `phys & 0x1fffff`.

### 5. [P0 — CPU/GPU стык] Закрепить `gGPUSlab = 0` по умолчанию и оптимизировать `fKept` (`hakios.gpu.cpp`)
- В `v8b` `gpu_slab=0` сократил `made_tot` с `2 665 → 1 664` и D-cache flush до **`1.52 МБ / 52.7 мкс`** (`−19%` к `v7`).
- Закрепить `gGPUSlab = 0` по умолчанию (чтобы не раздувать 4 КБ BO в 16 КБ и не тратить время на лишний `bzero`), сохранив `GPU_KEPT=1024`, `GPU_SUBMIT_CMDS=512` и `GPU_PUSH_AGAIN_MS=250`.

### 6. [P1 / Исследование] Диагностика `bootcpu=7` (Cortex-X4) и `cpus=5..6`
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

## Сводная дорожная карта (актуальная после `log-p0-fps-v8-4cpu.txt`)

| Приоритет | Изменение | Файл / место | Статус / ожидаемый эффект |
|---|---|---|---|
| **P0 (Стабильность)** | Закрепить `gGPUKeep = 2`, поднять `GPU_SUBMIT_CMDS=512`, реализовать GMU/GX reset в `gpu_recover=1` | `hakios.gpu.cpp`, `hakios.onyx_adreno.c` | **ВЫПОЛНЕНО (`v8`)** — 0 зависаний, 0 `not taken`, `9 276` IRQ |
| **P0 (GPU + DDR)** | Zero-copy Direct Scanout из `cont_splash` `IOSurface` в DPU `VIG0` (`fb_direct=1`) | `MiniIOMobileFramebuffer.cpp`, `MiniIOSurface.cpp` | **ВЫПОЛНЕНО (`v8`)** — **99.95%** кадров, FB **`796 → 9 мкс`** (88×), пик **104 FPS** |
| **P0 (GPU / FPS)** | **Перевести 71.8% SYSMEM-пассов (`tu_autotune`) в GMEM:** тест `tu_debug=gmem` + тюнинг `tu_autotune` *(телеметрия `v8` показала `sysmem_fb=0`, `sysmem_auto=70 323 / 98 000`)* | `tu_autotune.cc`, `tu_cmd_buffer.cc`, boot-args | **СЛЕДУЮЩИЙ P0 (`v8b`)** — главный резерв **−2…−4 мс GPU** на 3× |
| **P0 (GPU / FPS)** | Тест `fbscale=2` (`750×1624`) / `900×1948` с QSEED4 `hwscale=1` + `fb_direct=1` + UBWC + LLCC (`/tmp/run-v8-fb2.bin`) | boot-args (`fbscale` / `fbwidth` / `fbheight`) | **ГОТОВ К ТЕСТУ (`v8b`)** — **−35…−55% GPU**, выход на **110–120 FPS** |
| **P0 (GPU HW)** | `GPUCC_HUB_DIV=0` (`400 MHz`) + батчинг TLB flush + **фикс 2 МБ выравнивания `smmu_2m_blocks`** под сдвиг `PAGE_SIZE` | `drivers/gpu/hakios.onyx_adreno.c` | `hub_clk=400 MHz` и `tlb_batch=1` **ВЫПОЛНЕНЫ (`v8`)**; доделать выравнивание 2 МБ (`v8b`) |
| **P0 (CPU/GPU)** | A/B-проверка `gpu_slab=0` vs `1` + дальнейшее сокращение D-cache flush (`1.87 → 1.68 МБ/sub` в `v8`) | `drivers/gpu/hakios.gpu.cpp` | В работе (`v8b`) — оптимизация `made_tot` / `made_ms` |
| **P0 (Старт)** | Расширить `m2v-cache-a825` до `p196+` + убрать `sb_delay=8`, `init.c` 36 тестов, `touch_delay=5` | `userland/m2v-cache-a825/`, `init.c`, `inject.c`, `hakios.onyx_touch.c` | Старт до обоев **27 с → < 10 с** |
| **P1 (FPS)** | Диагностика `bootcpu=7` (Cortex-X4) / `cpus=5..6` с `cpufreq_skip_prime=1` | `psci_smp.c`, `hakios.cpufreq.c` | Разгрузка `backboardd` и `SpringBoard` |
| **P2 (Плавность)** | Нативный QUPv3 SE4 GPI SPI (19.2 МГц) вместо bitbang | `hakios.onyx_touch.c` | Честные 250 Гц тача при < 0.5% CPU |

---

## Регламент проверки после каждой сборки

После каждого изменения и пересборки ядра (`make kernel`) / образов (`userland/build.sh`) выполнять единый цикл верификации:

1. **Упаковать payload на 3 минуты (`loader_return_after=180`)** в WSL (`/root/metroid-kern`) со штатными параметрами `v7` (плюс тестируемые boot-args, если есть):
   ```bash
   EPOCH=$(date +%s)
   python3 xnuloader/mkpayload.py -o /tmp/run-vN.bin \
     kernel=hakios-kernel \
     ramdisk=userland/root.apfs \
     --cmdline "debug=0x8 rd=md0 hakios_kver=2.3.4-hakios-darwin22.5-sm8735-vN bootcpu=4 cpus=4 small_cores=0 cpufreq=1 ddr=2 fb_flip=1 fb_hwscale=1 gpu_keep=2 loader_return_after=180 epoch=${EPOCH} sb_delay=8 adreno_speed=11 gpu=1 metal=1 metal_m2v=1 metal_fps=1 gpu_recover=1 anim_max=1 fb_hz=120 fb_ca_hz=120 fb_threads=3 fb_measure=1 ca_metallib=/redwood/share/ca-share/QuartzCore-default.metallib buttons=1 buttons_board=onyx touchscreen=1"
   ```
2. **Забутать устройство на 3 минуты:**
   - Из ABL `fastboot`: `fastboot boot onyx-boot.img` → дождаться `product: xnuloader` (~6–8 с) → `fastboot oem ramdisk` (строго **до** `stage system.apfs`) → `fastboot stage system.apfs` → `fastboot stage run-vN.bin` → `fastboot oem run`.
   - При тёплом перезапуске из `xnuloader` (если `system.apfs` не менялся и уже в RAM): `fastboot stage run-vN.bin` → `fastboot oem run`.
   - Во время 3-минутной сессии активно взаимодействовать с UI (свайпы рабочего стола, открытие приложений / Настроек, проверка кнопок).
3. **Снять лог после возврата в `xnuloader`:**
   ```powershell
   fastboot get_staged logs/release-2026-11-30/log-p0-fps-vN-4cpu.txt
   ```
4. **Проанализировать лог и сравнить табличкой с последним эталоном** (сейчас `log-p0-fps-v7-4cpu.txt`):
   - **Стабильность (обязательные гейты):** `0` GPU faults / hangs, `0` `backboardd` crashes / respawns, `0` `not taken` отказов сабмита, `0` `lost swaps` / `torn` / `close` / `too late for next scan`, `0` `HostMemory` отказов, счётчик `GPU GIC SPI IRQ 332`.
   - **Производительность:** старт `launchd → первый кадр m2v`, средний и пиковый FPS по активным 5-сек окнам (`>= 20 FPS`), всего кадров и сабмитов GPU, доля кадров `< 18 мс`, число фризов `>= 35 мс`, `hwscale` и время в `MiniIOMobileFramebuffer`, объём/время D-cache flush, `made_tot` / `made_ms` / `made_bins`, время работы и ожидания GPU (в т.ч. отдельно по активным окнам `>= 200` сабмитов).
5. **Зафиксировать результат:**
   - Добавить сравнительную таблицу и выводы в `performance.md` (если сборка лучше эталона — обновить эталон, обновить `HANDOFF.md` и перенести `hakios-kernel`, `root.apfs`, `system.apfs` в `final_build\`; если хуже или есть регрессия/краш — откатить экспериментальные изменения).
