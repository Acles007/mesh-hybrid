# Hotfix `v0.10.8` — Port 1:1 de Rust `v0.10.10` a `v0.10.16` (paridad ABI 11, `v11_cg14`)

- **Rama:** `port/v0.10.16-rust-parity` (base `ab75d3e`, C++ `v0.10.7` = Rust `v0.10.9`); cambios publicados en `master` como `v0.10.8` (Release 16, 28/12/2026; tag `v0.10.8`, rama `port/v0.10.16-rust-parity` fusionada fast-forward) tras auditoría final `verifier`.
- **Paridad de referencia:** `mesh-hybrid-rs` `v0.10.16` (`016c662`), contratos `HOTFIX_V01010_CONTRACT.md` … `HOTFIX_V01016_CONTRACT.md` portados 1:1 (solo lectura, `refs/` y checkout Rust intactos).
- **Compatibilidad binaria:** intacta (`ABI 11`, `MHMI v1`, `MHPL v1`, `pso_cache.bin` `MHPC v2`, `meta.bin` 208 B). **Único cambio de formato:** sube la revisión de codegen DXIL a `v11_cg14` (`<cacheRoot>/v11_cg14/<layout16>[_np]/`), compartida por proxy, conversor, warmer y `tools/analyze_meshes.py`.
- **Contrato exports/imports:** `d3d12.dll` **70 exports exactos** (69 nombres + `@99 [NONAME]`) y **0 imports prohibidos** (solo `KERNEL32.dll`); `mesh_warmer.exe` exports `D3D12SDKVersion`/`D3D12SDKPath` y solo importa `KERNEL32.dll` (CRT estática `/MT` global y carga dinámica de `dxgi.dll`).
- **Versión C++:** `CMakeLists.txt` y `pyproject.toml` en `0.10.8` (paridad documental con Rust `v0.10.16`).
- **Auditoría final `verifier`:** **APTO CON OBSERVACIONES** (0 bloqueantes, 0 altos, 2 medios y 4 bajos; los medios se resolvieron/documentaron en esta revisión). Evidencia en `build/verify_v01016_cpp/`. Auditoría final de cierre: **APTO** (0 bloqueantes/altos; residuales documentales corregidos; `build/bench_v0108/audit_report.md`).

## Binarios finales Release x64 (`build/bin/Release/`)

| Fichero | Tamaño (B) | SHA-256 | Exports / imports |
| --- | ---: | --- | --- |
| `d3d12.dll` | 2 092 544 | `214A59097EA9B8B2F48C75140BDF23E392BB06CEDC9CB06A39636442BDDA6B5E` | **70 exactos** (69 nombres + `@99 [NONAME]`); solo `KERNEL32.dll` |
| `mesh_warmer.exe` | 1 519 104 | `AB8A9A7B01CAACA3A586D095FF0D3DF57BDA84179E7871EEAE2CAD78E4632050` | `D3D12SDKVersion`, `D3D12SDKPath`; solo `KERNEL32.dll` |
| `mesh_registry_tests.exe` | 3 599 360 | (ver auditoría) | exports Agility |
| `bench_harness.exe` | 224 256 | (herramienta interna) | — |

> **Nota sobre SHA-256 y build limpio:** los SHA-256 de la tabla corresponden al binario canónico con el que se generó toda la evidencia (samples, forense, interop y benchmark, preservado en `build/verify_v01016_cpp/forensic/harness_bin/d3d12.dll`). Un `--clean-first` posterior produce los mismos tamaños con `TimeDateStamp` PE distinto (solo 4 bytes en 2 rangos); el rebuild de auditoría dio `d3d12.dll` `217B30869DE3E07CEC97F8166A44F8A3D1E33CD51D1D216DF14408CD3D33C160` y `mesh_warmer.exe` `3484C83CC8A610306055CB247CBA51DB1AE63F8D9977FA2A6978E37805BAA913` (no hay `/Brepro` en CMake, comportamiento heredado).

## Bloque 1 — Rust `v0.10.10` (regresión visual, `ExecuteIndirect` sin hueco, `DEVICE_HUNG`)

- **Caches de binding / CBV shrink (`src/proxy/track.*`, `emu.cpp`, `proxy.cpp`):** `ClState::emuInvalidateAllBindings()` invalida todos los caches de binding en las 4 rutas de restore/prepare y resets; `emuBoundGfxArgs`/`emuBoundCmpArgs` almacenan `BoundRootArg { arg, va }` y reemiten si cambia el `RootArg` o el VA efectivo del shrink; caché por CL de payloads CBV shrink zero-padded (`ShrinkCbCacheEntry`) con reutilización de slots de upload reservados y espera acotada al fence del slot en vuelo más antiguo.
- **`ExecuteBundle`/`BeginRenderPass`/submisión:** `Hk_ClExecuteBundle`/`ShouldForwardExecuteBundle` y `Hk_ClBeginRenderPass` restauran el estado host antes de reenviar y nunca reenvían bundles con PSO emulado/stand-in; `ExecuteIndirect` con firma mesh nunca cae al driver nativo ni tras panic; `failTopoSubmissionLocked` sella usos/readback contra `UINT64_MAX` en vez de destruir recursos potencialmente referenciados; `submitMu` en `EmuDevice` serializa asignación de fences/owners → `ExecuteCommandLists` original → `Signal` de fences de upload/topo → sellado, sin retener `inner` durante `orig/Signal` (evita `DEVICE_HUNG` con 25+ sumisiones).
- **`ExecuteIndirect` sin hueco:** ítems FAST grandes o sin slot FAST libre usan partición fallback index-only no solapada (`alloc_fallback_base(..., index_only=true)`) con rangos reales en `scratch_owners`; `make_scratch_alloc` valida `K_SCRATCH_CAP` relativo a la base; `ensure_cl_as_owner` espera de forma acotada si los bloqueadores están en vuelo.
- **DXIL (`src/dxil/ps_sanitize.cpp`):** al eliminar `SV_Barycentrics` no usado se reindexan todos los `id` de la firma de entrada y se reescriben los `inputSigId` literales de `loadInput`/`evalCentroid`/`evalSampleIndex`/`evalSnapped`, copiando metadata compartida; referencias no literales/desconocidas o `attributeAtVertex` devuelven `Used`; se mantiene el limpiado del flag `0x0040_0000`.

## Bloque 2 — DXIL (`src/dxil/`, Rust `v0.10.10`→`v0.10.16`)

- **`v0.10.11` (`llvm_ir.*`, `dxil_converter.*`):** `PACKED_ATTR`/`indirect` con enrutado correcto de atributos empaquetados y argumentos `ExecuteIndirect`; sin corrupción de vértices/rayos a NDC.
- **`v0.10.12` (`dxil_converter.*`, `llvm_ir.*`):** layout compacto de scratch de **48 MiB** (`kScratchCap=48 MiB`, `kMaxFastGroups=3264`, `kEmuVsParamsOffset=0x0300FF00`, `kIndirectCountOffset=0x0300FFF0`, `kTrashOffset=0x03010000`, `kAsHeaderOffset=0x03110000`, `kAsWorklistOffset=0x03110100`, `kAsPayloadPoolOffset=0x03510100`, `kScratchTotal=0x04510100`) y revisión de caché por codegen (`DXIL_CODEGEN_REV`, hoy `v11_cg14`).
- **`v0.10.13`–`v0.10.14` (`ps_sanitize.cpp`, `llvm_ir.*`):** saneado `SV_Barycentrics` y casos NanFree/sanitizado sin cambios de ABI; endurecimiento de `emitIndices`/per-primitive.
- **`v0.10.15` (`llvm_ir.*`, `dxil_converter.*`):** `VsModeBlocker` y `counts_can_exceed_prims` restaurados como gate fail-closed de `FAST` (una MS con `waveReadLaneFirst`/`waveActive*`/`quadReadLaneAt`/`barrier` dependiente de `tid` o con conteos que pueden exceder primitivas va a `FALLBACK`); coincidencia case-insensitive de system inputs; firmas de salida alineadas al PS; bundles `_np` (NanFree/sanitizado) y paridad de validación con Rust.
- **`v0.10.16` (`llvm_ir.*`, `dxil_converter.*`):** `AlignVsOutputSignature` (recoloca outputs del VS FALLBACK a los registros de entrada reales del PS, con recolocación de `SV_ClipDistance` extra, caso-insensible y fail-closed si no enlaza) y `DXIL_CODEGEN_REV="v11_cg14"`; `test_v01016_dxil` con DXC real OK y `mesh_dxil` con 0 warnings.

## Bloque 3 — Proxy, runtime y warmer (`src/proxy/`, `src/warmer/`, `scripts/`)

- **Scratch/allocator compacto (`v0.10.12`–`v0.10.14`):** pool 96/128/72 MiB (`MESH_HYBRID_SCRATCH_MB`), `SCRATCH_FAST_SLOT_STRIDE=65 792 B`, bitmap de slots con runs contiguos y reutilización cross-CL de runs FALLBACK de distinta longitud; eliminación de `scratch sin hueco`/`scratch_alloc_failed` y fail-fast sin `sleep`/`yield` en owners no enviados; `MAX_TOPO_BATCH_CHUNKS`/fail-safe.
- **Pacing de sumisiones (`v0.10.11`, `v0.10.12`):** `MESH_HYBRID_MAX_INFLIGHT` (pacing de submissions en vuelo) y `EMU_SCRATCH_READ` con `PIXEL_SHADER_RESOURCE` (`INDEX_BUFFER | PIXEL_SHADER_RESOURCE | NON_PIXEL_SHADER_RESOURCE | INDIRECT_ARGUMENT | COPY_SOURCE`); transiciones explícitas `READ ↔ UNORDERED_ACCESS/COPY_DEST` antes de CS y transición `PS/VS → CS` con `PIXEL_SHADER_RESOURCE`.
- **TopologyCache (`v0.10.11`, `v0.10.13`, `v0.10.14`):** `TOPO_CACHE=auto` con firma de dispatch `(deps_hash, x, y, z, cx, cy, cz)`, detector acotado de mallas dinámicas (`TOPO_DYNAMIC_MISS_THRESHOLD=4`, `TOPO_DYNAMIC_SKIP_COOLDOWN=64`, `TOPO_DYNAMIC_MAX_PSOS=4096`), fast-path `all_stable_hits` sin construir presupuesto/touched, cota `MAX_TOPO_BATCH_CHUNKS=4096`, `EmuPso` sin revalidar `ms_dxbc_for_topo` por frame y mutaciones `has_table_dep` sin encolar rangos por mutación.
- **`v0.10.13`–`v0.10.16` runtime:** `capture_dispatch_mesh_reason`/`skip_reason` en `capture.jsonl` (campo `"none"` si `emulated=true`), hooks `DispatchMesh`/`ExecuteIndirect` con motivo y fail-safe ante excepción, `zeroBlob` 512 B, reutilización de owners FALLBACK (`slot_len==0 && kind==Fallback`) ignorada por los helpers FAST, `touch_scratch_owner` reemplaza rangos sin acumular historial, y `alloc_fallback_base` sólo con obstáculos `existing` + owns `As` ajenos.
- **Conversor/integración (`src/proxy/emu.cpp`, `emu_logic.*`, `track.*`, `topo_cache.*`, `src/warmer/*`):** gate `vs_mode_blocker` + `counts_can_exceed_prims` + `CheckLinkage` en FAST (con cadena de reintentos CS R16 direct/compact/R32), `AlignVsOutputSignature` tras `fallback_vs`, bundles `v11_cg14`/`_np`, escritura atómica y reporte warmer; `scripts/bench_make_registry.py` y `scripts/run_benchmark.ps1` alineados con `v11_cg14`.
- **Imports estrictos:** `CreateDXGIFactory1/2` por carga dinámica (`pso_cache_identity.h`), `/MT` global en `CMakeLists.txt`, sin enlace a `dxgi.lib`/`d3d12.lib`/`dxcompiler.lib` en proxy y warmer.

## Bloque 4 — Python/tools y tests

- `tools/analyze_meshes.py` y `tests/python/*` portados a `v11_cg14`, layout compacto 48 MiB, bundles `_np` y `DXIL_CODEGEN_REV` (incluye `test_v01016_cache_parity.py` y paridad de contrato en `test_contract_parity.py`); `tools/registry_schema.py --selftest` OK; **103/103 tests Python OK**.
- Tests C++ nuevos/actualizados: `tests/cpp/test_v01016_dxil.cpp`, `tests/cpp/test_v01016_runtime.cpp`, `tests/cpp/test_v0101x_gpu_common.h` y 6 tests GPU Debug Layer: `gpu_v01014_topo_auto_jason_parity_debug_layer`, `gpu_v01015_wave_blocker_fallback_debug_layer`, `gpu_v01015_zprepass_attr_parity_debug_layer`, `gpu_v01015_indirect_fusion_recycle_debug_layer`, `gpu_v01016_fallback_pso_linkage_debug_layer`, `gpu_v01016_fallback_mass_draws_multi_cl_debug_layer`; **ctest 21/21 PASS**, todos los GPU con Debug Layer `0/0`.
- Build `Release` x64 `/W4 --clean-first`: **0 errores, 0 warnings**.

## Verificación de cierre (`build/verify_v01016_cpp/`)

- **Build/CTest/Python:** Release x64 `/W4 --clean-first` 0/0; `ctest` **21/21 PASS**; Python **103/103 OK**; `registry_schema.py --selftest` OK.
- **Samples oficiales (`scripts/validate_samples.ps1 -Config Release`):** **4/4 OK**, `exit=0`, `skipped=0`, `failed_files=0`, `convert_fail=0`: `MeshletRender` FAST=1359, `MeshletInstancing` FAST=448, `MeshletCull` FALLBACK=9, `DynamicLOD` FALLBACK=8; `warn_or_error_logs=8` baseline en `MeshletCull`/`DynamicLOD` (mensaje informativo de ausencia de evidencia `index_size`/UVI por-draw, heredado de Rust, `status=OK`). Evidencia ejecutada con el binario canónico `214A5909…` (el rebuild limpio difiere solo en `TimeDateStamp`).
- **Validación forense C++ (`build/verify_v01016_cpp/forensic/`):** 131/131 bundles `v11_cg14` validados (`CheckLinkage` 131/131 vacío frente al PS real); proxy + Debug Layer + PS sintético con ISG1 equivalente crea `gfx_fallback` **131/131 con 0 errores/0 warnings de InfoQueue/PSO y 0 `ID 660`** (`SUMMARY total=131 link_ok=131 pso_ok=131 fail=0 skip=0 warnings_total=0`; log proxy `fallback=1` ×131 y 0 `driver_pso_failure`). Nota: `capture.jsonl` contiene 1 `warn` de setup (`D3D12CreateDevice(12_2)` `0x887a0004`, reintento `12_1` OK), ajeno a PSO/InfoQueue.
- **Interop Rust `v0.10.16` (`016c662`) ↔ C++ `v0.10.8` (`build/verify_v01016_cpp/interop/`):**
  - Conversor C++ `v11_cg14`: layout `983fa4a8d7cae8a3`, `pixel_hash=0xc8ac65937b9d7649`.
  - Warmers C++/Rust `v0.10.16` (Agility SDK 1.618.3): **5/5 PSOs, 0 fallos**; `meta_index.bin` (17 764 B) y `pso_cache.bin` (5 104 B) **byte a byte idénticos**; `pipeline_lib.bin` (1 820 B) `MHPL v1` válido en ambos (blob driver no determinista).
  - `cpp_to_rs`/`rs_to_cpp` (30 frames + 20 warmup, `HARNESS_MS_GAME=1`): `meta_hits=1/1`, `pipeline_lib_hits=2`, `dxil_parses=0`, `ConvertMeshShader=0`, `rejected=0`, `ignored=0`, `failed_files=0`, `FAST=50/FALLBACK=0`, `pixel_hash=0xc8ac65937b9d7649`, cobertura 51 044/65 536; `out.rgba` SHA-256 `B3496243F669A837BABC9CA0FDDBE1064E98BEF9DD7F1743478B38F521D9DAAA` idéntico en `gen`, `cpp_to_rs` y `rs_to_cpp`; CPU compare `pass=true`, `big_pixels_gt2=0`, `max_channel_delta=1`.
- **Higiene:** `git status -s refs/` vacío; `git diff --check` exit 0; sin rutas locales de usuario en archivos versionados; rama `port/v0.10.16-rust-parity` fusionada fast-forward en `master`, tag anotado `v0.10.8` y GitHub Release 16 con `d3d12.dll` y `mesh_warmer.exe` adjuntos.

## Benchmark comparativo C++ `v0.10.8` vs Rust `v0.10.16`

- **Ejecución:** `2026-12-28T17:51:03Z` (`build/verify_v01016_cpp/bench_compare/`), script adaptado de `run_hito3_benchmark.ps1` (Rust `v0.10.16`) sobre la misma caché/registro `v11_cg14`, repositorios Rust/C++ en solo lectura; `MESH_HYBRID_CAPTURE=0` en repeticiones medidas; 3 repeticiones, `N=1000`/warmup 200 (Standard 9×9 y Large 27×30), `N=32`/warmup 32 (MultiDispatch) y 3 procesos frescos (ColdStart, `PsoCount=1`). Host: AMD Radeon (TM) Graphics, `MeshShaderTier=0`, SM `0x67`, Agility SDK `1.618.3.0.20251110.1`.
- **Artefactos saneados:** `docs/benchmark_v0108_comparison.json` (`sanitized=true`, 0 rutas locales/hostname) y resumen en `docs/BENCHMARK.md` (sección `v0.10.8`).
- **Medianas GPU/CPU (µs) y paridad de píxeles:** todas las configuraciones con hash correcto (`Standard`/`MultiDispatch` `0xc8ac65937b9d7649`, `Large` `0x46d12c32f7bd7fad`).

| Suite | `cpp_fast` (v0.10.8) | `rs_dynamic` (v0.10.16) | `rs_tier0_indexed` | `cpp_fallback` | `rs_fallback` | `meshemu_vs` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Standard 9×9 GPU | **15.84** (14.83–17.62) | 15.42 | 14.05 | 20.18 | 23.25 | 23.75 |
| Standard CPU | **0.36** | 0.52 | 0.44 | 1.28 | 0.73 | 1.53 |
| Large 27×30 GPU | **101.35** (95.24–102.10) | 106.84 | 89.90 | 158.65 | 157.02 | 115.25 |
| Large CPU | **0.42** | 0.55 | 0.50 | 1.68 | 0.89 | 1.82 |
| MultiDispatch (N=32) GPU | **52.26** (52.12–104.07) | 58.59 (32.55–409.28) | 104.16 | — | — | 29.68 |
| MultiDispatch CPU | 0.44 | 0.35 | 0.51 | — | — | 1.81 |

- **Lectura:** `cpp_fast` frente a `rs_dynamic` (misma estrategia dinámica): Standard +2.7 % GPU / −31.0 % CPU, Large −5.1 % GPU / −24.3 % CPU, MultiDispatch −10.8 % GPU / +23.9 % CPU; frente a `rs_tier0_indexed` (estrategia distinta): +12.7 % en Standard y Large, −49.8 % en MultiDispatch. `cpp_fallback` mejora a `rs_fallback` en Standard (−13.2 %) y queda plano en Large (+1.0 %).
- **ColdStart (`PsoCount=1`, 3 procesos frescos, ms):** `cpp_prewarmed` mediana **0.741** / rep1 0.900 vs `rs_prewarmed` **0.730** / 0.799 (+1.5 % mediana) y `meshemu_cold` 0.938; `cpp_cold` 1.922 / 4.967 vs `rs_cold` 1.464 / 4.593 y `meshemu_cold` rep1 4.123.
- **Warmers:** Rust y C++ `v0.10.16` compilan **80/80 PSOs** (16 bundles × 5 stages) con `pso_cache=80 704 B` y `pipeline_lib=15 020 B`; `pso_cache.bin` (SHA-256 `70A47518039A6D46248D6933649E599C0A64E9896ACB204F100009E41D9DC72D`) y `meta_index.bin` resultaron **byte a byte idénticos** entre ambos runtimes.

## Observaciones no bloqueantes

1. `MeshletCull` y `DynamicLOD` mantienen `warn_or_error_logs=8` de línea base (`Diag("warn", "emu: sin evidencia de index_size/UVI por-draw...")`), paridad 1:1 con Rust `v0.10.16`; ningún test depende del nivel.
2. `pipeline_lib.bin` no es determinista (blob del driver); `MHPL v1` válido en ambos runtimes.
3. El harness forense usa un PS sintético con ISG1 equivalente y Agility SDK 1.618.3 porque el runtime inbox no soporta `SHADER_VISIBILITY_MESH=7`; artefactos temporales sólo en `build/verify_v01016_cpp/` (gitignored).

## Pendiente tras la sesión

- Publicado como `v0.10.8` (Release 16) el 28/12/2026; pendiente validación física en GTX 1060 e in-game del Issue #1 y backlog Hito 10.

## Benchmark de cierre `v0.10.8` (8 modos vs `MeshEmu`, `MESH_HYBRID_CAPTURE=0`)

- **Ejecución:** `2026-12-28T18:12:21Z`–`18:16:22Z` (9 ejecuciones en secuencia con `scripts/run_benchmark.ps1 -SkipBuild`), Debug Layer `18:19:44Z`–`18:20:09Z` (`-D3D12Debug`, `PsoCount=1` y `16`), rechecks aislados `18:18:02Z`–`18:21:13Z`; crudos en `build/bench_v0108/`.
- **Entorno/binarios:** Windows 10 IoT Enterprise LTSC `10.0.19044`, AMD Radeon (TM) Graphics (`MeshShaderTier=0`, `HighestShaderModel=0x67`), Agility SDK `1.618.3.0.20251110.1`; `d3d12.dll` SHA-256 `214A5909…2BDDA6B5E`, `mesh_warmer.exe` `AB8A9A7B…E4632050` (canónicos de evidencia).
- **Artefactos saneados:** `docs/benchmark_results.json` (`schema=mesh-hybrid-benchmark-v0108-v1`, `sanitized=true`, **0 rutas locales/hostname**) y `docs/BENCHMARK.md` (sección de cierre `v0.10.8` + comparativa Rust `v0.10.16`).

| Modo / suite | Resultado `v0.10.8` (mediana) | Referencia / delta |
| --- | --- | --- |
| `Standard` 9×9 (`mh_fast`) | **10.533 µs** GPU / **0.356 µs** CPU | −24.74 % vs `MeshEmu` VS 13.995; −3.55 % vs `v0.10.7` 10.921; `Dynamic` 13.054; `mh_fallback` 17.262 |
| `Large` 27×30 (`mh_fast`) | **50.237 µs** GPU / **0.351 µs** CPU | −31.71 % vs `MeshEmu` VS 73.568; +1.38 % vs `v0.10.7` 49.555; `Dynamic` 61.887; `mh_fallback` 125.863 |
| `MultiDispatch` (`mh_fast`) | principal 104.090 µs (inestable/bimodal) | rechecks **16.929** y **15.276 µs** (min 10.41); `Dynamic` 12.065; patrón bimodal ya observado en `v0.10.7` |
| `Indirect` / `IndirectLarge` (`mh_fast`) | **20.730** / **67.214 µs** | `IndirectLarge` −50.58 % vs `mh_fallback` 136.005; `direct_reference_match=true` |
| `AsMs` (`mh_fallback`, AS+MS) | recheck estable **13.069 µs** (min 12.832 / max 14.947), CPU 3.764 µs | −24.68 % vs `v0.10.7` 17.351; cull 49.11 %; pasada principal anómala 105.748 µs (ruido host) |
| `ColdStart` 1/4/16 PSOs (`mh_prewarmed`) | **0.698 / 1.198 / 3.369 ms** | −27.43 / −56.70 / −64.74 % vs `meshemu_cold` 0.962 / 2.767 / 9.553; rep1 fría 0.810 / 1.379 / 3.522 ms |
| Debug Layer (`-D3D12Debug`) | `ColdStart` 1 PSO 1.760/5.370 ms; `ColdStartHeavy` 16 PSOs 7.505/70.774 ms (`mh_prewarmed`/`mh_cold`) | `d3d12_debug_layer=true`, `infoqueue_errors=0`, `warnings=0` (`harness_*.json`) |

- **Paridad de píxeles:** `Standard`, `Large`, `Indirect`, `IndirectLarge` y `MultiDispatch` **PASS** contra la referencia CPU determinista (`big_pixels_gt2=0`, `max_channel_delta=1/255`); `AsMs` valida contra `deterministic_self+cull_check` (cull 49.11 %, `emulated=1`, `skipped=0`, `failed=0`, sin `cpu_reference`); hashes `Standard` `0x878a633aa52341e1`, `Large` `0x294ff2e9ccc564e7`, `AsMs` `0x02441de45ad058c5` (49.11 % cull), `Indirect`/`IndirectLarge` `direct_reference_match=true`.
- **Observaciones honestas:** `MultiDispatch` y la pasada principal de `AsMs` sufren ruido/bimodalidad del host (mismo patrón visto en `v0.10.7`); `Large` (+1.38 %) e `IndirectLarge` (+4.29 %) quedan planos frente a `v0.10.7`; `ColdStart` 1 PSO empeora +31.7 % frente a `v0.10.7` (0.530→0.698 ms) aunque mejora −27.43 % frente a `meshemu_cold`; `record_ms` ~41–44 ms sigue por encima de ~22–23 ms de `meshemu_cold`.
- **Higiene:** `MESH_HYBRID_CAPTURE=0` en repeticiones medidas de los 8 modos; `git status -s refs/` vacío; `git diff --check` OK; auditoría final de cierre `verifier`: **APTO** (`build/bench_v0108/audit_report.md`).
