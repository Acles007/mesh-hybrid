# Handoff (`mesh-hybrid`)

## Última herramienta usada
- **Antigravity** (2026-12-19) — Configuración del protocolo de relevo OpenCode <-> Antigravity tras el cierre del Hito 6 en OpenCode.

## Rama y último commit
- **Rama:** `master` (sincronizada con `origin/master`)
- **Último commit:** `b6e9b03` (`v0.7.0`) — *Hito 6 (ABI 11): ExecuteIndirect(DISPATCH_MESH) with prefixes/countBuffer, auto-FAST, lazy FALLBACK, DXIL NaN hardening and 5-mode benchmark*

## Estado actual verificado
- **Hito 6 (ABI 11):** cerrado y **APTO CON OBSERVACIONES** (0 Críticos; Medio #1 y Bajo #2 corregidos; Bajos #3/#4 documentados en `docs/HITO6_CONTRACT.md` §11).
- **Contratos intactos:** `shared/mesh_registry.h`, `tools/registry_schema.py` y `shared/pso_cache.h` sin cambios de formato (ABI 11).
- **Pruebas verificadas en Hito 6:**
  - Build Release x64 `/W4` limpio (0 errores / 0 warnings) y `ctest --test-dir build -C Release` 1/1 OK.
  - `python -m unittest discover -s tests/python` 89/89 OK y `python tools/registry_schema.py --selftest` OK.
  - `scripts/validate_samples.ps1 -Config Release` `ok=true` (`MeshletInstancing` 24/24 emulados con `auto_fast=1`; `MeshletCull`/`DynamicLOD` rechazo esperado `0x80070057`).
  - Benchmark 5 modos PASS (`Standard` 15.324 µs, `Large` 63.112 µs = −55.01% vs `mh_fallback` / −11.19% vs `meshemu_vs`, `Indirect` 15.041 µs, `ColdStart` 1 y 2 PSOs con `CachedPSO` 5/10 hits y 0 rechazados).
- **Higiene del repo:** `audit_cierre/` y `reaudit_gpu_leak/` ya están en `.gitignore` y no están rastreados por git.

## Trabajo en curso / archivos tocados
- Preparación de relevo sin cambios en `src/`, `tools/`, `shared/` ni `refs/`:
  - `docs/PROGRESS_ARCHIVE.md` (historial detallado Hitos 0–5B archivado).
  - `PROGRESS.md` (índice breve < 4 KB desde Hito 6).
  - `HANDOFF.md` (este archivo de relevo).
  - `AGENTS.md` (añadido protocolo de relevo OpenCode <-> Antigravity).
  - `.agents/skills/relevo/SKILL.md` (skill `/relevo` para Antigravity).

## Siguiente tarea exacta (1-3 pasos)
1. Revisar `git status` / `git diff` y hacer commit del protocolo de relevo en `master`.
2. Definir el objetivo del Hito 7 a partir de `docs/HITO6_CONTRACT.md` §11 (p. ej. `ID3D12PipelineLibrary`/subobjects, persistencia gfx en `pso_cache.bin`, o validación en juego real).
3. Antes de editar `src/`, acordar contrato/plan del Hito 7 y validar siempre contra `refs/D3D12MeshShaders`.

## Comandos de verificación
```powershell
git status
cmake -B build -A x64; cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
python -m unittest discover -s tests/python -v
python tools/registry_schema.py --selftest
powershell -ExecutionPolicy Bypass -File scripts/validate_samples.ps1 -Config Release
```
