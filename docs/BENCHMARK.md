# Benchmark: `mesh-hybrid` vs `MeshEmu` original

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Fecha: 2026-12-18. Host: Windows 10 IoT Enterprise LTSC 19044, GPU **AMD Radeon (TM) Graphics** (iGPU, `MeshShaderTier=0` real, sin mesh shaders hardware).
> Última ejecución completa: `2026-12-18T21:15:53Z` (N=1000, warmup=200, 5 repeticiones intercaladas) con `build/bin/Release/d3d12.dll` sha256 `f6fc8607b6898eed879bd50747f7f293d37c0c3789082904ff65c3ccedcc526c` y MeshEmu `0.3.1-beta` sha256 `152034c181430e84e2a63d11b42164a357cc4cbdaffb5c59b22bc7d9b70d5e4d`.

## Resumen

Mismo harness, mismos shaders, misma escena, misma GPU y mismo runtime (Agility SDK `D3D12Core.dll` 1.618.3) para las 4 configuraciones:

| Configuración | Variante verificada | Mediana µs/dispatch | Media ± std | ms/frame eq | FPS eq | Δ vs MeshEmu VS | Δ vs MeshEmu FB | Δ vs mh FALLBACK | CPU µs/dispatch | Píxeles |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `meshemu_vs` | MeshEmu VS-mode (index-only CS + mesh como VS) | 14.32 | 14.30 ± 0.50 | 0.014323 | 69 816 | 0.00 % | −5.44 % | −9.66 % | 1.47 | PASS |
| `meshemu_fallback` | MeshEmu fallback forzado (`MESHEMU_NO_VS_MODE=1`) | 15.15 | 18.33 ± 8.11 | 0.015147 | 66 020 | +5.75 % | 0.00 % | −4.47 % | 1.43 | PASS |
| `mh_fallback` | mesh-hybrid FALLBACK (sin registro) | 15.86 | 16.44 ± 2.18 | 0.015855 | 63 070 | +10.70 % | +4.68 % | 0.00 % | 2.13 | PASS |
| `mh_fast` | mesh-hybrid FAST (`STATIC_FAST_PATH`, registro, NanFreeFast) | 15.52 | 15.94 ± 1.32 | 0.015522 | 64 425 | +8.37 % | +2.48 % | −2.10 % | 2.13 | PASS |

Δ % = `(config − baseline) / baseline × 100`; negativo = más rápido que la baseline. `ms/frame` = `gpu_us_per_dispatch / 1000`; `FPS eq = 1000 / ms/frame`. La repetición `meshemu_fallback` rep1 tuvo un outlier de 32.77 µs (de ahí su media/std alta; la mediana es 15.15 µs).

**Conclusión honesta (ejecución 21:15:53Z):** `mesh-hybrid FAST` queda **+8.37 % en GPU** respecto a `MeshEmu VS-mode` (15.52 vs 14.32 µs/dispatch) y −2.10 % respecto a su propio FALLBACK; en CPU consume **2.13 µs/dispatch** frente a **1.47 µs** de MeshEmu. Frente al baseline original de la release (47.93 µs GPU / 27.66 µs CPU de `mh_fast`), la mejora es muy grande sobre todo en CPU (~27.7 → ~2.1 µs/dispatch, ~13×): la Fase 1 sacó la captura/telemetría del hot path (captura opt-in OFF por defecto) y la Fase 2 añadió la variante FAST `NAN_FREE_FAST` para assets verificados finitos, caché por `ClState`, binds invariantes izados y reserva del upload ring O(chunks). Las 4 configuraciones producen la **misma imagen byte a byte** (`pixel_hash=0xc8ac65937b9d7649`, 51 044 píxeles cubiertos), validada contra una referencia CPU determinista con el criterio de `refs/MeshEmu/tests/compare.py` (`max_channel_delta=1/255`, `big>2/255 = 0`).

**Variancia del iGPU (importante):** el estado de reloj/power del iGPU provoca mucha varianza entre ejecuciones completas idénticas (misma DLL/shaders/`pixel_hash`). En la misma sesión de benchmark se observaron: `20:23:26Z` ~14.8–15.5 µs GPU (`mh_fast` 14.82 / `meshemu_vs` 15.24, −2.7 %), `20:42:02Z` ~14.2–16.1 µs (`mh_fast` 15.19 / `meshemu_vs` 14.34, +5.9 %) y `21:15:53Z` (reportada arriba) ~14.3–15.9 µs (`mh_fast` 15.52 / `meshemu_vs` 14.32, +8.4 %). En una pasada más lenta con la DLL previa se midieron ~38.5–39.0 µs para las 4 configuraciones. Usar los **deltas relativos dentro de cada pasada** y no comparar µs absolutos entre sesiones; la conclusión robusta es que el GPU de `mesh-hybrid` está en el mismo orden que MeshEmu (±~9 % según pasada) y que el CPU bajó ~13× respecto al baseline original.

## Metodología

- **Harness:** `scripts/bench_harness.cpp` (D3D12 standalone, MSVC + `d3d12.lib dxgi.lib`), basado en el enfoque de `refs/MeshEmu/tests/harness.cpp`: escena de 9×9 grupos de mesh shader, render target 256×256 RGBA8, `DispatchMesh` directo N veces en una command list, warmup separado y **timestamp queries GPU** (`EndQuery` antes/después del loop) para aislar el coste GPU de los dispatches. Reporta `gpu_ms_total`, `gpu_us_per_dispatch`, `cpu_ms_total` (grabación), `wall_ms_total`, `pixel_hash` y cobertura.
- **Shaders:** `ms_game.hlsl` (`HARNESS_MS_GAME=1`, 128 threads, thread t escribe vertex t) + `ps_simple.hlsl`, compilados con DXC 1.9.2602.17 (`ms_6_6` / `ps_6_6`). Es el shader de forma de juego de MeshEmu y la misma RS (`b0: 5 dwords MESH`, `b1: 1 dword index_size=4`, flags `DENY_*`) para las 4 configuraciones.
- **Workload:** `direct`, `N=1000` dispatches medidos por repetición, `warmup=200`, **5 repeticiones intercaladas** por configuración. `baseEnv` del script limpia `MESH_HYBRID_CAPTURE`, `MESH_HYBRID_DUMP`, `MESH_HYBRID_REGISTRY`, `MESH_HYBRID_STRICT_NAN` y el resto de overrides para que el entorno del host no contamine las medidas.
- **Variantes verificadas en logs** (no solo asumidas):
  - `meshemu_vs`: `convert.py` → `VS mode (mesh shader as vertex shader, index-only CS)` y `meshemu.log` → `mesh PSO ... -> emulated`.
  - `meshemu_fallback`: conversión con `MESHEMU_NO_VS_MODE=1` en caché separada → `fallback (disabled): 24B/vertex`.
  - `mh_fallback`: warmup con captura ON → `variant=FALLBACK`, `mesh_group_id=0`, `fast=0 fallback=1`, `ConvertMeshShader ... from_cache=0 allow_fast=1 force_fallback=0 nan_free=0 fast_flags=0x7 fast_bytes=4812/5164 fallback_bytes=5376/3996`; sin registro (`registry no cargado (fallback total)`). Reps con captura OFF (`proxy_attach=1`, `session_start=1`, `dispatch_events=0`, `pso_failed=0`) y `failed/` vacío.
  - `mh_fast`: generación de bundle sanitizado → prewarm con el registro antiguo que fuerza reconversión atómica a NanFreeFast (`from_cache=0 allow_fast=1 force_fallback=0 nan_free=1 fast_flags=0x43 fast_bytes=4812/4688`) → regeneración de `mesh_registry.bin` con `scripts/bench_make_registry.py` (`layout_hash=0xf2b6adec211d240d`, `mesh_group_id=1337`, `STATIC_FAST_PATH`, `fast_flags=0x43`, `fast_nan_free=true`, `fast_nan_sanitized=false`, `fallback_flags=0x5`, `artifact_crc32=0x5d14d72a`, `entry_crc32=0xc986be4b`) → warmup final con captura ON (`from_cache=1 nan_free=1`, `variant=FAST`, `mesh_group_id=1337`, `registry cargado: entries=1`, `failed/` vacío). Reps con captura OFF (`proxy_attach=1`, `session_start=1`, `dispatch_events=0`, `pso_failed=0`) y `failed/` vacío.
  - **Fallo esperado no fatal del prewarm:** antes de regenerar el registro, el `artifact_crc32` antiguo provoca `CreatePipelineState(fast_validation) reason=artifact_crc_mismatch` en `runs/mh_fast/logs/prewarm_nanfree/failed/`; el script lo documenta y solo exige `failed/` vacío en el warmup final y en las repeticiones.
- **Referencia de píxeles:** en este host **WARP no soporta mesh shaders** (`MeshShaderTier=0`, `HighestShaderModel=0x62`, FL 12_2 no soportado incluso con Agility 1.618.3), así que `scripts/bench_reference.py` genera una referencia CPU determinista de la misma escena y compara con el criterio de `compare.py`. El script usa WARP automáticamente si el host lo soporta.
- **Agility SDK:** con el runtime inbox de este Windows 10 la GPU expone SM 6.5 y `MeshEmu` v0.3.1 falla al crear su CS SM 6.6 (`E_INVALIDARG`). El harness opta a `D3D12\D3D12Core.dll` 1.618.3 (SM 6.7) tanto para `MeshEmu` como para `mesh-hybrid`; ambos proxies se ejecutan bajo el mismo runtime.
- **Notas de Fase 1/2 (Hito 5A):**
  - Fase 1: `MESH_HYBRID_CAPTURE`/`MESH_HYBRID_DUMP` son opt-in; con captura OFF se suprimen los eventos capture-only (`dispatch_mesh`, `pso`, `buffer_write`, etc.) pero `proxy_attach`/`session_start`, diagnósticos forzados (`DiagLog`) y fallos síncronos en `logs/failed/` siguen activos. Las repeticiones miden en ese modo; la evidencia de variante/registro/conversión se toma de la captura de warmup con captura ON.
  - Fase 2: `kVariantFlagNanFreeFast=1<<6` (`fast_flags=0x43 = AVAILABLE|INDEX_ONLY|NAN_FREE_FAST`), `trust_asset_finite` solo desde entradas de registro `STATIC_FAST_PATH|ASSET_VERIFIED` sin deformación/fallback obligatorio, `MESH_HYBRID_STRICT_NAN=1` fuerza saneamiento siempre, bits reservados ≥7 rechazados, NanFree nunca en fallback, y un bundle NanFree no se reutiliza si el request no permite NanFree (se reconvierte y publica atómicamente el bundle sanitizado). El formato binario de `mesh_registry.bin` y `meta.bin` (v1, `convert_abi=10`) no cambia.
  - Fail-safe multi-cola: solo se desactiva la emulación cuando otra cola distinta ejecuta realmente una command list con slots emulados; la mera creación de una cola directa auxiliar (p.ej. overlays como RTSS) no degrada la emulación.
- **Validación de soporte ejecutada:** build Release limpio `/W4` con 0 errores/0 warnings; `ctest --test-dir build -C Release --output-on-failure` 1/1 PASS; `python -m unittest discover -s tests/python -v` 74 OK; `selftest.exe flags` y `selftest.exe topo` OK. Sample real `D3D12MeshletRender` vía `scripts/build_and_warm.ps1 -Config Release -SkipSampleExe`: `from_cache=1 nan_free=1`, `variant=FAST`, `dispatch_mesh=22 emulated=22 skipped=0`, `failed/` vacío, `SAMPLE OK`.

## Reproducción

Requisitos: VS/MSVC (C++20), CMake, Windows SDK con DXC, Python 3.10+, `refs/MeshEmu` clonado (ver README), Agility `D3D12Core.dll` 1.618.3 (caché de `scripts/build_and_warm.ps1` o `~/.nuget/packages/microsoft.direct3d.d3d12/1.618.3`).

```powershell
scripts/run_benchmark.ps1 -Frames 1000 -Repeats 5 -Warmup 200
```

El script compila/copia todo en `build/bench/` (nunca modifica `refs/`), genera `build/bench/results.json` + `build/bench/summary.txt` y logs en `build/bench/logs/`. Comprueba que la variante esperada aparece en logs (`nan_free=1`, `fast_flags=0x43`, `from_cache=1` en warmup final; `from_cache=0 nan_free=1` en prewarm), que las reps tienen captura OFF con `proxy_attach`/`session_start` y `pso_failed=0`/`failed/` vacío, y que el `pixel_hash` coincide antes de aceptar cada resultado.

## Interpretación y siguientes pasos

- **Corrección:** las 4 rutas son equivalentes píxel a píxel en este workload; no se observaron artefactos ni draws saltados (`skipped=0`, `logs/failed/` vacío en warmups/reps).
- **Coste GPU:** con Fase 1/2, `mesh-hybrid` está en el mismo orden de magnitud que `MeshEmu` (±~9 % según la pasada del iGPU: −2.7 %, +5.9 % y +8.4 % en tres ejecuciones completas). En la última pasada `mh_fast` queda −2.10 % respecto a `mh_fallback`; la ganancia de NanFreeFast es modesta en este microbenchmark (VS FAST 4688 B vs 5164 B sanitizado y menos selects/checks), pero elimina el saneamiento por vértice en la ruta FAST verificada sin tocar el fallback, que sigue siempre saneado. Los binds izados y la eliminación de UAV barriers redundantes dejan el coste GPU a la par de MeshEmu; el estado de reloj/power del iGPU domina la variación absoluta.
- **Coste CPU:** ~2.13 µs/dispatch en `mh_fast`/`mh_fallback` vs ~27.7 µs del baseline original (~13× menos) y ~1.45 µs de MeshEmu. El coste restante sobre MeshEmu es ~0.66 µs/dispatch (gestión de slots, restauración de estado y tracking de root args/CL); candidatos a siguiente iteración: reducir aún más el tracking por hook y el trabajo por dispatch en command lists con estado estable.
- **FAST vs FALLBACK:** la escena de 81 grupos es pequeña; conviene repetir el benchmark con escenas/cargas mayores (p.ej. `D3D12MeshletRender` con muchos objetos y/o `ms_game` con más grupos) y con frames completos (clear/present), además de medir `ExecuteIndirect(DISPATCH_MESH)` cuando se emule.
- **Caveats:** los números son microbenchmark de un iGPU con memoria compartida, no FPS de juego; no incluyen compilación de PSO ni warm-up de shaders (se mide el loop de dispatches ya convertido). La varianza de estado de reloj/power del iGPU es alta (~2.5× en tiempo GPU absoluto entre pasadas idénticas): usar los deltas relativos dentro de cada pasada y repetir antes de sacar conclusiones de rendimiento fino. No usar estos % como estimación directa de FPS en un juego.
