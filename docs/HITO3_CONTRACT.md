# Hito 3 — Contrato de integración DXIL ↔ Proxy (`mesh-hybrid`)

> Contrato congelado por el arquitecto antes de delegar. `dxil-translator` crea
> `src/dxil/dxil_converter.h` con EXACTAMENTE estas declaraciones/estructuras;
> `dx12-proxy` consume esa cabecera sin duplicar constantes ni offsets.

## 1. Artifact bundle (`cache/translated/`)

```
<cache_root>/v<convert_abi>/<layout_hash_hex16>/
    meta.bin              MetaFile (208 B, LE, packed)
    fast_cs.dxil          VariantMeta.fast.cs_size
    fast_vs.dxil          VariantMeta.fast.vs_size
    fallback_cs.dxil      VariantMeta.fallback.cs_size
    fallback_vs.dxil      VariantMeta.fallback.vs_size
    bundle.crc32          CRC-32 IEEE del bundle en hex (8 chars + '\n')
```

- `convert_abi = mh::registry::kConvertAbiCurrent` (10). Un cambio de ABI o de DXC invalida la caché.
- `layout_hash_hex16`: 16 dígitos hex minúscula, `%016llx`, sin prefijo.
- Escritura atómica: directorio temporal `<hash16>.tmp` + rename; si el bundle final
  ya existe con CRC válido, `ConvertMeshShader` lo carga (`from_cache=true`) y NO reconvierte.
- `bundle_crc32` = CRC-32 IEEE de la concatenación exacta:
  `meta.bin` (con `MetaFile.bundle_crc32 = 0`) + `fast_cs` + `fast_vs` +
  `fallback_cs` + `fallback_vs` (cada artefacto en ese orden; los ausentes se omiten).
  Se guarda también en `bundle.crc32` y se devuelve en `ConvertResult.artifact_crc32`.
- El CRC se valida al cargar (`LoadBundle`): magic/version/header_size/convert_abi/
  layout_hash/bundle_crc32 + CRC individual de cada artefacto + tamaños coincidentes.

### `MetaFile` (208 B, `#pragma pack(push,1)`)

| Offset | Tipo | Campo |
|---:|---|---|
| 0 | `uint32` | `magic = 0x544D484D` (`"MHMT"` LE) |
| 4 | `uint16` | `version = 1` |
| 6 | `uint16` | `header_size = 208` |
| 8 | `uint32` | `convert_abi` |
| 12 | `uint32` | `reserved0 = 0` |
| 16 | `uint64` | `layout_hash` |
| 24 | `uint64` | `mesh_group_id` |
| 32 | `uint64` | `dxil_ms_hash` |
| 40 | `uint64` | `dxil_ps_hash` |
| 48 | `uint64` | `dxil_as_hash` |
| 56 | `uint64` | `root_sig_hash` |
| 64 | `VariantMeta[64 B]` | `fast` |
| 128 | `VariantMeta[64 B]` | `fallback` |
| 192 | `uint32` | `bundle_crc32` |
| 196 | `uint32[3]` | `reserved = 0` |

### `VariantMeta` (64 B)

| Offset | Tipo | Campo |
|---:|---|---|
| 0 | `uint32` | `max_verts` (`out vertices[N]` del MS) |
| 4 | `uint32` | `max_prims` (`out indices[M]`, acotado al registro) |
| 8 | `uint32` | `vertex_bytes` (0 en FAST/index-only; stride empaquetado en FALLBACK) |
| 12 | `uint32` | `max_groups` (grupos scratch) |
| 16 | `uint32` | `idx_region` (offset de vértices en scratch, alineado 256) |
| 20 | `uint32` | `draw_args_offset = 256 MiB` (`kDrawArgsOffset`) |
| 24 | `uint32` | `trash_offset = 256 MiB + 256` (`kTrashOffset`) |
| 28 | `uint16` | `numthreads_x` |
| 30 | `uint16` | `numthreads_y` |
| 32 | `uint16` | `numthreads_z` |
| 34 | `uint16` | `index_size` (2 o 4; índice de malla siempre `R32_UINT`) |
| 36 | `uint32` | `flags` (bits abajo) |
| 40 | `uint32` | `cs_size` |
| 44 | `uint32` | `vs_size` |
| 48 | `uint32` | `cs_crc32` |
| 52 | `uint32` | `vs_crc32` |
| 56 | `uint32[2]` | `reserved = 0` |

Bits de `flags` (VariantMeta y ConvertResult): `0x1 AVAILABLE`, `0x2 INDEX_ONLY`
(FAST), `0x4 NAN_SANITIZED`, `0x8 NEEDS_LOWER16`, `0x10 AMPLIFICATION` (rechazo),
`0x20 REJECTED`.

Scratch común (idéntico a `refs/MeshEmu/converter/convert.py` y proxy):
`kScratchCap = 256 MiB`; `[0, idx_region)`: `uint3 indices[maxGroups][maxPrims]`
(12 B/prim, slots no usados = triángulo degenerado `(gv,gv,gv)`, `gv=G*maxVerts`);
`[idx_region, ...)`: vértices empaquetados solo en FALLBACK;
`[256 MiB, +20)`: args `DrawIndexed`; `[256 MiB+256, +1 MiB)`: trash.
`idx_bytes = max_prims*12`, `vtx_bytes = max_verts*vertex_bytes`,
`max_groups = 256 MiB // (idx_bytes + vtx_bytes)`,
`idx_region = (max_groups*idx_bytes + 255) & ~255` y bucle de ajuste igual que
MeshEmu (`while idx_region + max_groups*vtx_bytes > SCRATCH_CAP: --max_groups`).

## 2. Cabecera `src/dxil/dxil_converter.h` (namespace `mh::dxil`)

Debe incluir `<cstddef>`, `<cstdint>`, `<string>`, `<vector>` y `"mesh_registry.h"`.
Constantes:

```cpp
inline constexpr uint32_t kMetaMagic = 0x544D484Du;
inline constexpr uint16_t kMetaVersion = 1u;
inline constexpr uint32_t kMetaHeaderSize = 208u;
inline constexpr uint32_t kScratchCap = 256u << 20;
inline constexpr uint32_t kDrawArgsOffset = kScratchCap;
inline constexpr uint32_t kTrashOffset = kScratchCap + 256u;
inline constexpr uint32_t kVariantFlagAvailable   = 1u << 0;
inline constexpr uint32_t kVariantFlagIndexOnly   = 1u << 1;
inline constexpr uint32_t kVariantFlagNanSanitized= 1u << 2;
inline constexpr uint32_t kVariantFlagNeedsLower16= 1u << 3;
inline constexpr uint32_t kVariantFlagAmplification= 1u << 4;
inline constexpr uint32_t kVariantFlagRejected    = 1u << 5;
```

Structs `VariantMeta` y `MetaFile` exactamente como §1, con `static_assert` de
`sizeof` y `offsetof` (`fast==64`, `fallback==128`, `bundle_crc32==192`).

Funciones públicas:

```cpp
uint64_t Sha256Hash64(const void* data, size_t len) noexcept;
std::vector<uint8_t> LayoutCanonicalBytes(
    uint32_t convert_abi, uint64_t dxil_ms_hash, uint64_t dxil_ps_hash,
    uint64_t dxil_as_hash, uint64_t root_sig_hash, uint16_t numthreads_x,
    uint16_t numthreads_y, uint16_t numthreads_z, uint16_t shader_max_verts,
    uint16_t shader_max_prims, uint16_t output_topology, bool needs_lower16,
    uint16_t layout_version = 1u, uint32_t policy_override = 0xFFFFFFFFu);
uint64_t ComputeLayoutHash(
    uint32_t convert_abi, uint64_t dxil_ms_hash, uint64_t dxil_ps_hash,
    uint64_t dxil_as_hash, uint64_t root_sig_hash, uint16_t numthreads_x,
    uint16_t numthreads_y, uint16_t numthreads_z, uint16_t shader_max_verts,
    uint16_t shader_max_prims, uint16_t output_topology, bool needs_lower16);
uint32_t Crc32Ieee(const void* data, size_t len) noexcept;
```

`LayoutCanonicalBytes` = 60 B `<4sH I 4Q 6H H I` de `tools/registry_schema.py`:
`"MHLY"` LE (`kLayoutMagic`), `layout_version`, `convert_abi`,
4×`uint64` (ms, ps, as, root_sig), 6×`uint16` (ntx, nty, ntz, maxVerts,
maxPrims, output_topology), `uint16 0`, `uint32 policy`
(`policy_override != 0xFFFFFFFF ? policy_override : (needs_lower16 ? 1 : 0)`).
`ComputeLayoutHash` = `Sha256Hash64(canon)`.

```cpp
struct ConvertRequest {
    std::vector<uint8_t> ms_bytecode;
    std::vector<uint8_t> ps_bytecode;
    std::vector<uint8_t> as_bytecode;
    uint64_t layout_hash = 0;
    uint64_t mesh_group_id = 0;
    uint64_t dxil_ms_hash = 0;
    uint64_t dxil_ps_hash = 0;
    uint64_t root_sig_hash = 0;
    uint32_t shader_max_verts = 0;
    uint32_t shader_max_prims = 0;
    uint16_t index_size = 4;
    uint16_t uvi_size = 4;
    uint16_t output_topology = 3;
    bool needs_lower16 = true;
    bool allow_fast = true;
    bool force_fallback = false;
    uint32_t flags_hint = 0;
    std::wstring cache_root;
    std::wstring failed_dir;
    std::wstring log_dir;
};

struct ConvertResult {
    bool ok = false;
    bool from_cache = false;
    std::int32_t hresult = static_cast<std::int32_t>(0x80004005L);
    uint32_t flags = 0;
    std::string reason;
    uint32_t artifact_crc32 = 0;
    std::wstring bundle_dir;
    MetaFile meta{};
    std::vector<uint8_t> fast_cs;
    std::vector<uint8_t> fast_vs;
    std::vector<uint8_t> fallback_cs;
    std::vector<uint8_t> fallback_vs;
};

ConvertResult ConvertMeshShader(const ConvertRequest& req);
bool LoadBundle(const std::wstring& cache_root, uint64_t layout_hash,
                MetaFile& out_meta, std::vector<uint8_t>* out_fast_cs = nullptr,
                std::vector<uint8_t>* out_fast_vs = nullptr,
                std::vector<uint8_t>* out_fallback_cs = nullptr,
                std::vector<uint8_t>* out_fallback_vs = nullptr,
                std::string* err = nullptr);
std::wstring BundleDir(const std::wstring& cache_root, uint64_t layout_hash);
std::vector<uint8_t> Lower16Bytecode(const std::vector<uint8_t>& bytecode,
                                     std::int32_t* hr, std::string* err);
std::vector<uint8_t> NullVsBytecode();
uint32_t ConvertDumpDirectory(const std::wstring& log_dir,
                              const std::wstring& cache_root,
                              const std::wstring& registry_path,
                              uint32_t* out_failed = nullptr);
```

## 3. Reglas de conversión (`src/dxil/`)

1. DXC por COM (`dxcompiler.dll` + `dxil.dll`, `DxcCreateInstance`):
   `IDxcCompiler3::Disassemble`, `IDxcAssembler::AssembleToContainer`,
   `IDxcValidator::Validate(InPlaceEdit)`, `IDxcCompiler3::Compile` (HLSL VS).
   Portar la lógica de `refs/MeshEmu/converter/convert.py` (ABI v10) y
   `refs/MeshEmu/conv/src/dxc.rs` sin invocar procesos externos.
   El módulo debe funcionar con DXC cargado desde el directorio del módulo
   (`dxcompiler.dll`/`dxil.dll` junto a `d3d12.dll`) y con fallback a
   `LoadLibraryW("dxcompiler.dll")`.
2. `lower16`: reescritura `lower_native16` de `convert.py` aplicada al MS
   SIEMPRE (`needs_lower16` obligatorio en mesh shaders; el flag de shader 0x20
   se limpia; cualquier op 16-bit no soportada produce error con HRESULT).
   `Lower16Bytecode` expone la misma reescritura para shaders del juego.
   `lower16` NO convierte índices a 16 bits: los índices del CS son siempre
   `R32_UINT` (`rawBufferStore.i32`).
3. Saneamiento NaN/Inf OBLIGATORIO en ambas variantes:
   - Todo componente `f32` almacenado con `storeVertexOutput` (FALLBACK) o
     `storeOutput` (FAST VS) se sanea: si `(bitcast i32 v) & 0x7F800000 ==
     0x7F800000` (Inf/NaN), se sustituye por `0.0f`.
   - Para `SV_Position`: si cualquiera de sus 4 componentes no es finito, se
     fuerzan los 4 a `0.0f` (posición degenerada/recortada; no se rasteriza
     geometría corrupta).
   - Se marca `kVariantFlagNanSanitized` y se añade `MregFlags::NAN_SANITIZED`
     a los flags del resultado si algún shader fue saneado (siempre permitido).
   - No se sanea el PS del juego (solo shaders generados/M transformados).
4. FAST (`STATIC_FAST_PATH`):
   - Bloqueado si `vs_mode_blocker` de MeshEmu da motivo (numthreads != (N,1,1),
     per-primitive outputs, groupshared, barrier/wave/quad, UAV writes,
     payload, `storeVertexOutput` no indexado por thread id), o `allow_fast=false`,
     o `force_fallback=true`, o `as_bytecode` no vacío, o topology != 3.
   - Límites: `maxVerts = ms_state.maxVerts`; `maxPrims = ms_state.maxPrims`.
     Si `req.shader_max_verts != 0 && req.shader_max_verts != maxVerts` o
     `req.shader_max_prims != 0 && (req.shader_max_prims > maxPrims ||
     req.shader_max_prims == 0)` => FAST no disponible (se genera FALLBACK).
     Si `req.shader_max_prims != 0`, el bloque por grupo se acota a
     `min(maxPrims, req.shader_max_prims)` (relleno degenerado hasta ese límite
     y `DrawIndexed` del proxy usa ese `max_prims`). El MS debe emitir como
     máximo `maxPrims`; si `SetMeshOutputCounts` puede superar el límite
     acotado se descarta FAST.
   - CS: `convert_ms(index_only=true)` (sin stores de vértices, escribe solo
     índices + args de draw, relleno degenerado).
   - VS: `convert_ms_to_vs(ms_ll)` (el MS como VS, `SV_VertexID = G*maxVerts + t`,
     lee dims/offsets de root SRV `t1 space999` y root constants `b0 space999`).
   - Si la compilación/validación del VS FAST falla o `check_linkage` con el PS
     falla => FAST no disponible, se usa FALLBACK (no fatal).
   - `VariantMeta.fast`: `vertex_bytes=0`, `flags |= INDEX_ONLY|AVAILABLE`.
5. FALLBACK (`DYNAMIC_FALLBACK`):
   - `convert_ms(index_only=false)` + `gen_vs` (VS HLSL passthrough compilado
     con DXC `vs_6_6 -O3`), `check_linkage` con el PS obligatorio.
   - `VariantMeta.fallback`: `vertex_bytes = plan_layout()`, `flags |= AVAILABLE`.
   - Es la ruta segura obligatoria: si falla, `ConvertMeshShader` devuelve
     `ok=false` con el HRESULT real y escribe el JSON en `failed_dir`.
6. `as_bytecode` no vacío => `AMPLIFICATION`/`REJECTED`, `ok=false`,
   `hresult = E_INVALIDARG` (`0x80070057`), JSON en `failed_dir`.
7. Errores de DXC/validación: propagar el HRESULT de la operación
   (`IDxcOperationResult::GetStatus` / `DxcCreateInstance` / `Compile`). Si no
   hay HRESULT disponible usar `E_FAIL` (`0x80004005`).
8. JSON de fallo en `<failed_dir>/<mesh_group_id|unknown>_<ms_hash16>.json`
   (ms_hash16 = 16 hex de `dxil_ms_hash` o del SHA-256 del bytecode si es 0;
   si no hay hash usar `0`×16). Campos: `hresult` (string `0x%08x`), `hr`
   (alias), `reason`, `source` (`"dxil_converter"`), `layout_hash`,
   `root_sig_hash`, `flags`, `mesh_group_id`, `ms_hash`, `ps_hash`, `as_hash`.
   Blobs DXIL (`*.ms.dxil`, `*.ps.dxil`, `*.as.dxil`) solo si
   `MESH_HYBRID_DUMP=1`.
9. `ConvertDumpDirectory`: escanea `<log_dir>/capture.jsonl` (eventos `pso`),
   agrupa por `ms_hash`/`ps_hash`/`as_hash` y lee `<log_dir>/shaders/<sha>.<stage>.dxil`;
   si hay registro válido en `registry_path` rellena `mesh_group_id` y límites,
   si no usa layout_hash del registro/0 y `MS` limits. No convierte dos veces el
   mismo `layout_hash` (si `LoadBundle` tiene éxito, cuenta como ok).

## 4. Integración del proxy (`src/proxy/`)

1. **CheckFeatureSupport**: hook en `ID3D12Device` slot 13. Tras llamar al real:
   - `D3D12_FEATURE_MESH_SHADER_TIER`: forzar `D3D12_MESH_SHADER_TIER_1`.
   - `D3D12_FEATURE_D3D12_OPTIONS7`: forzar `MeshShaderTier = D3D12_MESH_SHADER_TIER_1`
     (conservar el resto de campos del real; si el real falla, devolver el búfer
     zero-inicializado con `MeshShaderTier=1` y `S_OK`).
   - `D3D12_FEATURE_SHADER_MODEL`: si el real devuelve < `D3D_SHADER_MODEL_6_5`
     fijar `HighestShaderModel = D3D_SHADER_MODEL_6_5` (el sample lo exige).
   - `D3D12_FEATURE_D3D12_OPTIONS4`: leer `Native16BitShaderOpsSupported` real
     y guardarlo por dispositivo (decide `Lower16Bytecode` para el PS).
   - `D3D12_FEATURE_FEATURE_LEVELS`: si se pide 12_2 y el real no lo admite,
     responder `S_OK` con `MaxSupportedFeatureLevel = D3D_FEATURE_LEVEL_12_2`
     (patrón MeshEmu).
   - `D3D12CreateDevice`: si falla con `D3D_FEATURE_LEVEL_12_2`, reintentar con
     `12_1` (y marcar `g_spoof122`); el proxy no debe romper si el juego pide 12_2.
2. **CreatePipelineState** (stream con subobjeto MS):
   - Calcular `dxil_ms_hash/dxil_ps_hash/dxil_as_hash` = SHA-256[:8] LE del
     bytecode tal cual (mismo criterio que `track.cpp`/`analyze_meshes.py` capturan).
   - `root_sig_hash` = SHA-256[:8] LE del blob serializado de la root signature
     (usa los hashes de `session.track`/`stream`; si es desconocido => layout_hash
     no fiable => FALLBACK total).
   - Extraer `numthreads`, `shader_max_verts`, `shader_max_prims`,
     `output_topology` del MS (consultar `analyze_meshes.py` para replicar
     exactamente el parseo de `capture.jsonl` → `mesh_report`; si el MS no se
     puede parsear => FALLBACK).
   - `layout_hash = mh::dxil::ComputeLayoutHash(convert_abi, ...)`.
   - `res = GlobalRegistry()->Resolve(layout_hash)`. Si `res.found && res.useFastPath
     && res.entry->geometry.shader_max_verts == meta verts && ...` (ver §4.4)
     => pedir FAST; en cualquier otro caso `force_fallback=true`.
   - Llamar a `mh::dxil::ConvertMeshShader` (sincrónico, con caché
     `cache/translated`; nunca lanzar excepciones a través del hook).
   - Crear el PSO emulado (CS + graphics) con el VS/PS traducidos, root
     signatures variantes remapeadas (patrón MeshEmu §1.3 de ARCHITECTURE_MAP:
     MESH→VERTEX, AMPLIFICATION→HULL, DENY_VERTEX/HULL limpio; 4 root params
     extra en space 999: UAV `u0`, SRV `t0`, SRV `t1`, root constants `b0`
     `{ox,oy,oz}` si caben en 64 DWORDs; guarda también la variante compute).
   - Devolver al juego un PSO stand-in (VS nulo `NullVsBytecode()`, sin PS)
     conservando root signature/formatos del stream original (patrón MeshEmu).
   - Mapear PSO original/stand-in → `EmuPso { cs fast/fallback, gfx fast/fallback,
     meta, entry decision, mesh_group_id, layout_hash, root_sig }` en O(1).
   - Si cualquier paso falla: `logs/failed/<mgid|unknown>_<ms_hash16>.json` con
     HRESULT + hashes + layout_hash + flags + MeshGroupID; estado marcado
     `PSO_CREATE_FAILED`/rechazado; nunca crashear.
3. **DispatchMesh**:
   - Estado por command list ya existe en `track.cpp` (`ClState`: PSO, gfx/cmp
     root sig, root args, IB/VB). Extender lo necesario para emulación (scratch
     state, PSO emulado activo, root sig activa).
   - Lookup `MeshGroupID` O(1) SIN leer datos crudos de GPU: clave de dispatch =
     `mix64(root_sig_hash ^ pso_ms_hash ^ hash64(patrón de VAs/tamaños de los
     root args SRV/CBV + IB/VB enlazados))` en una tabla hash O(1) del proxy
     (o índice secundario en `registry_loader`); en miss se resuelve desde la
     entrada del PSO (ya resuelta por `layout_hash` en CreatePipelineState) y se
     inserta. Si la clave no corresponde a ninguna entrada válida => fallback.
   - Si `useFastPath` validado (§4.4) => variante FAST; en cualquier otro caso
     => FALLBACK. Validación FAST: `entry.classify.classification ==
     STATIC_FAST_PATH`, `res.useFastPath`, sin AS, `artifact_crc32 != 0` e igual
     a `meta.bundle_crc32`, `meta.fast.flags & AVAILABLE` y `INDEX_ONLY`,
     `meta.fast.max_verts == entry.geometry.shader_max_verts`,
     `meta.fast.max_prims == entry.geometry.shader_max_prims`,
     `meta.fast.vertex_bytes == entry.geometry.vertex_stride` (0),
     `entry.geometry.output_topology == 3`, `convert_abi == kConvertAbiCurrent`.
     Cualquier discrepancia => FALLBACK.
   - Chunking como MeshEmu v10: si `x*y*z > max_groups`, partir en slices Z,
     luego filas Y, luego runs X; por chunk subir `{nx,ny,nz}` al upload ring y
     pasar offset `{ox,oy,oz}` a `b0 space999`.
   - Secuencia por chunk (barriers obligatorios):
     1. `ResourceBarrier(Transition scratch -> UAV)` (si no estaba ya UAV) + UAV barrier
        si la transición vino de lectura.
     2. `SetPipelineState(emu.cs)`; `SetComputeRootSignature(computeRs)`;
        reproducir root args gráficos por índice (`BindAsCompute`); enlazar
        root UAV `u0`=scratch VA, root SRV `t1`=upload args, `b0`=offset;
        `Dispatch(nx,ny,nz)`.
     3. **`ResourceBarrier(UAV)` sobre scratch** (sincronización UAV→lectura).
     4. `ResourceBarrier(Transition scratch -> D3D12_RESOURCE_STATE_INDEX_BUFFER |
        NON_PIXEL_SHADER_RESOURCE | INDIRECT_ARGUMENT | COPY_SOURCE)`.
     5. `SetPipelineState(emu.gfx)`; `SetGraphicsRootSignature(gfxRs)`;
        restaurar root args del juego (más `t0`/`t1`/`b0` emu); topología
        `TRIANGLELIST`; `IASetIndexBuffer(scratchVA + ib_offset(del chunk),
        D3D12_INDEX_BUFFER_VIEW, R32_UINT)` — recordar que el `ib_offset` es el
        byte offset del bloque de índices del chunk en scratch
        (`idx_bytes` por grupo); `DrawIndexedInstanced(chunkGroups * max_prims * 3,
        1, 0, 0, 0)`.
     6. Restaurar PSO/root signature/IB/topología del juego y estado rastreado
        del scratch (transición de vuelta segura en el siguiente uso).
   - Si la emulación no está lista o falla: **saltar el draw** y registrar log
     (nunca emitir el DispatchMesh real con MS, que fallaría en GPU sin MS).
   - `ExecuteIndirect` con firma `DISPATCH_MESH`: mantener comportamiento
     seguro/log; no ejecutar el mesh real.
   - Flags/estado de fallo del driver al crear CS/VS/PSO: `logs/failed/` con
     HRESULT, hash, layout_hash, flags, MeshGroupID (rellenar los campos que en
     Hito 2 quedaban `null`).
4. **Caché**: `cache_root` se resuelve como:
   `MESH_HYBRID_CACHE_DIR` (si está definido) → `<proxyDir>\cache\translated` →
   `<exeDir>\cache\translated` → `cache\translated` relativo al CWD. Crear
   directorios si faltan. `failed_dir` = `<mh::LogDir()>\failed`; `log_dir` =
   `mh::LogDir()`. Todo dentro de `try/catch` en hooks (nunca excepciones a
   través de COM).

## 5. CMake

- `dx12-proxy` actualiza `CMakeLists.txt`: si `third_party/dxc` no tiene
  `dxcapi.h`/`dxcompiler.lib`, buscar en Windows SDK
  (`$ENV{WindowsSdkDir}`, `C:/Program Files (x86)/Windows Kits/10/Include/*/um`,
  `.../Lib/*/um/x64`, y bin `.../bin/*/x64`) para `DXC_INCLUDE_DIR`,
  `DXC_LIBRARY` y `DXC_BIN_DIR` (copiar `dxcompiler.dll` y `dxil.dll` junto a
  `d3d12.dll`). No modificar `refs/`.
- `mesh_dxil` debe compilar con `MESH_HYBRID_WITH_DXC=1` y enlazar `dxc_sdk`
  (o cargar por COM; si se enlaza `dxcompiler.lib` sólo se usan
  `DxcCreateInstance`/interfaces, nunca `d3d12.lib` en el proxy).
