# Handoff (`mesh-hybrid`)

## Última herramienta usada
- **Antigravity** (2026-12-20) — **Hito 7 COMPLETADO y auditado (Fases 1–4)** en `hito-7` (`FAST_R16_DIRECT`, *dirty-tracking*, `pipeline_lib.bin`, `ColdStartHeavy`, **`AS + MS` + `LINE`**, 4/4 samples OK, 7 benchmarks OK).

## Rama y último commit
- **Rama:** `master` (merge fast-forward desde `hito-7`, tag `v0.8.0`, Release 5 publicado en GitHub)
- **Estado git:** árbol limpio tras cierre y release del Hito 7 (`v0.8.0`).

## Estado actual verificado
- **Binario:** `build/bin/Release/d3d12.dll` sha256 `85cd8354...2379abf`.
- **Higiene:** Release `/W4` (0 errores/0 warnings), `dumpbin /imports` sin `d3d12.dll`/`dxcompiler.dll`, `refs/` intacto.
- **Tests:** `ctest` 1/1 (`test_hito7_as.cpp`), Python **91/91** (`test_hito7_as_bundle.py`), `registry_schema.py --selftest` OK.
- **Samples (4/4 OK, `skipped=0`, `convert_fail=0`, `logs/failed/` vacío):**
  - `MeshletRender` (22/22 FAST), `MeshletInstancing` (24/24 FAST), `MeshletCull` (`AS+MS`+`LINE`, 55/55), `DynamicLOD` (`AS+MS`, 16/16).
  - `build_and_warm.ps1 -Config Release` OK (`pso_cache hit=1`, `from_cache=1`, `nan_free=1`).
- **Benchmarks (`docs/BENCHMARK.md`, `docs/benchmark_results.json` saneado):**
  - `Large`: `mh_fast` **57.56 µs** vs `meshemu_vs` **74.02** (**−22.24%**), vs `mh_fallback` **142.29** (**−59.55%**).
  - `IndirectLarge`: **58.43** vs **140.85 µs** (**−58.52%**). `Indirect`: **22.16** vs **24.88 µs** (**−10.93%**).
  - `Standard`: `mh_fast` 16.09 µs (min 14.19, CPU 1.76) vs `meshemu_vs` 15.08 µs (CPU 1.67).
  - `AsMs` (49.11% cull): **17.48 µs** (min 16.03), `hash=0x02441de45ad058c5`, `skipped=0`.
  - `ColdStart` 1/4: `mh_prewarmed` **1.328 / 3.833 ms** (rep1 **1.44** vs 6.08 `meshemu_cold`).
  - `ColdStartHeavy` (16 PSOs): rep1 **15.96** vs 83.13 `mh_cold` (**5.21×**) / 25.82 `meshemu_cold`; med **15.912** vs 22.737 ms.

## Trabajo en curso / archivos tocados
- F1: `src/proxy/{track,emu,proxy,emu_logic}.*`, `src/dxil/{llvm_ir,dxil_converter}.*`, `tools/analyze_meshes.py`.
- F2: `shared/pipeline_lib_cache.h`, `src/proxy/{emu,proxy}.*`, `src/warmer/*`, `tests/cpp/test_warmer_logic.cpp`.
- F3: `docs/HITO7_AS_DESIGN.md`, `src/dxil/*`, `shared/pso_cache.h`, `src/warmer/*`, `src/proxy/{emu,emu_logic,ms_meta,proxy}.*`, `scripts/{validate_samples.ps1,bench_harness.cpp,run_benchmark.ps1}`, `tests/{cpp/test_hito7_as.cpp,python/test_hito7_as_bundle.py}`.
- F4: `docs/{HITO7_CONTRACT.md,BENCHMARK.md,benchmark_results.json}`, `PROGRESS.md`, `README.md`, `HANDOFF.md`.

## Siguiente tarea exacta (1-3 pasos)
1. Planificar el Hito 8 (multi-cola real, integración de `gfx_state.bin` en `build_and_warm.ps1`, o pruebas en juego/motor GPU-driven real).

## Comandos de verificación
```powershell
git status -s
ctest --test-dir build -C Release --output-on-failure
python -m unittest discover -s tests/python
powershell -ExecutionPolicy Bypass -File scripts/validate_samples.ps1 -Config Release
```
