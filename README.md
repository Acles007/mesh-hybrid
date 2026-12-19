# mesh-hybrid


Proxy híbrido de DirectX 12 para ejecutar contenido con **Mesh Shaders** (`DispatchMesh`) en GPUs sin soporte hardware de DirectX 12 Ultimate (AMD Vega/GCN, Polaris, RDNA 1, NVIDIA Pascal/GTX 10, etc.).

`mesh-hybrid` unifica en un único `d3d12.dll` tres capas:

1. **Emulación DXIL (base MeshEmu):** intercepta `CheckFeatureSupport` y `CreatePipelineState`/`DispatchMesh`, traduce DXIL a Compute + Vertex Shader con DXC, sanea `NaN`/Inf, aplica `lower16` y emula el draw con barreras UAV correctas.
2. **Precalentamiento offline (base SCSKiller):** `mesh_warmer.exe` precompila en paralelo los PSOs ya traducidos en la caché del driver antes de lanzar el juego.
3. **Análisis geométrico offline y despacho por `MeshGroupID`:** `tools/analyze_meshes.py` genera `mesh_registry.bin` (formato binario versionado y con CRC) con presupuestos exactos (`max_vertices`, `max_primitives`), *layout hash*, *root signature hash* y clasificación `STATIC_FAST_PATH` / `DYNAMIC_FALLBACK`. En runtime el proxy resuelve el grupo en O(1) por *layout hash* + patrón de búferes/root signature; la variante FAST escribe índices compactos en vez de vértices completos y cualquier duda (grupo desconocido, deformación, layout no coincidente, CRC inválido) cae al fallback completo.

## Estructura del repositorio

| Ruta | Contenido |
| :--- | :--- |
| `src/proxy/` | Proxy `d3d12.dll`: exports/thunks MASM, hooks COM de D3D12, emulación `DispatchMesh`, registro O(1), logging/crash handler. |
| `src/dxil/` | Conversor DXIL→CS/VS (DXC por COM, normalización LLVM IR, FAST index-only + FALLBACK, escritura atómica de bundles). |
| `src/warmer/` | Precompilador offline `mesh_warmer.exe` y lógica de planificación/reporte. |
| `shared/mesh_registry.h` | Contrato binario C++ de `mesh_registry.bin` (packed, LE, `static_assert` de tamaños/offsets). |
| `tools/registry_schema.py` | Contrato binario Python sincronizado byte a byte con el header. |
| `tools/analyze_meshes.py` | Analizador offline de assets MSHL v0, capturas y bundles de shaders. |
| `tools/dxil/` | Herramientas de autotest/auditoría del conversor DXIL. |
| `scripts/build_and_warm.ps1` | Flujo completo: build Release, compilación del sample `D3D12MeshletRender`, análisis offline, warm y ejecución con proxy. |
| `tests/` | Pruebas C++ (`ctest`) y Python (`unittest`). |
| `docs/` | Mapa de arquitectura y contratos de los hitos 3/4. |
| `refs/` | **No versionado** (solo lectura). Repos de referencia necesarios para el build/validación. |
## Requisitos

- Windows x64, Visual Studio / MSVC con C++20 y MASM (`ml64`).
- CMake ≥ 3.24.
- Windows SDK con DXC (`dxcapi.h`, `dxcompiler.lib`, `dxcompiler.dll`, `dxil.dll`) o `third_party/dxc`.
- Python 3.10+ (solo stdlib; `pytest` opcional).
- Para el sample de validación: los repos de referencia en `refs/`:

```powershell
git clone --filter=blob:none https://github.com/microsoft/DirectX-Graphics-Samples.git refs/D3D12MeshShaders
git clone https://github.com/JimmyMcThiccus/FF7-Rebirth-Mesh-Shaderless-patch.git refs/MeshEmu
git clone https://github.com/BlueHeisenberg/SCSKiller.git refs/SCSKiller
```

`scripts/build_and_warm.ps1` copia/compila el sample fuera de `refs/` (nunca lo modifica).

## Compilación

```powershell
cmake -B build -A x64
cmake --build build --config Release
```

Salidas en `build/bin/Release/`: `d3d12.dll` (proxy), `mesh_warmer.exe` y `mesh_registry_tests.exe`.

## Pruebas

```powershell
ctest --test-dir build -C Release --output-on-failure
python -m unittest discover -s tests/python -v
```
## Flujo offline + runtime

```powershell
# Pipeline completo: compila el proxy, el sample real D3D12MeshletRender,
# traduce shaders, analiza mallas, genera bundles/registro, ejecuta mesh_warmer
# con el nombre del proceso del juego y lanza el sample con el proxy.
scripts/build_and_warm.ps1 -Config Release

# Herramientas por separado
python tools/analyze_meshes.py --out-dir <dir> --assets-root <dir> --logs <capture.jsonl> --cache-root cache/translated
build/bin/Release/mesh_warmer.exe --help
```

El proxy se coloca junto al ejecutable del juego (no es necesario renombrar el `d3d12.dll` real de Windows: el proxy carga `System32\d3d12.dll` dinámicamente). Variables de entorno principales:

- `MESH_HYBRID_LOG_DIR`: directorio de `capture.jsonl`, `failed/` y `shaders/`.
- `MESH_HYBRID_REGISTRY`: ruta explícita de `mesh_registry.bin`.
- `MESH_HYBRID_CACHE_DIR`: raíz de bundles `v<abi>/<layout_hash>/`.
- `MESH_HYBRID_CAPTURE=1`: activa la captura NDJSON completa (`dispatch_mesh`, `pso`, `buffer_write`, etc.). Por defecto está **OFF** para minimizar el coste CPU en runtime (sí se emiten `proxy_attach`/`session_start`, diagnósticos y fallos en `logs/failed/`); `scripts/build_and_warm.ps1` lo activa para el flujo offline.
- `MESH_HYBRID_DUMP=1`: vuelca blobs DXIL/root signatures para diagnóstico.
- `MESH_HYBRID_STRICT_NAN=1`: fuerza siempre el saneamiento NaN/Inf por vértice, desactivando la variante FAST `NAN_FREE_FAST`.
- `MESH_HYBRID_NO_CRASH_HANDLER=1`: desactiva el crash handler/minidump.
- `MESH_HYBRID_PSO_CACHE`: ruta explícita de `pso_cache.bin` (por defecto `<cache_root>/pso_cache.bin`).
- `MESH_HYBRID_NO_PSO_CACHE=1`: desactiva la carga/consumo de `CachedPSO` en el proxy.
## Seguridad y telemetría

- Cualquier `MeshGroupID` desconocido, discrepancia de layout/hash/CRC, topología no triangular, malla deformable (skinning/morph) o ausencia de artefacto cae al fallback completo de Compute+Vertex.
- Los rechazos y fallos de PSO se escriben en `logs/failed/<mesh_group_id|unknown>_<ms_hash16>.json` con `hresult`, hashes y motivo; los crashes generan JSON + minidump en la misma carpeta.
## Estado y limitaciones conocidas

Los hitos 0-5B están implementados y verificados contra el sample `D3D12MeshletRender` (ver `PROGRESS.md` y `docs/HITO5B_CONTRACT.md`):

- **Hito 5B (ABI 11, `cache/translated/v11/`):** índices FAST `R16_UINT` compactos (`INDEX_R16` + `COMPACTED`, `fast_flags=0x1c3`), primitivas vivas con argumentos `DRAW_INDEXED` por grupo (`ExecuteIndirect(DRAW_INDEXED)`), y `ExecuteIndirect(DISPATCH_MESH)` fail-safe (firma simple stride 12, `countBuffer == nullptr`, `MaxCommandCount <= 64`, nunca ejecuta el `DISPATCH_MESH` real).
- **`cache/pso_cache.bin`:** el warmer persiste blobs compute (`GetCachedBlob()`) con identidad `adapter_luid + driver_version`; el proxy los consume vía `CachedPSO` solo si `layout_hash`, `bundle_crc32`, `stage` e identidad coinciden, con reintento sin blob si el driver lo rechaza.
- **Captura opt-in / NanFree:** `MESH_HYBRID_CAPTURE=1` activa la captura completa; la variante FAST `NAN_FREE_FAST` omite el saneamiento por vértice solo para entradas `STATIC_FAST_PATH|ASSET_VERIFIED` válidas; FALLBACK siempre sanea.

Limitaciones abiertas documentadas:

- Samples `MeshletCull`, `DynamicLOD` y `MeshletInstancing` aún no están cubiertos por la validación automática (el primero usa Amplification Shader y se rechaza por contrato).
- Sin hooks de `ID3D12PipelineLibrary`/subobjects; multi-cola en modo fail-safe (solo degrada si otra cola ejecuta realmente command lists emuladas).
- `CachedPSO` solo persiste blobs compute; los PSO gfx se calientan en el warmer pero no se persisten.
- `ExecuteIndirect(DISPATCH_MESH)` no tiene benchmark de rendimiento indirecto y descarta de forma fail-safe los grupos por encima de `max_groups` en la ruta compactada.

## Benchmarks

Resultados reales frente a `MeshEmu` original (misma GPU, mismo harness y shaders): ver [`docs/BENCHMARK.md`](docs/BENCHMARK.md) y [`docs/benchmark_results.json`](docs/benchmark_results.json). Incluye tres modos reproducibles:

```powershell
# Escena clásica 9x9 (81 grupos)
scripts/run_benchmark.ps1 -Mode Standard -Frames 1000 -Repeats 5 -Warmup 200
# Escena grande 27x30 (810 grupos, ~10x)
scripts/run_benchmark.ps1 -Mode Large -Frames 1000 -Repeats 5 -Warmup 200
# Creación de PSO + primer frame en procesos frescos (CachedPSO/pso_cache.bin)
scripts/run_benchmark.ps1 -Mode ColdStart -Repeats 5
```

## Derechos de terceros

`refs/` no forma parte de este repositorio; cada proyecto de referencia conserva su propia licencia (ver sus respectivos `LICENSE`).
