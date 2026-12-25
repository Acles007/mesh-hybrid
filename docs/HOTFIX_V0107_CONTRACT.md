# Hotfix `v0.10.7` — Port 1:1 de Rust `v0.10.8` + `v0.10.9` (paridad ABI 11)

- **Rama:** `fix/v0.10.7-v0108-v0109-parity` → `master` (base `ee06a9c`, C++ `v0.10.6` = Rust `v0.10.7`); **publicado `v0.10.7` (Release 15, 25/12/2026)**.
- **Paridad de referencia:** `refs/mesh-hybrid-rs` `v0.10.8` (`131259b`) + `v0.10.9` (`52e6e77`), contratos `HOTFIX_V0108_CONTRACT.md` y `HOTFIX_V0109_CONTRACT.md` portados 1:1.
- **Compatibilidad binaria:** intacta (`ABI 11`, `MHMI v1`, `MHPL v1`, `pso_cache.bin` `MHPC v2`). `shared/`, `src/warmer/`, `tools/` y `tests/python/` sin cambios (el benchmark de cierre posterior actualizó `docs/BENCHMARK.md` y `docs/benchmark_results.json`; ver Bloque 5). `refs/` intacto (`git status -s refs/` vacío, Rust HEAD `52e6e77`; sin `cargo` ni escrituras).
- **Auditoría final `verifier`:** **APTO** (0 bloqueantes/altos/medios; evidencia en `build/verify_v0107/audit_report.md`, logs e `interop/`). Primer dictamen APTO CON OBSERVACIONES (1 medio + 4 bajos), todos corregidos y re-certificados.

## Binarios finales Release x64 (`build/bin/Release/`)

| Fichero | Tamaño (B) | SHA-256 | Exports / imports |
| --- | ---: | --- | --- |
| `d3d12.dll` | 1 739 264 | `62AD21788D1D7107AB0B6A73F89D28647CA36C35EDF43A79A48BE55797BDBBD3` | **70 exactos** (69 con nombre + `@99 [NONAME]`); 0 imports de `d3d12.dll`/`dxcompiler.dll` |
| `mesh_warmer.exe` | 1 230 336 | `778073FADE0400637E75F750B02CB7DA295E9CFB2E4B4EBE8650A2E4F5C3ACC8` | `D3D12SDKVersion`, `D3D12SDKPath`; 0 imports prohibidos |
| `mesh_registry_tests.exe` | 2 813 440 | `31325037B0A5325ABA9B335AEF95D2B8ACDCFC4FFCDACA20707CD6749DAA3533` | exports Agility |
| `bench_harness.exe` | 61 440 | `3600083A541C602BB8530005F83243399C134DFD75272B57125E8B05D99083C2` | — |

## Bloque 1 — HOTFIX_V0108: estabilidad in-game, VRAM y caché negativa PSO

- **TopologyCache (`src/proxy/topo_cache.{h,cpp}`, `track.{h,cpp}`, `emu.cpp`):**
  - `TopoCacheStore<V>` con `entry_id` monótono por instancia, `last_used_fence`/`pending_uses`; `PendingRelease {id, value, last_used_fence, fence, pending_uses, byte_size}` (sin key); presupuesto activo+pendiente; operaciones `MarkUsed(id)`, `SealSubmission([(id,count)], fence)`, `CancelPendingUse`, `ForceRetireId`, `HoldRetired`, `DrainReleased(completedFence)` (solo con `pending_uses==0 && fence<=completed`), `InsertChecked`/`InsertOrDefer`, `ClearPendingRelease`.
  - Puerta estricta `CanAdmitBatch(touchedKeys, newBytes)` (`ContainsActive`/`ActiveIsTableIndependent`): `active + pending + new <= max_bytes`; 64 MiB por defecto (`MESH_HYBRID_TOPO_CACHE_MB=1..2048`); pendientes no reclamables; si no cabe, fallback a `FAST` dinámico sin crear recursos GPU (log `TopologyCache sin presupuesto VRAM`).
  - `ClState` registra usos/creaciones `(key, entry_id)` y counts por id; `HandleExecuteCommandLists` señaliza **siempre** `topoFence` si hay usos, sella `last_used_fence`/`pending_uses` y drena con `GetCompletedValue()`; fail-safe ante fallo de `Signal`/multi-cola. `CleanupEmuClUnsubmitted` retira creados y cancela usados no enviados; `OnDeviceDestroyed`/hook `Release` limpia pendientes; ruta TopologyCache bloqueada si falta `topoFence` (fallback FAST dinámico).
- **Upload ring acotado:** bloques de 4096 slots × 256 B (1 MiB) creados bajo demanda hasta 32 bloques = 32 MiB / 131 072 slots, reciclados por fence (`slotPending`/`slotReservaId` globales, `reservaId` monótono, helper de VA/puntero); reserva compartida DispatchMesh/Tier-0/ExecuteIndirect; nunca se omiten draws por anillo lleno (crece/recicla). `s->emuDevice` se fija antes de cualquier reserva (incluida Tier-0 directo) para liberar slots en Reset/Close/Destroy.
- **Fallback de chunks sin duplicados:** índice lineal `chunkIdx` + `ChunkCoordsAt`, reanudación desde el chunk no emitido en la ruta inmediata; sin reinicios a 0 ni dobles draws.
- **Writer persistente `capture.jsonl` (`log.{h,cpp}`):** `FILE*` por `logDir` bajo `CaptureFileMutex` (`WriteCaptureLine`/`WriteAllToFile`), flush por línea, sin `CreateFileW/close/mkdir` por evento; `capture=0`/traces off sin formato en hot path.
- **Caché negativa de fallos PSO:** por dispositivo `(layout_hash, stage, aux_hash)`, solo `E_INVALIDARG (0x80070057)`; no cachea `DEVICE_REMOVED`/`HUNG`/`E_OUTOFMEMORY`/transitorios; evita reintentos al driver y re-emisión de `driver_pso_failure`/`detail` (`ShouldLogPsoFailureDetail` deduplica).
- **Tests:** `test_hito9_topo_cache` ampliado (retiro diferido, `pending_uses`, presupuesto con pendientes, `vram_budget_admission_gate_is_strict`, aislamiento por `entry_id` con misma key, contabilidad `ClState`) y `test_v0108_hotfix.cpp` (upload ring/bloques/reciclado, `PlanUploadGrowth`, reanudación de chunks, helpers cache negativa, writer persistente).

## Bloque 2 — HOTFIX_V0109 Bloque 1: PSOs `E_INVALIDARG` (`SV_Barycentrics` + `gfx_cbv_shrink`)

- **DXIL (`src/dxil/ps_sanitize.{h,cpp}`, `llvm_ir.cpp`):** `DxbcRequiresBarycentrics` (SFI0 bit `0x0002_0000`), `SanitizePsBarycentricsLl`/`SanitizePsBarycentrics` (DXC COM disassemble→sanitize→assemble+validate): si el PS declara `SV_Barycentrics` y no lo usa (sin `loadInput` de su id ni `attributeAtVertex`), elimina referencias de input signature y limpia el bit `0x0040_0000` de metadata; `Used`/`NotBarycentric` no alteran bytes.
- **Integración proxy (`emu.cpp`):** `CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3=21, 20 B, offset 16)` por device con cache; si `BarycentricsSupported=false` y PS requiere barycentrics, sanitiza y cachea globalmente por `fast_hash64(ps original)` (`Used`/fallos no se cachean; warn-once). Aplicado a `gfx_fast`, `gfx_fallback`, `gfx_tier0`, `deferred_fallback` y rutas full/zero-parse; `meta_index` sigue usando hash de PS original; `MixGfxAuxHash` XOR `0x9E3779B97F4A7C15` (`SANITIZED_PS_AUX_MIX`) solo si sanitizada, en todos los puntos que calculan/validan `gfx_aux_hash`.
- **`gfx_cbv_shrink` (`RootSigRewrite`/`RsEmuInfo`/`EmuPso`/`PendingDispatch`):** si el intento GFX con MESH no cabe, convierte `32BIT_CONSTANTS` de >2 DW a root CBV (mismo reg/space, visibilidad remapeada, flags NONE), ordenado por ahorro descendente/índice; solo si aún no cabe se mantiene intento sin MESH. Caso real 63 DW: `orig_flags=0xd1e`, `gfx_flags=0xc01`, `compute_flags=0xc00`, 17 params, `gfx_cbv_shrink=[(0,20)]`, coste gfx 45+12=57 ≤ 64, `compute.bin` invariante.
- **Binding:** `BindRootArgsImpl`/`UploadShrinkCbPlan` usan `SetGraphicsRootConstantBufferView` para params convertidos: `Consts` se suben con cero-padding a slot dedicado 256B-aligned del upload ring (inmutable hasta fence); `Cbv(va)` directo. Restore host/compute/sin shrink nunca convierten. En TopologyCache HIT sin slot de upload no se omite el draw: fallback a ruta dinámica.
- **Tests:** `test_v0109_block1.cpp` (RS 63 DW real/sintético, compacto, orden/empate, fallback sin MESH, binding map/upload, aux mix, cache negativa, sanitizado PS/overrides) y GPU `test_v0109_gpu_barycentrics_root_sig.cpp` (`mesh_v0109_barycentrics_root_sig`, PS `ps_6_6` usado/no usado + RS bindless 63 DW, render pixel válido, InfoQueue `0/0`, sin `driver_pso_failure`).

## Bloque 3 — HOTFIX_V0109 Bloque 2: flicker multi-CL

- **DXIL (`src/dxil/llvm_ir.cpp`):** `convert_ms` no compactado inicializa todos los primitivos a degenerado (`degenerate_fill` + `dx.op.barrier 80,3`) antes del cuerpo con guarda `%emu.ok`/`%emu.primbound`; `setMeshOutputCounts` acota relleno `[p,max)`; `emitIndices` con `prim >= actual_prims` se ignora/redirige a TRASH (también compacted, sin incrementar atómicos); `SV_CullPrimitive` (`storePrimitiveOutput.i32` id 172) se baja a `@emu.cullflags` + epílogo `emu.cf_epi` con `barrier(80,11)`; rechazos deterministas para otros per-primitive outputs/no-cull/compacted+cull; `pull_vs` rechaza `storePrimitiveOutput`.
- **Scratch por CL (`track.{h,cpp}`, `emu.{h,cpp}`, `emu_logic.{h,cpp}`):** `ClState::emuScratchState` (inicio/fin `K_SCRATCH_READ = INDEX_BUFFER|NON_PIXEL_SHADER_RESOURCE|INDIRECT_ARGUMENT|COPY_SOURCE`) en todas las secuencias emuladas (fusión, inmediata, AS+MS, ExecuteIndirect, TopologyCache miss+compactor; Tier-0/HIT no lo tocan); recurso creado directamente en `K_SCRATCH_READ`; eliminados estados globales de dispositivo.
- **Owners y reciclado:** `ScratchOwner {ownerCl, gen, kind, base, fence, ranges}`; 32 slots FAST de 2 MiB en `[0,64 MiB)`; FALLBACK 256-aligned en zona superior con chequeo real de rangos (idx + idx_region/vtx/draw-args/trash); AS exclusivo en base 0; `ClState::emuScratchGen` (init 1; incrementa en Reset/`emuUploadReset`, no en ClearState/Close); `ScratchOwnerActive/ShouldSeal/ShouldDrain/ShouldReleaseUnsubmitted`; sellado por fence en `ExecuteCommandLists`; solape intra-CL ordenado permitido, cross-CL denegado, AS serializado entre CLs distintos; `ScratchBatchFull` tope 32 y `FindFreeScratchBase` por intervalos O(M log M) (alineación 256). Buffer fijo actual `kScratchTotal (0x11510100 = 277.06 MiB) + 31×2 MiB = 355 533 056 B (339.06 MiB)` (el texto del contrato Rust cita 339 804 416 B / 324.06 MiB; paridad binaria real intacta).
- **Trazas/observabilidad:** `MESH_HYBRID_TRACE_SLOTS=1` (opt-in, coste cero off) y helpers de test `DebugScratchRanges`/`DebugUploadSlots`.
- **Tests:** `test_v0109_block2.cpp` (generación Reset/re-record, seal/drain/release, no solapamiento, batch cap, `find_free_scratch_base` 300/150 allocs, estado READ) y GPU Debug Layer `0/0`: `mesh_v0109_scratch_reuse` (44 DispatchMesh, conteos variables incl. cull, Topo HIT solo graphics), `mesh_v0109_parallel_cl_scratch` (2 CLs en 2 hilos, orden normal/inverso, 0 solapes), `mesh_v0109_as_and_non_as_same_cl` (40 draws AS+non-AS, `skipped=0`).

## Bloque 4 — HOTFIX_V0109 Bloque 3: `prep_ms` / contención CPU

- **Diferimiento por etapa (`proxy.cpp`, `track.{h,cpp}`):** `ClStageEmuFlags`/`ClEmuGraphicsActive`/`ClEmuComputeActive` (una búsqueda TLS sin locks globales). Los 12 `Set*Root*` consultan flags una vez y solo difieren el setter de su etapa emulada activa (tracking-only en `ClState`, sin flush/restore/forward); si no, restore de su etapa + tracking + forward. `Set{Graphics,Compute}RootSignature` preparan solo su etapa; `SetPipelineState` emulado no restaura; Draw*/Dispatch/ExecuteIndirect no-mesh/Close/SetDescriptorHeaps/Barrier/IA/topología restauran/replayan root args desde `ClState`. Eliminado el ping-pong `RestoreHostGraphicsState` entre DispatchMesh/SetGraphicsRoot/SetPipelineState emulado.
- **Dirty flags reales:** `SetEmuActive` solo gestiona contador; TopologyCache HIT (`Tier-0 Indexed`) y Tier-0 directo marcan solo graphics (`compute_state_dirty=false`, Tier-0 sin tocar compute RS/bindings); rutas dinámicas/fusión/AS/compactor/ExecuteIndirect marcan compute+graphics.
- **Hot path:** cache `EmuClOps` TLS `(cl, vtbl, epoch)` + `unordered_map` bajo `shared_mutex` con `CL_OPS_EPOCH` atómico invalidado en Reset/Close/Release/ClearState; `ClState` TLS con generación (limpieza en cambio/miss/destroy); `EmuPso` cache por CL con generación global; `EvaluateVariantSelection` sin `DispatchArgPattern`/`MakeDispatchKey` ni allocs; delta-binding por `RootArg` (solo reenvía cambios, full rebind al cambiar RS; caches limpiadas en restore/RS/limpieza); uploads CBV dedicados solo con `gfx_cbv_shrink` no vacío.
- **Micro-benchmark CPU (`--cpu-microbench`, ctest `mesh_v0109_cpu_prep_microbench`):** 20 000 draws intercalados en 4 hilos/4 CLs: **0.11 µs/draw**, `driver_calls=0`, `tls_hits=19996`, `tls_misses=4`; delta-binding 20 032 vs 180 000 llamadas driver (**−88.9 %**), 0.039 vs 0.159 µs/draw.
- **Tests:** `test_v0109_block3.cpp` (matriz de diferimiento de 12 setters, RS/PSO, restore, PrepareNew, ops TLS/epoch, ClState/EmuPso cache, variante, delta-binding, microbench), `gpu_v0109_tier0_upload_reset_debug_layer` (`MESH_HYBRID_TIER0=force`, `off_is_cbv=1`, liberación de 3 slots en Reset/Close/Destroy, `0/0`).

## Verificación final (`build/verify_v0107/`)

- **Build:** `cmake --build build --config Release --clean-first` → **0 errores, 0 warnings** (`/W4`).
- **CTest:** **15/15 PASS (100 %)** (7.08 s); `MESH_HYBRID_TIER0=force` → **15/15 PASS**; GPU Debug Layer nuevos y existentes con `infoqueue_errors=0 warnings=0` (`mesh_v0109_barycentrics_root_sig`, `mesh_v0109_scratch_reuse`, `mesh_v0109_parallel_cl_scratch`, `mesh_v0109_as_and_non_as_same_cl`, `mesh_v0109_tier0_upload_reset`); `mesh_v0109_cpu_prep_microbench` OK; `mesh_coldstart_debug_layer` hash `0xc8ac65937b9d7649`.
- **Python:** `python -m unittest discover -s tests/python` → **92/92 OK**; `python tools/registry_schema.py --selftest` → **OK**.
- **`dumpbin`:** `d3d12.dll` **70 exports exactos**, 0 imports de `d3d12.dll`/`dxcompiler.dll`; `mesh_warmer.exe` exports `D3D12SDKVersion`/`D3D12SDKPath`, 0 imports prohibidos.
- **Samples (`scripts/validate_samples.ps1 -Config Release`):** **4/4 OK**, `skipped=0`, `failed_files=0`, `logs/failed/` vacío: `MeshletRender` FAST=1386, `MeshletInstancing` FAST=462, `MeshletCull` FALLBACK=9, `DynamicLOD` FALLBACK=8.
- **Interop Rust `v0.10.9` (`52e6e77`) ↔ C++ `v0.10.7` (`build/verify_v0107/interop/`):**
  - Rust (solo lectura): `d3d12.dll` 1 444 864 B SHA `BCD4E242…3DC4D`; `mesh_warmer.exe` 1 440 256 B SHA `57E94DBF…7D2` (coinciden con contrato Rust).
  - Warmers C++/Rust: **5/5 PSOs, 0 fallos**, `commit=ok`, `meta_index` entries=1/blobs=3, `pso_cache` 5, `pipeline_lib` 5.
  - `meta_index.bin` 16 736 B SHA `B1BA3A6F…15F44` y `pso_cache.bin` 5 104 B SHA `803E9389…DFD7EE` **byte a byte idénticos**; `pipeline_lib.bin` 1 820 B `MHPL v1` válido en ambos (blob driver no determinista: C++ `2A342B8D…39D27`, Rust `1970B81F…72AC`).
  - `cpp_to_rs`/`rs_to_cpp` (30 frames + 20 warmup, `HARNESS_MS_GAME=1`): `meta_hits=1/1`, `pipeline_lib_hits=2`, `dxil_parses=0`, `rejected=0`, `ignored=0`, `failed_files=0`, `FAST=50/FALLBACK=0`, `pixel_hash=0xc8ac65937b9d7649`, cobertura 51 044/65 536; `out.rgba` SHA `B3496243F669A837BABC9CA0FDDBE1064E98BEF9DD7F1743478B38F521D9DAAA` idéntico entre ambos y con `gen.rgba`; CPU compare `pass=true`, `big_pixels_gt2=0`, cobertura 51 044/51 044.
- **Higiene:** `git status -s refs/` vacío; `git diff --check` exit 0; 0 rutas locales en los archivos escaneados; `shared/`, `tools/`, `tests/python/` y `src/warmer/` sin diff; el benchmark de cierre posterior actualizó `docs/BENCHMARK.md` y `docs/benchmark_results.json` (ver Bloque 5); en la verificación previa no había commit/push (HEAD `ee06a9c`).

## Observaciones no bloqueantes (aceptadas por `verifier`)

1. `ScratchInfoQueueGuard`: filtro transitorio device-scoped solo de `D3D12_MESSAGE_ID_CREATERESOURCE_STATE_IGNORED` (1328) durante la creación del scratch en `K_SCRATCH_READ`; Agility 1.618.3 ignora `InitialState` en buffers y emite ese aviso (Rust de referencia usó Agility 1.620.2). No oculta ningún otro error/aviso.
2. `OnDeviceDestroyed` no es alcanzable en un device real mientras `EmuDevice` retiene `AddRef` + mapa process-lifetime (leak conservador documentado, paridad Rust); además limpia la caché de barycentrics (endurecimiento respecto a Rust, que no la limpia).
3. `SV_Barycentrics` realmente usado por un PS no es sanitizable: en hardware sin soporte `CreatePixelShader` falla (warn-once, no se cachea como fallo permanente; paridad Rust).
4. `ExecuteIndirect` con prefijos internos que apunten a params convertidos a root CBV puede fallar la firma interna (limitación documentada Rust).
5. `pipeline_lib.bin` no determinista (blob del driver; `MHPL v1` válido en ambos).
6. Discrepancia documental en el texto del contrato Rust `v0.10.8` sobre `K_SCRATCH_TOTAL`: el valor real en Rust/C++ es `0x11510100` (277.06 MiB) y el máximo con 32 slots `355 533 056 B` (339.06 MiB), no `339 804 416 B` (324.06 MiB); paridad binaria intacta.
7. `MeshletCull`/`DynamicLOD` mantienen `warn_or_error_logs=8` de línea base (`status=OK`, `failed_files=0`).
8. Flush intermedio de chunks cubierto por unitarios (mapeo/reanudación), no por test GPU dedicado.
9. En la verificación previa no se ejecutó benchmark; el benchmark de cierre de 8 modos se añadió después en el Bloque 5 (`docs/BENCHMARK.md`, `docs/benchmark_results.json`).

## Pendiente tras la sesión

- Commit de la rama `fix/v0.10.7-v0108-v0109-parity`, merge fast-forward a `master`, tag anotado `v0.10.7` y GitHub Release 15 con `d3d12.dll` y `mesh_warmer.exe`; verificar assets con `gh release view v0.10.7 --json assets`.
- Validación física en GTX 1060 (Pascal, `BarycentricsSupported=false`) de los PSOs reales del dump `v0.10.8`/`v0.10.9` y de los runs in-game del Issue #1.
- Perfilar la regresión observada en el benchmark `v0.10.7` (`MultiDispatch` 3.3× y `AsMs` +35.6 %, confirmada por rechecks aislados; ver Bloque 5).
- Backlog Hito 10 sin cambios (multi-cola real, `gfx_state.bin` en `build_and_warm.ps1`, `FAST/R16` sobre `AS+MS`, validación en juego real).

## Bloque 5 — Benchmark de cierre, regresiones observadas y publicación (25/12/2026)
- **Benchmark 8 modos / 9 ejecuciones** (`MESH_HYBRID_CAPTURE=0` en reps medidas, `2026-12-25T00:47:46Z`–`00:51:11Z`, `build/bench_v0107/`):
  - `Standard` (9×9): `mh_fast` **10.921 µs** / CPU 0.560 (MeshEmu VS 14.249; −23.36 % GPU, −19.54 % vs `v0.10.6` 13.573), `Dynamic` 12.405; `mh_fallback` 18.485.
  - `Large` (27×30): `mh_fast` **49.555 µs** / CPU 0.577 (MeshEmu VS 73.263; −32.36 % GPU, +5.06 % vs `v0.10.6` 47.170), `Dynamic` 62.016; `mh_fallback` **124.478 µs** (−9.54 % vs `meshemu_fallback` 137.598; vuelve a rango normal).
  - `MultiDispatch` (N=32): `mh_fast` **34.850 µs** (+234.86 % vs `v0.10.6` 10.408; recheck aislado **47.327 µs**), `Dynamic` 24.581, `mh_fast_nofusion` 41.280 → **regresión reproducible que debe perfilarse en Hito 10** (posible interacción del nuevo upload ring/scratch owner/prep_ms con N=32 en una CL).
  - `Indirect` 9×9: `mh_fast` 15.624 µs (−4.98 % vs `mh_fallback` 16.443; `direct_reference_match=true`); `IndirectLarge` 27×30: 64.451 µs (−51.16 % vs `mh_fallback` 131.965; +15.19 % vs `v0.10.6` 55.952); CPU ~2.78 µs.
  - `AsMs` (9×9, 49.11 % cull): **17.351 µs** (+35.59 % vs `v0.10.6` 12.797; recheck aislado 14.663 µs, parcialmente confirmado), CPU 3.780 µs.
  - `ColdStart` 1/4/16 PSOs: `mh_prewarmed` **0.530 / 1.213 / 3.654 ms** (−50.83 % / −58.52 % / −60.00 % vs `meshemu_cold` 1.078 / 2.925 / 9.136; `rep1` fría 0.637 / 1.492 / 3.828 ms); `record_ms` ~59–62 ms vs ~21–24 ms.
  - Todas las configs **PASS** con hashes exactos (`max_channel_delta=1/255`, `big>2=0`), `capture=off` en reps medidas (`dispatch_events=0`).
- **Debug Layer (`-D3D12Debug`)** (`2026-12-25T00:51:37Z`–00:52:05Z): `ColdStart` 1 PSO `mh_prewarmed` 1.650 ms / `mh_cold` 4.940 ms (`hits=2`); `ColdStartHeavy` 16 PSOs `mh_prewarmed` 7.478 ms / `mh_cold` 71.096 ms (`hits=32`); `d3d12_debug_layer=true`, `infoqueue_errors=0`, `warnings=0`.
- **Artefactos:** `docs/BENCHMARK.md` (sección `v0.10.7`), `docs/benchmark_results.json` (`schema=mesh-hybrid-benchmark-v0107-v1`, `sanitized=true`, 0 rutas locales/hostname, incluye `debug_layer` y `rechecks` de `MultiDispatch`/`AsMs`).
- **Publicación:** commit en `fix/v0.10.7-v0108-v0109-parity`, merge fast-forward a `master`, push a `origin/master`, tag anotado `v0.10.7` y GitHub Release 15 con `d3d12.dll` (1 739 264 B, SHA-256 `62ad21788d1d7107ab0b6a73f89d28647ca36c35edf43a79a48be55797bdbbd3`) y `mesh_warmer.exe` (1 230 336 B, SHA-256 `778073fade0400637e75f750b02cb7da295e9cfb2e4b4ebe8650a2e4f5c3acc8`) adjuntos.
