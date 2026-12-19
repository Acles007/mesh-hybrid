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

## Backlog / Hito 7

- [ ] Emulación de Amplification Shaders (`MeshletCull`, `DynamicLOD`).
- [ ] Multi-cola real más allá de fail-safe skip.
- [ ] Persistencia `gfx_state.bin` integrada en `scripts/build_and_warm.ps1` para `D3D12MeshletRender`.
- [ ] Validación en juego / motor GPU-driven real.
