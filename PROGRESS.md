# Estado del Proyecto (`mesh-hybrid`)

> **Inicio de sesión:** leer primero `HANDOFF.md` para el relevo activo.
> **Historial detallado (Hitos 0 a 5B + contratos históricos):** archivado en `docs/PROGRESS_ARCHIVE.md`.

## Resumen de hitos cerrados

- [x] **Paso 0 — Mapeo de arquitectura:** `docs/ARCHITECTURE_MAP.md`.
- [x] **Hito 1 — Proxy único `d3d12.dll` + logger (`logs/capture.jsonl`):** **APTO**.
- [x] **Hito 2 — Contrato binario `mesh_registry.bin` v1 + `analyze_meshes.py` + lector C++ O(1):** **APTO**.
- [x] **Hito 3 — Conversor DXIL (FAST index-only + FALLBACK + NaN + `lower16`):** **APTO** (`docs/HITO3_CONTRACT.md`).
- [x] **Hito 4 / 4.1 / 4.1.1 / 4.2 — `mesh_warmer.exe`, endurecimiento SEH/logs, sidecars y `D3D12MeshletRender` real:** **APTO** (`docs/HITO4_CONTRACT.md`, `docs/HITO4_HARDENING.md`).
- [x] **Hito 5A / 5A.1 — Optimización hot-path, captura opt-in, FAST `NanFree` y fix multi-cola:** **APTO** (`v0.5.0`).
- [x] **Hito 5B / 5B.1 — ABI 11: índices R16 compactos, primitivas vivas, `CachedPSO` y `ExecuteIndirect(DISPATCH_MESH)` base:** **APTO** (`v0.6.0`, `docs/HITO5B_CONTRACT.md`).
- [x] **Hito 6 (ABI 11 — `v0.7.0`, commit `b6e9b03`):** **APTO CON OBSERVACIONES** (`docs/HITO6_CONTRACT.md`). `ExecuteIndirect` con prefijos + `pCountBuffer`, auto-FAST, FALLBACK perezoso, endurecimiento NaN y benchmark 5 modos.
- [x] **Hito 6.1 (ABI 11, `pso_cache.bin` v2 — rama `hito-6.1`, 19/12/2026):** cerrado y verificado (`docs/HITO6_1_CONTRACT.md`, `docs/BENCHMARK.md`, `docs/benchmark_results.json`, `d3d12.dll` sha256 `480810e1...195a79a`).
  - **Perfilado `ColdStart` + reducción coste fijo:** telemetría opt-in `MESH_HYBRID_PROFILE_PSO=1`, `NullVsBytecode()` precompilado (`src/dxil/null_vs_blob.h`, `standin_ms` 3.742→0.131 ms) y `ExtractMsMetaFromDxbc` PSV0/SFI0 + caché en RAM (`meta_ms` 2.922→0.010 ms). `PSO[0]`: **8.677 → 1.824 ms** (−79.0%).
  - **`pso_cache.bin` v2 (`GfxFast`/`GfxFallback`):** `kVersion=2`, `IsSafePodGfxSubobject` (verificado contra `d3d12.h`), `ComputeGfxAuxHash`, `gfx_state.bin` atómico y consumo `CachedPSO` GFX (incluyendo `DeferredFallback`). `PsoCount=1/2/4`: `entries=4/8/16`, **4/4 hits `cs_fast` + 4/4 `gfx_fast`**, 0 rechazados; `mh_prewarmed` **2.041 / 2.834 / 4.705 ms**.
  - **`ExecuteIndirect` endurecido + `IndirectLarge` (27×30):** stand-in `DISPATCH` ampliado de 16 a 64 args, check `normBuf` antes de barreras, tests 17/64/65 args y regresiones `pso_cache` v2. `IndirectLarge`: `mh_fast` **87.474 µs** vs `mh_fallback` **142.489 µs** (**−38.61%**; −45.97% en pasada Fase 2), hash exacto, `skipped=0`.
  - **Hooks `ID3D12PipelineLibrary`/`1`:** `CreatePipelineLibrary` (44), `StorePipeline` (8, omite stand-ins vía `IsEmuPso`), `LoadGraphicsPipeline` (9), `LoadComputePipeline` (10), `LoadPipeline` (13, delega MS y rechaza AS+MS `0x80070057`).
  - **Auditoría:** Release `/W4` 0 errores/0 warnings, `d3d12.dll` sin imports de `d3d12.dll`/`dxcompiler.dll`, `refs/` limpio, `ctest` 1/1, Python 89/89, `selftest` OK, `validate_samples.ps1` OK (`MeshletInstancing` 24/24 FAST), `build_and_warm.ps1` OK (`D3D12MeshletRender` 22/22 emulados, `from_cache=1`, `nan_free=1`), 7 benchmarks PASS.

- [x] **Hito 7 (ABI 11, `pipeline_lib.bin` + `AS + MS` — rama `hito-7`, 20/12/2026):** cerrado y verificado (`docs/HITO7_CONTRACT.md`, `docs/HITO7_AS_DESIGN.md`, `docs/BENCHMARK.md`, `docs/benchmark_results.json`, `d3d12.dll` sha256 `85cd8354...2379abf`), listo para revisión y release `v0.8.0` (sin merge/push a `master`).
  - **Fase 1 (Hot-path GPU/CPU):** dirty-tracking + lazy restore en `ClState`/`FlushEmuStateIfActive`, variante **`FAST_R16_DIRECT`** (sin wave ops/atómicos/`ExecuteIndirect` cuando no hay culling dinámico) y benchmark intercalado. `Large` (27×30): `mh_fast` **57.56 µs** vs `meshemu_vs` **74.02 µs** (**−22.24%**) y `mh_fallback` **142.29 µs** (**−59.55%**); `IndirectLarge`: **58.43 µs** (**−58.52%**); `Standard` (9×9): 16.09 vs 15.08 µs (CPU 1.76 vs 1.67 µs).
  - **Fase 2 (Precarga SCSKiller):** `OnDeviceCreated`, stand-in `CachedPSO` reuse, dedup RS, **`ID3D12PipelineLibrary1`** (`shared/pipeline_lib_cache.h`, `cache/pipeline_lib.bin` con fallback a `pso_cache.bin` v2), `--pipeline-lib`/`--target-exe`, y `ColdStartHeavy` (16 shaders no triviales). `ColdStart` `PsoCount=1`: **1.328 ms** (−34.9% vs v0.7.1; rep1 **1.44 ms** vs 6.08 ms `meshemu_cold`); `ColdStartHeavy` rep1: **15.96 ms** vs 83.13 ms `mh_cold` (**5.21×**) y 25.82 ms `meshemu_cold`. 0 blobs rechazados.
  - **Fase 3 (Amplification Shaders `AS + MS` + `LINE`):** `ConvertAs` + `ConvertMs(has_as=true)` con copia tipada `CollectPayloadFields` (sin `bitcast` TGSM), `asDispatchArgBuf` (sin conflicto `UAV`/`INDIRECT_ARGUMENT`), `MetaFile::reserved[0..2]`, `PsoStage::AsCs=4`/`JobStage::AsCs=4`, `Hk_PlLoadPipeline`, `test_hito7_as.cpp`, `test_hito7_as_bundle.py`, y `-Mode AsMs` (49.11% culling real, GPU **17.48 µs**).
  - **Auditoría Fase 4:** Release x64 `/W4` 0 errores/0 warnings, `dumpbin /imports` sin `d3d12.dll`/`dxcompiler.dll`, `refs/` intacto, `ctest` 1/1, Python **91/91**, `registry_schema.py --selftest` OK, `validate_samples.ps1` **4/4 OK** (`MeshletRender`, `MeshletInstancing`, `MeshletCull`, `DynamicLOD`, `skipped=0`, `logs/failed/` vacío), `build_and_warm.ps1` OK, 7 modos de benchmark OK.

- [x] **Hito 8A (ABI 11, `v0.9.0-alpha.0`, `meta_index.bin` + `EmuStandInPso` + `Barrier Fusion` — rama `hito-8` → `master`, 21/12/2026):** cerrado, verificado y publicado (`docs/HITO8A_CONTRACT.md`, `docs/BENCHMARK.md`, `docs/benchmark_results.json`, `d3d12.dll` sha256 `1a9eda40...a0b8a08`).
  - **Bloque 1 (`Zero-Parse O(1)` + `EmuStandInPso`):** `shared/meta_index.h` (`MHMI v1` byte-a-byte con Rust `v0.9.0`), emisión de `meta_index.bin` desde `mesh_warmer.exe`, carga única en `OnDeviceCreated`, bypass total de SHA-256/parseo DXIL/`ms_meta`/`ConvertMs`/DXC en hit, dedup `csPsoCache` + RS auxiliares y wrapper COM ligero `EmuStandInPso`. `ColdStart` `PsoCount=1/4`: **0.324 / 0.814 ms** (**−69.4% / −69.8%** vs `meshemu_cold`); `ColdStartHeavy (16 PSOs)`: mediana **2.322 ms** (**−76.03%** vs `meshemu_cold`, **−81.34%** vs `mh_cold`, **0.145 ms/PSO**), rep1 frío **2.57 ms** vs 56.36 ms `mh_cold` (**21.9×**).
  - **Bloque 2 (`Barrier Fusion` + anillo scratch multi-slot):** `MESH_HYBRID_BARRIER_FUSION=auto|off`, anillo `{32,16,8,1} × 2 MiB`, empaquetado compacto FAST, agrupación estable CS (`PlanCsEmissionOrder`), hooks CL/CL4 verificados contra `d3d12.h` y `-Mode MultiDispatch`. `Standard` (9×9): **12.81 µs** vs 13.95 `meshemu_vs` (**−8.18%**, CPU **0.85** vs 1.57 µs); `Large` (27×30): **58.51 µs** (**−18.32%** vs `meshemu_vs`, **−55.39%** vs `mh_fallback`, CPU **0.79 µs**); `IndirectLarge`: **55.88 µs** (**−59.41%**); `MultiDispatch (N=32)`: **11.82 µs** GPU (**−10.93%**) y **0.52** vs 1.73 µs CPU (**3.33×**); `AsMs`: **12.59 µs** (49.11% cull).
  - **Bloque 3 (verificación y cierre):** Release x64 `/W4` 0 errores/0 warnings, `dumpbin` 0 imports prohibidos y **70 exports exactos**, `ctest` 1/1 (9/9 suites, incluye `test_hito8_meta_index` y `test_hito8_barrier_fusion`), Python **91/91**, `registry_schema.py --selftest` OK, `validate_samples.ps1` **4/4 OK** (`skipped=0`, `logs/failed/` vacío), 9/9 benchmarks PASS, `refs/` limpio.

## Backlog / Hito 8

- [ ] Multi-cola real más allá de fail-safe skip.
- [ ] Persistencia `gfx_state.bin` integrada en `scripts/build_and_warm.ps1` para `D3D12MeshletRender`.
- [ ] Optimización `FAST` / `R16` sobre `AS + MS` y eliminación de `ExecuteIndirect` intermedio cuando el payload sea estático.
- [ ] Validación en juego / motor GPU-driven real.
