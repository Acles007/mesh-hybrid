# Estado del Proyecto (`mesh-hybrid`)

> **Inicio de sesión:** leer primero `HANDOFF.md` para el relevo activo.
> **Historial detallado (Hitos 0 a 5B + contratos históricos):** archivado en `docs/PROGRESS_ARCHIVE.md`.

## Resumen de hitos cerrados (Hitos 0 a 5B)

- [x] **Paso 0 — Mapeo de arquitectura:** `docs/ARCHITECTURE_MAP.md`.
- [x] **Hito 1 — Proxy único `d3d12.dll` + logger (`logs/capture.jsonl`):** cerrado y **APTO**.
- [x] **Hito 2 — Contrato binario `mesh_registry.bin` v1 + `analyze_meshes.py` + lector C++ O(1):** cerrado y **APTO**.
- [x] **Hito 3 — Conversor DXIL (FAST index-only + FALLBACK + NaN + `lower16`):** cerrado y **APTO** (`docs/HITO3_CONTRACT.md`).
- [x] **Hito 4 / 4.1 / 4.1.1 / 4.2 — `mesh_warmer.exe`, endurecimiento SEH/logs, sidecars y `D3D12MeshletRender` real:** cerrado y **APTO** (`docs/HITO4_CONTRACT.md`, `docs/HITO4_HARDENING.md`).
- [x] **Hito 5A / 5A.1 — Optimización hot-path, captura opt-in (`MESH_HYBRID_CAPTURE=1`), FAST `NanFree` y fix multi-cola:** cerrado y **APTO** (`v0.5.0`).
- [x] **Hito 5B / 5B.1 — ABI 11: índices R16 compactos, primitivas vivas, `CachedPSO` (`pso_cache.bin`) y `ExecuteIndirect(DISPATCH_MESH)` base:** cerrado y **APTO** (`v0.6.0`, `docs/HITO5B_CONTRACT.md`).

## Estado actual: Hito 6 en adelante

- [x] **Hito 6 (ABI 11 sin cambios de formato — `v0.7.0`, commit `b6e9b03`, 19/12/2026):** cerrado y **APTO CON OBSERVACIONES** por `verifier` (0 Críticos; 1 Medio + 5 Bajos; Medio #1 y Bajo #2 corregidos, Bajos #3/#4 documentados en `docs/HITO6_CONTRACT.md` §11).
  - **`ExecuteIndirect(DISPATCH_MESH)` completo:** firma simple hasta 4096 comandos, prefijos `ROOT_CONSTANT`/CBV/SRV/UAV validados contra root signature, `pCountBuffer` con pre-pass CS `cs_6_0` vía DXC COM, caché thread-local, `compacted+prefijos` degrada a FALLBACK legacy non-compacted, `MaxCommandCount=0` no-op y skip fail-safe sin llamar jamás al `ExecuteIndirect` real con `DISPATCH_MESH`.
  - **Auto-FAST (`MESH_HYBRID_AUTO_FAST` ON por defecto):** solo para PSOs sin entrada de registro (`kReasonNotFound`), sin AS, topología triángulo, layout-hash válido y bundle saneado (`NAN_SANITIZED`, nunca `NAN_FREE_FAST`); entradas conocidas/deformadas/rechazadas siguen cayendo al FALLBACK completo.
  - **FALLBACK perezoso (`fallback_deferred=1`) y endurecimiento NaN en DXIL:** verificado con evidencia en `build/lazy_fallback_evidence.log` (RGBA SHA-256 idéntico).
  - **Validación y benchmarks (`docs/BENCHMARK.md`, `docs/benchmark_results.json`, schema `mesh-hybrid-bench-hito6-v1`, DLL `8b7ad536...41227`):**
    - Build Release `/W4` limpio (0 errores/0 warnings), `ctest` 1/1, 89 tests Python OK sin skips, `registry_schema.py --selftest` OK, `refs/` intacto (772 ficheros), `shared/` sin cambios.
    - `scripts/validate_samples.ps1 -Config Release`: `ok=true` (`MeshletInstancing` 24/24 emulados con `auto_fast=1`; `MeshletCull` y `DynamicLOD` con rechazo esperado AS/topología `0x80070057`; 0 `hard_failures`).
    - Benchmark 5 modos (todas las configs PASS con píxeles idénticos por escena): `Standard` 9×9 `mh_fast` 15.324 µs (−2.70% vs `mh_fallback`, +8.53% vs `meshemu_vs`); `Large` 27×30 `mh_fast` 63.112 µs (**−55.01% vs `mh_fallback`**, **−11.19% vs `meshemu_vs`**); `Indirect` 15.041 µs (−0.06% vs `mh_fallback`); `ColdStart` `PsoCount=1/2` con `CachedPSO` 5/10 hits y 0 rechazados.

## Backlog / Posible Hito 7 (pendientes abiertos en `docs/HITO6_CONTRACT.md` §11)

- [ ] Persistencia de PSOs gráficos (`GfxFast`/`GfxFallback`) en `pso_cache.bin` (actualmente solo `CsFast`/`CsFallback`).
- [ ] Hooks de `ID3D12PipelineLibrary` y subobjects (hoy fail-safe skip).
- [ ] Multi-cola real más allá de fail-safe skip.
- [ ] Revisión de supuestos Bajo #3 (`INDIRECT_ARGUMENT` vs `COMMON` en pre-pass) y Bajo #4 (stand-in `CreateCommandSignature` >16 argumentos).
- [ ] Pruebas en juego real (una vez validados los cambios contra `refs/D3D12MeshShaders`).
