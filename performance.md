# Performance & First-Boot Optimization Plan (Onyx / SM8735)

Актуализировано по последнему штатному 3×-прогону (`1125×2436`) [`logs/release-2026-11-30/log-p0-fps-v5-4cpu.txt`](logs/release-2026-11-30/log-p0-fps-v5-4cpu.txt) (10 890 строк, **0 GPU faults/hangs**, **0 lost swaps**, **8 813 GPU GIC SPI IRQ**, **0 torn/close**, **0 `too late for the next scan`**, **0 `HostMemory` отказов**) после внедрения четвёртой волны P0 (FPS) (живые обои и виджеты сохранены).

---

## Итоги четвёртой волны P0 (FPS): `log-p0-fps-v4-4cpu.txt` → `log-p0-fps-v5-4cpu.txt`

В код интегрированы и проверены на устройстве:
- `xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp`:
  - `fb_flip` расширен с двойной до **тройной буферизации** (`3 × 14 МБ` в 43 МБ `cont_splash_region`: `0xfc800000` / `0xfd600000` / `0xfe400000`, авто-детект активного слота `front` при тёплом рестарте `xnuloader`).
  - Внедрены `flipBegin()` / `flipCommit()` с трекингом `fFlipFront` и `fFlipPending` — полностью убран spin-wait `IODelay(200)` на `CTL_FLUSH` (и исправлен `settle()` для флипа отфильтрованного кадра).
  - Отключён вызов `beamNextScan()` при активном `fFlipEnabled` (`too late for the next scan`: `406 → 0`).
  - Добавлено кэширование таблиц `fColumn[]` / `fColumnWeight[]` в `drawLayer()` и параллельная (по 3 потокам, вне `gGPULock`) инвалидация D-кэша `fbInvalidateRange()` в `drawRows()` для GPU-отрисованного `IOSurface`.
- `drivers/gpu/hakios.gpu.cpp`:
  - В `flushOneBo()` отключён безусловный периодический рефлаш `GPU_PUSH_AGAIN_MS` для `IOSurface` с неизменным `seed` и `!b->seen` (оставлен boot-arg `gpu_surf_reflush_ms`, по умолчанию `0`).
  - Расширены пулы: `GPU_KEPT` **`96 → 256` слотов**, `GPU_KEPT_BYTES` **`160 → 384 МБ`**, `GPU_LEFT` **`64 → 128`** (с переносом массивов в `IONewZero` для соблюдения `KALLOC_SAFE_ALLOC_SIZE`).
- `xnu-deps/build/mesa-a8xx/mesa/src/freedreno/vulkan/{tu_device.cc,tu_knl_drm_msm.cc}` + `tools/mesa/turnip-darwin.patch` + `userland/src/HakiosMetalCA.m`:
  - Починен `VK_EXT_external_memory_host` (`HostMemory` no-copy buffer): при ошибке импорта по `host_surfaces[]` (устаревшая запись или `WrapClientImage` `IOSurface`) `tu_AllocateMemory()` теперь откатывается на `userptr` (`hakios_drm_user_memory()` → `HakiosGPU::userBuffer()` с zero-copy `mach_vm_remap`), а диагностика печатает реальный `errno`.
  - В `HakiosMetalCA.m` по умолчанию включён `TU_AUTOTUNE_FLAGS=big_gmem` (быстрый early-return в 2.43 МБ GMEM для композитных пассов `>= 10` draws с сохранением SYSMEM для одиночных full-screen пассов `< 5` draws; переопределяется boot-arg `tu_autotune_flags=` / `tu_autotune_algo=`).

| Метрика (активные 5-сек окна) | `log-p0-fps-v4-4cpu.txt` (v4) | `log-p0-fps-v5-4cpu.txt` (v5) | Эффект |
|---|---:|---:|---|
| **Средний FPS** | 57.8 FPS | **65.6 FPS** | **+7.8 FPS (+13.5%)** |
| **Пиковый FPS** | 95 FPS | 90 FPS | −5 FPS *(более насыщенный сценарий: Safari + Music + Phone + Preferences)* |
| **Всего кадров / сабмитов GPU за 3 мин** | 6 881 / 7 918 | **7 299 / 8 687** | **+418 кадров (+6.1%) / +769 сабмитов (+9.7%)** |
| **Коммитов / draw calls (`metal2vulkan`)** | 7 517 / 687 618 | **8 807 / 838 501** | **+17.2% коммитов / +21.9% draw calls** |
| **Кадров `< 18 мс` (≥ 60 FPS)** | 71.1% (4 844 / 6 810) | **75.5% (5 489 / 7 267)** | **+4.4 п.п.** |
| **Длинных фризов `>= 35 мс`** | 217 | **89** | **−128 (−59.0%, в 2.4× меньше лагов)** |
| **Аппаратный `fb_flip` (DPU v10 SSPP)** | 2× (`0xfc80/0xfd60`) | **3× (`0xfc80/0xfd60/0xfe40`)** | Тройная буферизация без VSYNC spin-wait |
| **Время в `MiniIOMobileFramebuffer`** (средн. / пик) | 2.06 мс / 4.43 мс | **0.91 мс / 1.12 мс** | **−55.8% средн. (в 2.3×) / −74.7% пик (в 4.0×)** |
| **Время `drawRows()` на поток** (средн.) | 825 мкс | **719 мкс** | **−12.8%** *(даже с параллельной инвалидацией D-кэша)* |
| **`torn` / `close` / `too late for next scan`** | 0 / 0 / 406 | **0 / 0 / 0** | **0 разрывов, 0 ложных промахов** |
| **Flush D-cache на сабмит (`HakiosGPU`)** | 7.76 МБ / 205 мкс | **1.74 МБ / 63 мкс** | **−77.6% байт (в 4.5×) / −69.1% времени (в 3.2×)** |
| **Пул `GPU_KEPT`: пик / время новых аллокаций** | 50 МБ / 1 194 мс | **181 МБ / 788 мс** | **+131 МБ в пуле / −405 мс (−34%) на SMMU-маппинг** |
| **`HostMemory` no-copy отказы / import errors** | 9 / 42 (`x48`) | **0 / 0 (`x7`)** | **Полностью устранены (0 отказов за сессию)** |
| **Доля быстрых сабмитов GPU (`< 2 мс`)** | 11.8% (938 / 7 916) | **16.6% (1 441 / 8 686)** | **+4.8 п.п.** |
| **Время работы GPU на сабмит** (средн. / пик) | 8.50 мс / 12.77 мс | 8.58 мс / 13.53 мс | +0.08 мс *(при +22% draw calls)* |
| **Ожидание GPU в `MiniIOMobileFramebuffer`** (средн. / пик) | 8.81 мс / 14.80 мс | 9.45 мс / 13.37 мс | +0.64 мс средн., **−1.43 мс пик** |
| **Ожидание GPU в `HakiosGPU` (`wait_us`)** (средн. / пик) | 8.94 мс / 13.45 мс | 9.13 мс / 13.38 мс | На уровне `v4` |
| **Суммарный CPU (`cputop`, средн. / пик)** | 214.3% / 294% | **199.7% / 294%** | **−14.6% средн.** |
| **`backboardd` CPU** (средн. / пик) | 85.8% / 111% | **80.7% / 109%** | **−5.1% средн.** |
| **`SpringBoard` CPU** (средн. / пик) | 41.8% / 73% | **40.4% / 72%** | **−1.4% средн.** |
| **GPU IRQ (`GIC SPI 332`) / faults / lost swaps** | 7 930 / 0 / 0 | **8 813 / 0 / 0** | 0 ошибок |

---

## Диагноз по `log-p0-fps-v5-4cpu.txt`: что держит FPS ниже 90–120 на штатном 3× (`1125×2436`) сейчас

После устранения VSYNC spin-wait (`2.06 → 0.91 мс`), 7.76 МБ `dc civac` (`205 → 63 мкс`) и отказов `HostMemory` (`42 → 0`) главный ограничитель сместился целиком в **GPU-время сабмита** и **CPU-масштабирование дисплея**:

1. **GPU-упор на 3× (`8.58 мс` средн., пик `13.53 мс`, ожидание GPU в FB `9.45 мс`):**
   - Из-за ускорения драйвера дисплея в 2.3× очередь `fStatHeld` (`swaps waited for the frame before`) выросла с `103` до `183` — кадры упираются непосредственно в завершение GPU.
   - В среднем **`21.6` command buffers** и **`~9.6` render passes** на коммит (`R84871 / 8807`), из них **`F28576`** (33.7%) — полноэкранные проходы (`1125×2436`, ~2.74 млн пикселей каждый), часто с линейным layout (`NV_linear_color_attachment`) или `feedback_loop` без UBWC-сжатия.
2. **Программный CPU-скейлинг `drawRows()` (`719 мкс × 3` потока ≈ `2.16 мс` CPU-времени на кадр):**
   - `MiniIOMobileFramebuffer` теперь занимает `0.91 мс` wall-clock, но 3 ядра Cortex-A720 на каждом кадре копируют и масштабируют `1125×2436 → 1280×2772` (~24 МБ трафика RAM на кадр), конкурируя с `backboardd` и `SpringBoard`.
3. **Оставшийся `1.74 МБ / 63 мкс` `dc civac` и `788 мс` на создание новых буферов:**
   - В `HakiosGPU` всё ещё создано `2 104` новых BO (пик `1 194 МБ`, `GPU_KEPT` удержал до `181 МБ`), а оставшиеся `1.74 МБ/сабмит` чистятся через `dc civac` (clean+invalidate) даже для read-only/текстурных буферов, где достаточно `dc cvac` (clean-only).
4. **CPU-упор `backboardd` (`80.7%`, пик `109%`) и `SpringBoard` (`40.4%`, пик `72%`) на 4× A720:**
   - Прайм-ядро Cortex-X4 (`cpu@700`, `capacity=0x485`) и ядра 5–7 всё ещё не задействованы и не перепроверялись после фиксов `b24c990` / `v5`.

---

## Часть 1. Новые P0 (FPS) по результатам `log-p0-fps-v5-4cpu.txt`

### 1. [Новый P0] Снизить GPU-время на 3× с `8.58 мс` до `< 5.5 мс`: профилирование GMEM/UBWC/sysmem-fallback на Adreno 825 (`Turnip`, `metal2vulkan`, `HakiosMetalCA.m`)
- Провести диагностический прогон с `tu_autotune_algo=profiled` / `tu_debug=gmem` / `MESA_GPU_TRACES` (utrace) и замерить долю SYSMEM vs GMEM и причины `disable_gmem` (в частности, `feedback_loop` и `VK_IMAGE_TILING_LINEAR` на `F28576` полноэкранных проходах).
- Проверить включение **UBWC** (`TU_DEBUG` / `fdl` на `gen8_6_0`) для внутренних offscreen render targets (блюры, промежуточные слои `metal2vulkan`), что на Adreno 825 снижает полосу памяти и время тяжёлых полноэкранных пассов на 25–40%.
- Оптимизировать батчинг команд в `metal2vulkan` / `hakios-drm` (`21.6` command buffers на сабмит) и проверить `metal_defer=1` на текущей стабильной базе `v5`.

### 2. [Новый P0] Убрать CPU-скейлинг `drawRows()` (`719 мкс × 3` → `< 50 мкс`): аппаратный скейлер DPU v10 `VIG0` (QSEED3LITE) или прямой вывод (`MiniIOMobileFramebuffer.cpp`)
- `VIG0` (активный SSPP-пайп `VIG0+0x5000` на SM8735) аппаратно оснащён скейлером **QSEED3LITE**: настройка его входного размера `1125×2436` → выходного `1280×2772` позволит передавать готовый `IOSurface` (или 1:1 копию без скейлинга) напрямую в DPU с аппаратной билинейной/бикубической фильтрацией, снизив время драйвера дисплея с `0.91 мс` до `< 0.1 мс` и освободив **3 ядра CPU** (~2.16 мс/кадр).
- Альтернатива: GPU-блит/скейлинг через Vulkan на стороне `HakiosMetalCA.m` / `backboardd` перед `SwapEnd` в выделенный `cont_splash` back-buffer.

### 3. [Новый P0] Дожать `HakiosGPU`: `dc cvac` вместо `dc civac` для CPU→GPU буферов (`63 мкс → < 20 мкс`) и дальнейшее снижение SMMU-аллокаций (`788 мс → < 200 мс`) (`drivers/gpu/hakios.gpu.cpp`)
- Для `IOSurface` (когда CPU записал пиксели и изменил `seed`, а GPU их только читает) использовать `dc cvac` (clean-only) вместо `dc civac` — не вымывать кэш CPU, если он ещё нужен; `dc civac` оставлять только там, где GPU пишет, а CPU читает.
- Проанализировать распределение размеров `2 104` новых аллокаций в `gemNew()` (снизить `GPU_KEEP_FROM` или ввести size-bucketed/LRU пул на `512 МБ` с `GPU_KEPT_SECONDS=120`) и проверить, почему 2 104 буфера не попали в `fKept` (`size` mismatch или `flags` mismatch).

### 4. [Новый P0] Проверить `cpus=5..7` и прайм-ядро Cortex-X4 (`cpu@700`) на стабильной сборке `v5`
- Проверить `bootcpu=4 cpus=6` и `bootcpu=7 cpus=6` с 4-доменным EPSS `cpufreq=1`, чтобы разгрузить однопоточные горячие участки `backboardd` (`80.7%` / `109%`) и `SpringBoard` (`40.4%` / `72%`) за счёт Cortex-X4 и дополнительных ядер A720.

---

## Часть 2. Изменения для ускорения первого запуска (обои, первый отклик тача и кнопок)

### 1. [P0 Старт] Предзапечь кэш шейдеров `metal2vulkan` + Turnip в `root.apfs` (**экономия: −40…−44 секунды!**)
- Кэш `/private/var/tmp/m2v-u501` создаётся в чистом RAM-tmpfs на каждой загрузке, из-за чего `backboardd` каждый раз компилирует стартовые пайплайны (~45 с), а потом ещё `p51 → p190..225` во время первых жестов.
- **Фикс:** снять готовый кэш `m2v-u501` (+ `MESA_SHADER_CACHE_DIR`) после прогревочного прогона, положить в `/redwood/share/m2v-cache-a825/` в `root.apfs` и прогревать его в `HakiosMetalCA.m` перед `native_bridge_metal_open()`.

### 2. [P1 Старт] Убрать искусственные задержки старта (**экономия: −12…−16 секунд**)
- Убрать `sb_delay=8` из cmdline (или поставить `sb_delay=0..1`).
- В `userland/src/init.c:main()`: запускать 36 самотестов (`test_files`, `test_writable`, `test_memory` 64 МБ, `test_processes`, `test_time`) только при `init_selftest=1`.
- В `drivers/input/hakios.onyx_touch.c`: снизить `start_delay` с `5` до `0..1` с.
- В `userland/src/inject.c`: снизить `usleep(1500000)` до `usleep(200000)` и шаг опроса `made->opened` со 100 мс до 10 мс.
- В `drivers/input/hakios.buttons.c`: ускорить опрос SPMI с 16 мс до 8 мс.
- Убрать дублирование `debug=0x8` в cmdline и пошаговый дамп регистров `adreno` при `gpu=1`.

---

## Сводная дорожная карта (актуальная после `log-p0-fps-v5-4cpu.txt`)

| Приоритет | Изменение | Файл / место | Ожидаемый эффект |
|---|---|---|---|
| **P0 (Старт)** | Предзапечь `m2v-u501` + Turnip pipeline cache в `/redwood/share/` | `userland/src/HakiosMetalCA.m` + `root.apfs` | **−40…−44 с** первого запуска, исчезнут стартовые статтеры |
| **P0 (FPS)** | Профилирование GMEM/UBWC/sysmem-fallback на Adreno 825 + `metal_defer=1` | `HakiosMetalCA.m`, Turnip (`mesa-a8xx`), `metal2vulkan` | Снижение GPU на 3× с **8.58 мс → < 5.5 мс**, рост FPS к **90–120 FPS** |
| **P0 (FPS)** | Аппаратный скейлер DPU `VIG0` (QSEED3LITE) или GPU-блит вместо `drawRows()` | `MiniIOMobileFramebuffer.cpp` | Срез драйвера FB **0.91 мс → < 0.1 мс**, освобождение 3 ядер CPU (~2.16 мс/кадр) |
| **P0 (FPS)** | `dc cvac` для CPU→GPU + доработка `GPU_KEPT` (`512 МБ` / size-buckets) | `drivers/gpu/hakios.gpu.cpp` | Срез flush **63 мкс → < 20 мкс**, минус ~0.6 с SMMU-аллокаций |
| **P0 (FPS)** | Проверить `cpus=5..7` и Cortex-X4 (`cpu@700`) на сборке `v5` | cmdline (`bootcpu=4/7 cpus=6`) | Разгрузка `backboardd` (80.7% / 109%) и `SpringBoard` (40.4% / 72%) |
| **P1 (Старт)** | `sb_delay=0..1`, `onyx_touch_delay=0`, `init.c` без 36 тестов, `inject.c` `usleep(200000)` | `init.c`, `inject.c`, `hakios.onyx_touch.c`, `hakios.buttons.c` | Ещё **−12…−16 с** до обоев и мгновенный отклик тача/кнопок |
| **P2 (Плавность)** | Нативный QUPv3 SE4 GPI SPI (19.2 МГц) вместо bitbang | `hakios.onyx_touch.c` | Честные 250 Гц тача при < 0.5% CPU |
