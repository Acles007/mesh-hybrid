# Benchmark: `mesh-hybrid` vs `MeshEmu` original

> Datos en bruto saneados: [`docs/benchmark_results.json`](benchmark_results.json).
> Script reproducible: [`scripts/run_benchmark.ps1`](../scripts/run_benchmark.ps1).
> Fecha: 2026-12-18. Host: Windows 10 IoT Enterprise LTSC 19044, GPU **AMD Radeon (TM) Graphics** (iGPU, `MeshShaderTier=0` real, sin mesh shaders hardware).

## Resumen

Mismo harness, mismos shaders, misma escena, misma GPU y mismo runtime (Agility SDK `D3D12Core.dll` 1.618.3) para las 4 configuraciones:

| Configuración | Variante verificada | Mediana µs/dispatch | Media ± std | ms/frame eq | FPS eq | Δ vs MeshEmu VS | Δ vs MeshEmu FB | Δ vs mh FALLBACK | CPU µs/dispatch | Píxeles |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `meshemu_vs` | MeshEmu VS-mode (index-only CS + mesh como VS) | 40.90 | 40.87 ± 2.14 | 0.040904 | 24 447 | 0.00 % | −3.15 % | −15.27 % | 2.25 | PASS |
| `meshemu_fallback` | MeshEmu fallback forzado (`MESHEMU_NO_VS_MODE=1`) | 42.24 | 42.27 ± 1.04 | 0.042235 | 23 677 | +3.26 % | 0.00 % | −12.51 % | 2.24 | PASS |
| `mh_fallback` | mesh-hybrid FALLBACK (sin registro) | 48.28 | 49.09 ± 1.59 | 0.048276 | 20 714 | +18.02 % | +14.30 % | 0.00 % | 27.89 | PASS |
| `mh_fast` | mesh-hybrid FAST (`STATIC_FAST_PATH`, registro) | 47.93 | 48.03 ± 1.37 | 0.047931 | 20 864 | +17.18 % | +13.48 % | −0.72 % | 27.66 | PASS |

Δ % = `(config − baseline) / baseline × 100`; negativo = más rápido que la baseline. `ms/frame` = `gpu_us_per_dispatch / 1000`; `FPS eq = 1000 / ms/frame`.

**Conclusión honesta:** en este microbenchmark (1 shader, 9×9 grupos, 256×256, sin present ni frame de juego completo), `MeshEmu` original es ~17 % más rápido en tiempo GPU que `mesh-hybrid FAST` y ~14 % que `mesh-hybrid FALLBACK`; `mesh-hybrid` además consume ~12× más CPU por dispatch en la grabación. La diferencia FAST vs FALLBACK de `mesh-hybrid` es pequeña y no concluyente en esta escena (ruido de iGPU; otra pasada dio −4.8 %). Las 4 configuraciones producen la **misma imagen byte a byte** (`pixel_hash=0xc8ac65937b9d7649`, 51 044 píxeles cubiertos), validada contra una referencia CPU determinista con el criterio de `refs/MeshEmu/tests/compare.py` (`max_channel_delta=1/255`, `big>2/255 = 0`).
## Metodología

- **Harness:** `scripts/bench_harness.cpp` (D3D12 standalone, MSVC + `d3d12.lib dxgi.lib`), basado en el enfoque de `refs/MeshEmu/tests/harness.cpp`: escena de 9×9 grupos de mesh shader, render target 256×256 RGBA8, `DispatchMesh` directo N veces en una command list, warmup separado y **timestamp queries GPU** (`EndQuery` antes/después del loop) para aislar el coste GPU de los dispatches. Reporta `gpu_ms_total`, `gpu_us_per_dispatch`, `cpu_ms_total` (grabación), `wall_ms_total`, `pixel_hash` y cobertura.
- **Shaders:** `ms_game.hlsl` (`HARNESS_MS_GAME=1`, 128 threads, thread t escribe vertex t) + `ps_simple.hlsl`, compilados con DXC 1.9.2602.17 (`ms_6_6` / `ps_6_6`). Es el shader de forma de juego de MeshEmu y la misma RS (`b0: 5 dwords MESH`, `b1: 1 dword index_size=4`, flags `DENY_*`) para las 4 configuraciones.
- **Workload:** `direct`, `N=1000` dispatches medidos por repetición, `warmup=200`, **5 repeticiones intercaladas** por configuración para reducir deriva de relojes/timers del iGPU.
- **Variantes verificadas en logs** (no solo asumidas):
  - `meshemu_vs`: `convert.py` → `VS mode (mesh shader as vertex shader, index-only CS)` y `meshemu.log` → `mesh PSO ... -> emulated`.
  - `meshemu_fallback`: conversión con `MESHEMU_NO_VS_MODE=1` en caché separada → `fallback (disabled): 24B/vertex`.
  - `mh_fallback`: captura sin registro → `variant=FALLBACK`, `mesh_group_id=0`, `fast=0 fallback=1`.
  - `mh_fast`: registro generado con `scripts/bench_make_registry.py` (`layout_hash=0xf2b6adec211d240d`, `mesh_group_id=1337`, `STATIC_FAST_PATH`, `artifact_crc32=0x7f79fe0a`, `flags=NAN_SANITIZED|INDEX_ONLY_FASTPATH|ASSET_VERIFIED`) → `variant=FAST`, `mesh_group_id=1337`, `from_cache=1 allow_fast=1`, `fast=1 fallback=1`.
- **Referencia de píxeles:** en este host **WARP no soporta mesh shaders** (`MeshShaderTier=0`, `HighestShaderModel=0x62`, FL 12_2 no soportado incluso con Agility 1.618.3), así que `scripts/bench_reference.py` genera una referencia CPU determinista de la misma escena (misma matemática de shaders + reglas D3D de snap 1/256) y compara con el criterio de `compare.py`. El script usa WARP automáticamente si el host lo soporta.
- **Agility SDK:** con el runtime inbox de este Windows 10 la GPU expone SM 6.5 y `MeshEmu` v0.3.1 falla al crear su CS SM 6.6 (`E_INVALIDARG`). El harness opta a `D3D12\D3D12Core.dll` 1.618.3 (SM 6.7) tanto para `MeshEmu` como para `mesh-hybrid`; ambos proxies se ejecutan bajo el mismo runtime.
## Reproducción

Requisitos: VS/MSVC (C++20), CMake, Windows SDK con DXC, Python 3.10+, `refs/MeshEmu` clonado (ver README), Agility `D3D12Core.dll` 1.618.3 (caché de `scripts/build_and_warm.ps1` o `~/.nuget/packages/microsoft.direct3d.d3d12/1.618.3`).

```powershell
scripts/run_benchmark.ps1 -Frames 1000 -Repeats 5 -Warmup 200
```

El script compila/copia todo en `build/bench/` (nunca modifica `refs/`), genera `build/bench/results.json` + `build/bench/summary.txt` y logs en `build/bench/logs/`. Comprueba que la variante esperada aparece en logs y que el `pixel_hash` coincide antes de aceptar cada resultado.
## Interpretación y siguientes pasos

- **Corrección:** las 4 rutas son equivalentes píxel a píxel en este workload; no se observaron artefactos ni draws saltados (skipped=0, logs/failed/ vacío).
- **Coste GPU:** mesh-hybrid está ~6.7 a 8.0 µs/dispatch por encima de MeshEmu en este microbenchmark. Hipótesis a investigar: saneamiento NaN/Inf obligatorio por contrato en cada salida, y más re-bindings/restauración de estado/gestión de slots por dispatch en la ruta de emulación de mesh-hybrid.
- **Coste CPU:** ~27.7 µs/dispatch vs ~2.25 µs de MeshEmu. La grabación de captura (capture.jsonl con tracking de búferes/root args por dispatch) está habilitada por defecto en mesh-hybrid durante el benchmark; es la primera candidata a optimización (modo sin captura/telemetría en caliente, o muestreo/throttle) antes de medir en juegos reales.
- **FAST vs FALLBACK:** la ventaja teórica de tráfico compacto no domina aún en una escena pequeña de 81 grupos; conviene repetir el benchmark con escenas/cargas mayores (p.ej. D3D12MeshletRender con muchos objetos y/o ms_game con más grupos) y con frames completos (clear/present), además de medir ExecuteIndirect(DISPATCH_MESH) cuando se emule.
- **Caveats:** los números son microbenchmark de un iGPU con memoria compartida, no FPS de juego; no incluyen compilación de PSO ni warm-up de shaders (se mide el loop de dispatches ya convertido). No usar estos % como estimación directa de FPS en un juego.
