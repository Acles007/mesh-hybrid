# Handoff (`mesh-hybrid`)

## Última herramienta usada
- **Antigravity** (2026-12-19) — **Hito 6.1 completado y verificado** en la rama `hito-6.1` (Fases 1, 2 y 3 + auditoría + benchmarks + docs).

## Rama y último commit
- **Rama:** `master` (merge desde `hito-6.1`, tag `v0.7.1`, Release 4 publicado en GitHub)
- **Estado git:** árbol limpio tras cierre y release del Hito 6.1.

## Estado actual verificado
- **Binarios finales:** `d3d12.dll` sha256 `480810e1...195a79a` (`dumpbin /imports` sin `d3d12.dll` ni `dxcompiler.dll`), `mesh_warmer.exe` sha256 `b4259c06...aa3ed7`. `refs/` intacto.
- **Pruebas:** Release x64 `/W4` (0 errores/0 warnings), `ctest` 1/1 (0.11 s), Python 89/89, `registry_schema.py --selftest` OK.
- **Samples reales:**
  - `validate_samples.ps1 -Config Release`: `MeshletInstancing` 24/24 FAST (`skipped=0`, `warn_err=0`); `MeshletCull`/`DynamicLOD` rechazo limpio `0x80070057`.
  - `build_and_warm.ps1 -Config Release -SkipBuild -SkipSampleExe`: `D3D12MeshletRender` 22/22 emulados (`from_cache=1`, `nan_free=1`, `skipped=0`, `pso_cache hit=1 rejected=0`).
- **Benchmark 7 configuraciones (`docs/BENCHMARK.md`, `docs/benchmark_results.json`):**
  - `Standard` 9×9: `mh_fast` 20.633 µs (−14.39% vs `mh_fallback`).
  - `Large` 27×30: `mh_fast` 81.566 µs (**−48.69%** vs `mh_fallback`, +4.67% vs `meshemu_vs`).
  - `Indirect` 9×9: `mh_fast` 24.202 µs (+11.91%, ruido iGPU).
  - `IndirectLarge` 27×30: `mh_fast` 87.474 µs (**−38.61%** vs `mh_fallback`, hash `0x46d12c32f7bd7fad`, `skipped=0`).
  - `ColdStart` `pso_cache.bin` v2 (`PsoCount=1/2/4`): `mh_prewarmed` **2.041 / 2.834 / 4.705 ms** (`entries=4/8/16`, 4 `cs_fast` + 4 `gfx_fast` hits, 0 rechazados); `PSO[0]` 8.677→1.824 ms (−79.0%).

## Trabajo en curso / archivos tocados
- `shared/pso_cache.h`, `src/dxil/{null_vs_blob.h,dxil_converter.cpp}`, `src/proxy/{ms_meta.h,ms_meta.cpp,emu.h,emu.cpp,proxy.cpp}`, `src/warmer/{warmer_d3d12.h,warmer_d3d12.cpp,main.cpp}`.
- `scripts/run_benchmark.ps1`, `tests/cpp/{test_hito6_signature.cpp,test_warmer_logic.cpp}`.
- `docs/{HITO6_1_CONTRACT.md,BENCHMARK.md,benchmark_results.json}`, `PROGRESS.md`, `HANDOFF.md`.

## Siguiente tarea exacta (1-3 pasos)
1. Planificar e iniciar el Hito 7 (Amplification Shaders `MeshletCull`/`DynamicLOD`, multi-cola real, `gfx_state.bin` en `build_and_warm.ps1`, o pruebas en juego real).

## Comandos de verificación
```powershell
git status -s
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
python -m unittest discover -s tests/python
powershell -ExecutionPolicy Bypass -File scripts/validate_samples.ps1 -Config Release
```
