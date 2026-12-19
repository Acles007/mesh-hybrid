# Benchmark: `mesh-hybrid` vs `MeshEmu` original — Hito 5B (ABI 11)

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json)
> (secciones `standard`, `large` y `coldstart` con agregados, medianas y evidencia
> por configuración; los datos detallados por repetición y logs se regeneran con el script).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Última ejecución fresca (3 modos en secuencia, código final Hito 5B/ABI 11):
> `2026-12-19T05:05:30Z` (Standard), `2026-12-19T05:06:18Z` (Large) y
> `2026-12-19T05:06:55Z` (ColdStart). Host: Windows 10 IoT Enterprise LTSC 19044,
> GPU **AMD Radeon (TM) Graphics** (iGPU, `MeshShaderTier=0` real, sin mesh shaders
> hardware; Agility SDK `D3D12Core.dll` 1.618.3, SM 6.7 expuesto).
> DLL del proxy: `build/bin/Release/d3d12.dll` sha256
> `c344ef8fecd94b6656629a9c82cd2aabd787941457efddc0f80f35251f2667e2`
> (`mesh_warmer.exe` sha256 `0063634e64fdaa436bb2b7b272311635aedf6f2d3c357d89fc4e6538275e015a`).
> MeshEmu de referencia: `refs/MeshEmu` `0.3.1-beta` (ABI v10).

## Resumen ejecutivo

Mismo harness, mismos shaders (`ms_game.hlsl` + `ps_simple.hlsl`), mismo host y mismo
runtime Agility 1.618.3 para todas las configuraciones. Resultado honesto de esta
pasada (el host estuvo ruidoso: un `powershell.exe` externo de otra sesión consumía
~100 % de un núcleo y RTSS/Afterburner estaban cargados; los valores absolutos de
Standard salieron ~7× más altos que en una pasada silenciosa previa, así que deben
compararse sobre todo los **deltas relativos intra-pasada**):

- **Ancho de banda (escena `Large`, 27×30 = 810 grupos, ~10× la escena clásica):**
  la variante FAST compactada con índices `R16_UINT` y `ExecuteIndirect(DRAW_INDEXED)`
  por grupo es **−56.04 % en GPU** frente a `mh_fallback` (66.24 vs 150.70 µs/dispatch),
  **−56.36 %** frente a `MeshEmu fallback` (151.81 µs) y **−20.10 %** frente a
  `MeshEmu VS-mode` (82.91 µs), con la misma imagen byte a byte que el resto de
  configuraciones (`pixel_hash=0x46d12c32f7bd7fad`, cobertura 50 821). La ventaja de
  FAST compactado R16 es clara y reproducible en este workload.
- **Escena clásica `Standard` (9×9 = 81 grupos):** en esta pasada ruidosa `mh_fast`
  quedó 107.81 µs/dispatch (**−17.54 %** frente a `MeshEmu VS` 130.75 y **−18.21 %**
  frente a `mh_fallback` 131.82), pero con alta dispersión (`mh_fast` rep5=39.14 µs
  como outlier; std=35.79). En la pasada silenciosa previa (03:51Z) los valores fueron
  ~14–16 µs y `mh_fast` quedó +8.91 % frente a `MeshEmu VS` y −2.65 % frente a
  `mh_fallback`. El orden relativo FAST vs FALLBACK es pequeño en 81 grupos; no usar
  el porcentaje de esta pasada como concluyente.
- **ColdStart (creación de PSO + primer frame, 5 procesos frescos):** `mesh-hybrid`
  sigue siendo más lento creando PSO que `MeshEmu` (mediana **11.36 ms** precalentado
  con `pso_cache.bin` y **18.59 ms** en frío vs **1.88 ms** de `MeshEmu` en esta
  pasada), porque crea varios PSOs emulados (CS/VS FAST y FALLBACK + stand-in) y
  compila shaders traducidos. El `CachedPSO` de los PSOs compute (generado por
  `mesh_warmer.exe`) sí se consume de forma efectiva (`emu: pso_cache hit` ×2 por rep,
  10 hits totales, 0 rechazados, 0 ignorados) y reduce la mediana de creación de PSO
  **−38.88 %** frente a la misma build sin cache en esta pasada (en la pasada previa
  silenciosa fue −5.78 %; ambas direcciones favorables, magnitud ruidosa por outliers).

## 1. Modo `Standard` — 9×9 grupos, direct DispatchMesh

`-Mode Standard -Frames 1000 -Repeats 5 -Warmup 200` (`generated_at_utc=2026-12-19T05:05:30Z`).
5 repeticiones intercaladas, timestamp queries GPU alrededor del bucle de 1000 dispatches.

| Configuración | Variante verificada | GPU µs/disp (mediana) | Media ± std | Δ vs MeshEmu VS | Δ vs MeshEmu FB | Δ vs mh FALLBACK | CPU µs/disp | Píxeles |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `meshemu_vs` | MeshEmu VS-mode | 130.75 | 126.74 ± 10.52 | 0.00 % | −0.32 % | −0.82 % | 1.55 | PASS |
| `meshemu_fallback` | MeshEmu fallback forzado | 131.16 | 125.61 ± 9.64 | +0.32 % | 0.00 % | −0.50 % | 1.58 | PASS |
| `mh_fallback` | mesh-hybrid FALLBACK (sin registro) | 131.82 | 128.48 ± 8.69 | +0.82 % | +0.50 % | 0.00 % | 2.50 | PASS |
| `mh_fast` | mesh-hybrid FAST ABI11 (`compacted=1 index_r16=1 idx_size=2`) | 107.81 | 97.67 ± 35.79 | −17.54 % | −17.81 % | −18.21 % | 2.53 | PASS |

Evidencia de variante (`capture.jsonl`): `mh_fast` con `variant=FAST ... compacted=1
index_r16=1 idx_size=2`, `from_cache=1 nan_free=1 fast_flags=0x1c3
(AVAILABLE|INDEX_ONLY|NAN_FREE_FAST|INDEX_R16|COMPACTED)`, `layout_hash=0x983fa4a8d7cae8a3`,
`artifact_crc32=0x55405bfb`, `mesh_group_id=1337`, `max_groups=1024`, `idx_region=774144`;
`prewarm_nanfree/failed/` conserva el fallo esperado `artifact_crc_mismatch` previo a
regenerar el registro; `logs/failed/` vacío en warmup final y reps (`skipped=0`).
Las 4 configuraciones producen la **misma imagen** (`pixel_hash=0xc8ac65937b9d7649`,
cobertura 51 044) validada contra la referencia CPU determinista
(`hash=0x878a633aa52341e1`, 7 650 triángulos, `max_channel_delta=1/255`, `big>2/255=0`).

## 2. Modo `Large` — 27×30 = 810 grupos (~10×)

`-Mode Large -Frames 1000 -Repeats 5 -Warmup 200` (`generated_at_utc=2026-12-19T05:06:18Z`).
Misma escena/harness con `HARNESS_GRID_X=27`, `HARNESS_GRID_Y=30` y transformación
escalada; referencia CPU determinista para 27×30 (`hash=0x294ff2e9ccc564e7`,
cobertura 50 821, 76 260 triángulos).

| Configuración | Variante verificada | GPU µs/disp (mediana) | Media ± std | Δ vs MeshEmu VS | Δ vs MeshEmu FB | Δ vs mh FALLBACK | CPU µs/disp | Píxeles |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `meshemu_vs` | MeshEmu VS-mode | 82.91 | 83.14 ± 8.83 | 0.00 % | −45.38 % | −44.98 % | 1.58 | PASS |
| `meshemu_fallback` | MeshEmu fallback forzado | 151.81 | 153.88 ± 9.59 | +83.10 % | 0.00 % | +0.74 % | 1.53 | PASS |
| `mh_fallback` | mesh-hybrid FALLBACK (sin registro) | 150.70 | 151.42 ± 4.62 | +81.76 % | −0.74 % | 0.00 % | 2.42 | PASS |
| `mh_fast` | mesh-hybrid FAST ABI11 (`compacted=1 index_r16=1 idx_size=2`) | 66.24 | 67.90 ± 2.82 | **−20.10 %** | **−56.36 %** | **−56.04 %** | 2.37 | PASS |

Con 810 grupos la escritura/lectura de índices domina el coste GPU: FAST compactado
R16 escribe 6 B/triángulo en lugar de 12 B/triángulo, elimina el relleno degenerado
(90/98 primitivas vivas por grupo) y usa un `ExecuteIndirect(DRAW_INDEXED)` con
argumentos por grupo en vez de un draw fijo. Las 4 configuraciones producen la misma
imagen byte a byte (`pixel_hash=0x46d12c32f7bd7fad`, cobertura 50 821; `big>2/255=0`,
`max_channel_delta=1/255`). Evidencia ABI11 de `mh_fast` (`compacted=1 index_r16=1
idx_size=2`, `fast_flags=0x1c3`) comprobada en warmup y en cada repetición; `failed/`
vacío y `skipped=0`.

## 3. Modo `ColdStart` — creación de PSO + primer frame

`-Mode ColdStart -Repeats 5` (`generated_at_utc=2026-12-19T05:06:55Z`). Cada repetición
es un **proceso fresco**; harness en modo `cold` (1 frame, sin warmup,
`CreatePipelineState` cronometrado y primer frame medido con fence/timestamp).
Referencia CPU 9×9; todas las repeticiones PASS (`pixel_hash=0xc8ac65937b9d7649`,
cobertura 51 044). `meshemu_cold` prepara su conversión una vez y arranca sin caché PSO
persistente. `mh_prewarmed` y `mh_cold` usan bundle ABI11 + registro NanFree;
`mh_prewarmed` ejecuta antes `mesh_warmer.exe --sdk-version 618 --sdk-path .\D3D12\`
(4/4 PSOs compilados, `pso_cache.bin` con 2 entradas compute: `cs_fast` y
`cs_fallback`) y copia `cache/pso_cache.bin`; `mh_cold` no copia `pso_cache.bin`.
`pso_cache.bin` sha256 `3d924ac944516d564021c82bd68f7690a663adbcf2c4aba0d883acc7949a4ea1`.

| Configuración | PSO create ms (mediana) | Media ± std | Primer frame ms (mediana) | GPU 1er dispatch ms (mediana) | Grabación ms (mediana) | Δ PSO vs MeshEmu | Δ vs `mh_cold` | Píxeles |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| `meshemu_cold` | 1.883 | 1.524 ± 0.539 | 0.734 | 0.182 | 36.598 | 0.00 % | — | PASS |
| `mh_prewarmed` | 11.360 | 17.618 ± 13.645 | 0.795 | 0.196 | 32.770 | +503.37 % | **−38.88 %** | PASS |
| `mh_cold` | 18.587 | 24.421 ± 23.300 | 0.720 | 0.196 | 46.756 | +887.21 % | 0.00 % | PASS |

Notas de medida:
- La primera repetición de cada configuración `mesh-hybrid` mostró un outlier alto en
  `pso_create_ms` (`mh_cold` rep1=65.05 ms, `mh_prewarmed` rep1=41.38 ms), de ahí que
  las medias sean mucho mayores que las medianas; la comparación debe hacerse con
  medianas.
- `mh_prewarmed` registró en cada repetición `emu: pso_cache cargado` (2 entradas) y
  `emu: pso_cache hit` para `cs_fast`/`cs_fallback` (10 hits totales en 5 reps),
  `0` rechazados y `0` ignorados. El cache solo persiste blobs **compute**: el stream
  gfx del warmer es sintético y no coincide con los subobjetos reales del juego, por
  lo que los blobs gfx se rechazaban con `0x80070057`; se decidió no persistirlos y
  mantenerlos en la ruta fail-safe (los PSO gfx se siguen calentando/compilando en el
  warmer y el commit de caché del driver).
- En esta pasada ruidosa las métricas de `first_frame`/`record` están dominadas por
  la grabación CPU y el ruido del host; lo robusto es que `CachedPSO` se aplica
  realmente (hits CS, sin rechazos) y que la creación de PSO de `mesh-hybrid` sigue
  siendo notablemente más lenta que `MeshEmu` por el coste de crear varios PSOs
  emulados y compilar shaders traducidos.
- Referencia de una pasada silenciosa previa (03:51Z): `meshemu_cold` 0.880 ms,
  `mh_prewarmed` 8.500 ms (−5.78 % vs `mh_cold` 9.021 ms); mismo orden y dirección.

## Metodología

- **Harness:** `scripts/bench_harness.cpp` (D3D12 standalone, MSVC + `d3d12.lib
  dxgi.lib`), basado en `refs/MeshEmu/tests/harness.cpp`: escena de `GX×GY` grupos
  (por defecto 9×9; `HARNESS_GRID_X/Y`), render target 256×256 RGBA8, `DispatchMesh`
  directo N veces en una command list, warmup separado y timestamp queries GPU
  (`EndQuery` antes/después del bucle) para aislar el coste GPU. `-Mode ColdStart`
  usa el modo `cold` del harness: mide `CreatePipelineState`, grabación, submit/fence
  del primer frame y timestamp queries alrededor del único `DispatchMesh`.
- **Shaders:** `ms_game.hlsl` (`HARNESS_MS_GAME=1`, 128 threads, thread t escribe
  vertex t; `numTris` 90/98 variables) + `ps_simple.hlsl`, compilados con DXC
  1.9.2602.17 (`ms_6_6` / `ps_6_6`). Root signature del harness: `b0: 5 dwords MESH`,
  `b1: 1 dword index_size=4` (evidencia por-draw), flags `DENY_*`.
- **Referencia de píxeles:** WARP no soporta mesh shaders en este host
  (`MeshShaderTier=0`, SM 6.2); `scripts/bench_reference.py` genera una referencia
  CPU determinista parametrizada por `--grid-x/--grid-y` y compara con el criterio de
  `refs/MeshEmu/tests/compare.py` (`max_channel_delta=1/255`, `big>2/255 = 0`).
- **Entorno limpio:** `baseEnv` del script elimina `MESH_HYBRID_CAPTURE`,
  `MESH_HYBRID_DUMP`, `MESH_HYBRID_REGISTRY`, `MESH_HYBRID_STRICT_NAN`,
  `MESH_HYBRID_PSO_CACHE`, `MESHEMU_NO_VS_MODE` y overrides del host. Las
  repeticiones miden con captura OFF; la evidencia de variante/registro/conversión
  se toma de la captura de warmup con `MESH_HYBRID_CAPTURE=1`.
- **Caché traducida ABI 11:** `cache/translated/v11/<layout_hash_hex16>/`; el
  formato `mesh_registry.bin` v1 y `meta.bin` v1 no cambian (solo ABI 11 y flags
  `INDEX_R16=1<<7`, `COMPACTED=1<<8`). La escena `ms_game` usa `max_verts=64,
  max_prims=98`: `max_groups = min(3264, 65536/64) = 1024`, `idx_region = 774144`.
- **Agility SDK:** este host Windows 10 expone SM 6.5 en el runtime inbox; el
  harness y el sample optan a `D3D12\D3D12Core.dll` 1.618.3 (SM 6.7) y el warmer
  recibe `--sdk-version 618 --sdk-path .\D3D12\` (con `D3D12Core.dll` junto a su exe
  y en el staging) para que la identidad de runtime de `pso_cache.bin` coincida.
- **Validación de resultados:** el script exige coincidencia de `pixel_hash`
  dentro de cada configuración, PASS contra la referencia, evidencia ABI11
  (`compacted=1 index_r16=1 idx_size=2`) en warmup y repeticiones, `from_cache=1
  nan_free=1`, `logs/failed/` vacío y `pso_failed=0`. En `ColdStart` exige además
  `emu: pso_cache cargado/hit`, `rechazado=0` e `ignorado=0` en cada repetición de
  `mh_prewarmed`.

## Validación de soporte ejecutada

- Build Release limpio `/W4` con 0 errores / 0 warnings; `ctest --test-dir build -C
  Release` 1/1 (`mesh_registry_tests`); `python -m unittest discover -s tests/python
  -v` 76 OK; `python tools/registry_schema.py --selftest` OK; `selftest.exe
  flags`/`topo` OK; `tools/dxil/smoke.py --selftest` OK (`i16=1 gv_i16=1 base0=1
  wave=1 atomic=1 args_region=1`, `mg=1024 idxreg=774144`).
- Sample real `D3D12MeshletRender` vía `scripts/build_and_warm.ps1 -Config Release`:
  exit 0 / `SAMPLE OK`, warmer 4/4 PSOs con `commit=ok`, `pso_cache_written=true`
  (`2` entradas CS tras la regeneración NanFree), sample `dispatch_mesh=22
  emulated=22 skipped=0`, `variant=FAST compacted=1 index_r16=1 idx_size=2
  chunks=3`, `from_cache=1 nan_free=1`, `failed/` vacío, `emu: pso_cache cargado`
  + hits CS, `0` rechazados / `0` ignorados.
- Los tres modos de `scripts/run_benchmark.ps1` (`Standard`, `Large`, `ColdStart`)
  ejecutados completos con exit 0 en la pasada fresca `2026-12-19T05:05–05:06Z`.

## Reproducción

Requisitos: VS/MSVC (C++20), CMake, Windows SDK con DXC, Python 3.10+,
`refs/MeshEmu` y `refs/D3D12MeshShaders` presentes, Agility `D3D12Core.dll` 1.618.3
(caché de `scripts/build_and_warm.ps1` o paquete NuGet).

```powershell
# Benchmark clásico 9x9
scripts/run_benchmark.ps1 -Mode Standard -Frames 1000 -Repeats 5 -Warmup 200
# Workload grande 27x30 (~10x grupos)
scripts/run_benchmark.ps1 -Mode Large -Frames 1000 -Repeats 5 -Warmup 200
# Creación de PSO + primer frame (procesos frescos)
scripts/run_benchmark.ps1 -Mode ColdStart -Repeats 5
# Sample real + pso_cache (build_and_warm)
scripts/build_and_warm.ps1 -Config Release
```

Cada ejecución escribe `build/bench/results.json`, `build/bench/summary.txt` y logs
en `build/bench/logs/`; nunca modifica `refs/`.

## Limitaciones y siguientes pasos (Hito 5C)

- **`ExecuteIndirect(DISPATCH_MESH)`**: implementado y con reset GPU del contador
  para registros con alguna dimensión 0; no se ejecutó un benchmark de rendimiento
  indirecto ni los samples `MeshletCull`/`DynamicLOD`/`MeshletInstancing` (el
  primero usa AS y sigue rechazándose por contrato). Queda como cobertura de Hito 5C.
- **CachedPSO gfx**: solo se persisten blobs compute; para cachear gfx offline haría
  falta un sidecar con el stream completo de pipeline state del juego.
- **`mesh_warmer` vs creación runtime**: el coste de `CreatePipelineState` en
  `mesh-hybrid` sigue siendo mucho mayor que `MeshEmu` en este harness; el
  `CachedPSO` ahorra una fracción significativa de mediana en creación de PSO.
  Reducir el número de PSOs emulados/optimizar el orden de creación es la línea
  natural de mejora.
- **Varianza del iGPU y del host**: el estado de reloj/power del iGPU y la carga de
  CPU del host provocan varianza entre pasadas idénticas (especialmente en escenas
  pequeñas); usar deltas relativos intra-pasada y repetir en host silencioso. Las
  métricas de `ColdStart` con 5 procesos son orientativas salvo las medianas de
  creación de PSO y la evidencia de cache hits.
- **Cuevas conocidas**: `VertexShader`/`gfx` sin `CachedPSO`; `ExecuteIndirect`
  indirecto compactado descarta grupos por encima de `max_groups` (política
  fail-safe MeshEmu); `MESH_HYBRID_NO_PSO_CACHE=1` deshabilita el cache PSO;
  `pso_cache.bin` tiene cota práctica de 256 MiB (`LoadPsoCache` rechaza ficheros
  mayores).
