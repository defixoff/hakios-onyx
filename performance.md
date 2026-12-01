# Performance & First-Boot Optimization Plan (Onyx / SM8735)

Актуализировано по последнему 3-минутному прогону [`logs/release-2026-11-30/log-p0-fps.txt`](logs/release-2026-11-30/log-p0-fps.txt) (10 338 строк, **0 GPU faults/hangs**, **0 lost swaps**) после внедрения первой волны P0 (FPS).

---

## Итоги внедрённой волны P0 (FPS): `log-perf-opt2.txt` → `log-p0-fps.txt`

В код уже интегрированы и проверены на устройстве:
- `MiniIOMobileFramebuffer.cpp`: неблокирующий `beamWait()` по умолчанию (`fb_beam=1`), `lead = fBeamShare`, prefetch + развёрнутый 8-пиксельный цикл `stnp` в `drawRows()`.
- `hakios.onyx_adreno.c`: `gpu_exact=0` по умолчанию, `hub_clk_src` поднят до 300 МГц (`RCG_GPLL0(4)`), реальная GMU HFI BW-таблица (`bw.levels=2`, `vote[3]=1`, `SH0`/`MC0` max + `ACV`), `PTE_CACHED` в SMMU (`gpu_smmu_cached=1`).
- `hakios.gpu.cpp`: переиспользуемые `fSubmitBos`/`fSubmitCmds`, `GPU_PUSH_AGAIN_MS=100`, умный flush `b->client` BO (<= 64 КБ всегда, крупные — при первом использовании / после `kMsmGemCpuPrep` / раз в 100 мс).
- `tools/mesa/hakios-drm/hakios.drm.c`: `DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE` в `submit_with_syncobjs()`.

| Метрика | До (`log-perf-opt2.txt`) | После (`log-p0-fps.txt`) | Эффект |
|---|---:|---:|---|
| **Пиковый FPS** | **88 FPS** | **102 FPS** | **+14 FPS** (94–102 FPS на лёгких свайпах) |
| **Время в `MiniIOMobileFramebuffer`** (средн. / лёгкий UI) | 5.86 мс / 6.59 мс | **1.54 мс** / **0.89–1.27 мс** | **−4.3…−5.3 мс/кадр (3.8–5.2× быстрее)** |
| **Flush D-cache на сабмит (`HakiosGPU`)** | 29.3 МБ / 696 мкс (пик 43.6 МБ / 1116 мкс) | **7.5 МБ / 219 мкс** (мин. 4.6 МБ / 108 мкс) | **в 3.2–4× меньше** |
| **Время работы GPU на сабмит** | 5.87–13.76 мс (средн. 9.69 мс) | **3.56–12.60 мс** (средн. **8.36 мс**) | **−1.3 мс в среднем** |
| **Тяжёлый UI / блюр** | 39–59 FPS (GPU 7.9–13.5 мс) | **45–63 FPS** (GPU **9.2–13.5 мс**, FB **1.4–1.8 мс**) | Узкое место сместилось в GPU + CPU `backboardd` |

---

## Диагноз по `log-p0-fps.txt`: что держит FPS ниже 120 сейчас

Из телеметрии [`logs/release-2026-11-30/log-p0-fps.txt`](logs/release-2026-11-30/log-p0-fps.txt):
1. **GPU на тяжёлом блюре всё ещё тратит 9.2–13.5 мс/кадр**:
   - `gbif scache_cntl0 (0x3d0f004) = 0` ([L178](logs/release-2026-11-30/log-p0-fps.txt#L178)) — системный кэш **LLCC** (`0x24800000`) не активирован.
   - `native-metal: texture layouts are DroidVM's linear` ([L8469](logs/release-2026-11-30/log-p0-fps.txt#L8469)) — все текстуры и промежуточные render targets блюра линейные, без UBWC/тайлинга.
   - Живые обои `CollectionsPoster[136]` ([L9829-L9835](logs/release-2026-11-30/log-p0-fps.txt#L9829-L9835)) не заморожены (`wallpaper_freeze=1` отсутствует), заставляя CoreAnimation перекомпозитить градиенты на каждом кадре.
   - `gpucc hub_div (0x3d9942c) = 0x1` ([L64](logs/release-2026-11-30/log-p0-fps.txt#L64)) — ветка `hub_clk` делится на 2 (150 МГц при источнике 300 МГц).
2. **`backboardd` упирается в 102–117% одного ядра, а фоновые процессы съедают ещё 100–130% CPU (итого 287–292% на 4 ядрах)**:
   - По `cputop` ([L7615-L9018](logs/release-2026-11-30/log-p0-fps.txt#L7615-L9018)): `backboardd` **102–117%**, `SpringBoard` **58–82%**, `vmd[211]` **38–82%**, `CalendarWidgetExtension` **51%**, `WeatherWidget` **34%**, `WorldClockWidget` **20%**, `profiled` **19–22%**, `chronod` **10%**.
   - `metal2vulkan` постоянно печатает `no-copy buffer refused: Unsupported` ([L8519-L9255](logs/release-2026-11-30/log-p0-fps.txt#L8519-L9255)) — вместо zero-copy буферов идёт лишнее CPU-копирование.
   - `HakiosGPU` фиксирует **606–1026 `waits` на 404–531 сабмит** (~1.9 ожидания на сабмит, `0 over before they began`), `metal_defer=1` при `metal_m2v=1` не работает, а `gpuWait()` всё ещё поллит каждые 50–150 мкс вместо прерывания GIC SPI.
   - В каждом `MSM_GEM_SUBMIT` Turnip всё ещё передаёт весь глобальный список из **~1 970 BO** (`951 963 buffers named` за 5 с), из-за чего остаточный flush + обход BO всё ещё держит `gGPULock` по 130–365 мкс.

---

## Часть 1. Новые P0 (FPS) по результатам `log-p0-fps.txt`

### 1. [Новый P0] Активировать LLCC System Cache для GPU + включить UBWC/tiled для внутренних render targets (выигрыш на GPU: **−4…−7 мс на тяжёлом блюре**)
- **LLCC (`0x24800000`) + `GBIF_SCACHE_CNTL0/1` (`drivers/gpu/hakios.onyx_adreno.c`)**:
  - Активировать LLCC slice `LLCC_GPU` / `LLCC_GPUHTW` в контроллере `cache-controller@24800000` (как в Linux `qcom-llcc.c` / `a6xx_gpu.c`) и выставить `GBIF_SCACHE_CNTL1` (SCID) + `GBIF_SCACHE_CNTL0` (политики чтения/записи).
  - Также поднять `hub_clk_src` до 600 МГц (`RCG_GPLL0(2)`) с учётом `hub_div = 0x1` (даст 300 МГц на делимой ветке GBIF/SMMU вместо 150 МГц).
- **UBWC / tiled layout в `metal2vulkan` / Turnip**:
  - Сейчас [L8469](logs/release-2026-11-30/log-p0-fps.txt#L8469) показывает `texture layouts are DroidVM's linear` для всех текстур. Линейный layout нужен только для импортированных IOSurface, которые читает CPU; внутренние render targets (многопроходный Gaussian blur CoreAnimation) можно перевести на `VK_IMAGE_TILING_OPTIMAL` (UBWC) — на Adreno 825 это снижает трафик DRAM на блюре в 2–3×.

### 2. [Новый P0] Заморозить живые обои (`wallpaper_freeze=1`) и вырезать фоновых пожирателей CPU (`vmd`, виджеты, `chronod`, `profiled`, `searchd`) (выигрыш: **+25…+40 FPS на Home Screen, −100…−130% фонового CPU**)
- Включить `wallpaper_freeze=1` в cmdline и проверить стабильность кэширования замороженного кадра в `userland/src/inject_sb.c` (без ожидания `var_store`).
- В `userland/mkjobs.py` вырезать фоновые демоны и виджеты, которые в `log-p0-fps.txt` отбирают 100–130% CPU прямо во время скролла: `vmd` (до **82% CPU**!), `chronod`, `profiled`, `searchd`, `assetsd`, `healthd`, `contextstored`, `CoreData`/iCloud-спамеры и неиспользуемые `WidgetExtension`.

### 3. [Новый P0] Убрать `no-copy buffer refused`, включить асинхронный submit в `metal2vulkan` и перевести `gpuWait()` на IRQ (выигрыш: **разгрузка `backboardd` со 117% до ~65–75%**, стабильные 115–120 FPS)
- Разобраться с причиной `native-metal: no-copy buffer refused: Unsupported` ([L8519-L9255](logs/release-2026-11-30/log-p0-fps.txt#L8519-L9255)) в `metal2vulkan` / `HakiosMetalCA.m` — убрать лишние копирования буферов на CPU.
- Перенести `vkQueueSubmit` / запись вторичных командных буферов в `AdrenoMetal` / `metal2vulkan` на выделенный рабочий поток (relay), поскольку `metal_defer=1` при `metal_m2v=1` игнорируется. Убрать `NMB_LOG_STDERR=1` и pipe-перехватчик `stderr` (`HakiosMetalCA.m:2172–2221`).
- Подключить прерывание GPU GIC SPI (`0x12c`, `RBBM_INT_0` / `CP_INTERRUPT`) в `hakios.onyx_adreno.c` + `thread_wakeup()` в `hakios.gpu.cpp:gpuWait()`, убрав 600–1000 циклов поллинга `delay_for_interval(50..150 µs)` за каждые 5 секунд.

### 4. [Новый P0] Аппаратный zero-copy page-flip через DPU SSPP (выигрыш: **−1.0…−2.8 мс/кадр** и снятие нагрузки с 3 ядер CPU)
- Даже после оптимизации `drawRows()` под нагрузкой CPU 290% копирование 3 потоками иногда растягивается до **1.8–2.8 мс** (`log-p0-fps.txt`, `t=451.93`: `2800 us`).
- Переход на переключение физического адреса `IOSurface` в `SSPP_SRC0_ADDR` + `CTL_FLUSH` (либо рендер/блит нативного размера панели GPU в двойной буфер `cont-splash@fc800000`, где зарезервировано 43 МБ) сократит время драйвера дисплея до **~0.05 мс**.
- Как быстрая опция для тяжёлого блюра остаётся `fbscale=2` (`fbwidth=828 fbheight=1792 fbscale=2 fbsubtype=1792`) — в 1.85–2.25× меньше пикселей на GPU.

---

## Часть 2. Изменения для ускорения первого запуска (обои, первый отклик тача и кнопок)

### 1. [P0 Старт] Предзапечь кэш шейдеров `metal2vulkan` + Turnip в `root.apfs` (**экономия: −40…−44 секунды!**)
- В `log-p0-fps.txt` ([L2290](logs/release-2026-11-30/log-p0-fps.txt#L2290)) кэш по-прежнему пуст: `default.pipelinelib had no pipelines.Adreno(TM)825(raytracingdisabled)`.
- В `userland/src/HakiosMetalCA.m:2231-2235` `/private/var/tmp/m2v-u501` создаётся в чистом RAM-tmpfs на каждой загрузке, из-за чего `backboardd` каждый раз в 1 поток компилирует 51 стартовый пайплайн ~45 секунд, а потом ещё `p51 → p175` во время первых жестов.
- **Фикс:** снять готовый кэш `m2v-u501` (+ `MESA_SHADER_CACHE_DIR`) после прогревочного прогона, положить в `/redwood/share/m2v-cache-a825/` в `root.apfs` и прогревать его в `HakiosMetalCA.m` перед `native_bridge_metal_open()`.

### 2. [P1 Старт] Убрать искусственные задержки старта (**экономия: −12…−16 секунд**)
- Убрать `sb_delay=8` из cmdline (или поставить `sb_delay=0..1`).
- В `userland/src/init.c:main()`: запускать 36 самотестов (`test_files`, `test_writable`, `test_memory` 64 МБ, `test_processes`, `test_time`) только при `init_selftest=1`.
- В `drivers/input/hakios.onyx_touch.c`: снизить `start_delay` с `5` до `0..1` с.
- В `userland/src/inject.c`: снизить `usleep(1500000)` до `usleep(200000)` и шаг опроса `made->opened` со 100 мс до 10 мс.
- В `drivers/input/hakios.buttons.c`: ускорить опрос SPMI с 16 мс до 8 мс.
- В `xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp:beamProbe()`: уменьшить `IOSleep(60000)` до `IOSleep(1000)`.
- Убрать дублирование `debug=0x8` в cmdline и пошаговый дамп регистров `adreno` при `gpu=1`.

---

## Сводная дорожная карта (актуальная после `log-p0-fps.txt`)

| Приоритет | Изменение | Файл / место | Ожидаемый эффект |
|---|---|---|---|
| **P0 (Старт)** | Предзапечь `m2v-u501` + Turnip pipeline cache в `/redwood/share/` | `userland/src/HakiosMetalCA.m` + `root.apfs` | **−40…−44 с** первого запуска, исчезнут стартовые статтеры |
| **P0 (FPS)** | Активировать LLCC GPU slice (`0x24800000` + `GBIF_SCACHE`) + `hub_clk_src` 600 МГц + UBWC/tiled для внутренних render targets | `drivers/gpu/hakios.onyx_adreno.c`, `metal2vulkan` / Turnip | Снижение GPU на тяжёлом блюре с **9.2–13.5 мс → 3.5–5.5 мс** |
| **P0 (FPS)** | Включить `wallpaper_freeze=1` + вырезать фоновые демоны/виджеты (`vmd`, `chronod`, `profiled`, `searchd`, `WidgetExtension`) | cmdline, `userland/src/inject_sb.c`, `userland/mkjobs.py` | **+25…+40 FPS** на Home Screen, **−100…−130%** фонового CPU |
| **P0 (FPS)** | Починить `no-copy buffer refused` + асинхронный submit (`metal2vulkan` relay) + GPU GIC SPI IRQ в `gpuWait()` | `HakiosMetalCA.m`, `metal2vulkan`, `hakios.onyx_adreno.c`, `hakios.gpu.cpp` | Разгрузка `backboardd` со **117% → ~70%**, убрать ~2 `WaitFence`/сабмит |
| **P0 (FPS)** | Аппаратный zero-copy DPU SSPP page-flip (или `fbscale=2` как быстрая опция) | `MiniIOMobileFramebuffer.cpp` | Срез оставшихся **0.9–2.8 мс/кадр** в драйвере дисплея до **~0.05 мс** |
| **P1 (Старт)** | `sb_delay=0..1`, `onyx_touch_delay=0`, `init.c` без 36 тестов, `inject.c` `usleep(200000)`, `beamProbe` `IOSleep(1000)` | `init.c`, `inject.c`, `inject_sb.c`, `hakios.onyx_touch.c`, `MiniIOMobileFramebuffer.cpp` | Ещё **−12…−16 с** до обоев и мгновенный отклик тача/кнопок |
| **P2 (Плавность)** | Нативный QUPv3 SE4 GPI SPI (19.2 МГц) вместо bitbang + включение Cortex-X4 (`cpu@700`) | `hakios.onyx_touch.c`, `xnuloader` | Честные 250 Гц тача при < 0.5% CPU и +15–20% однопотока для `backboardd` |
