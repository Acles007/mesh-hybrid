// Logica pura (sin D3D12/DXC/Windows) de la emulacion Hito 3:
//  - clave O(1) de dispatch (root_sig_hash / pso_ms_hash / patron de bindings)
//  - validacion exacta de la variante FAST (docs/HITO3_CONTRACT.md 4.3)
//  - seleccion FAST vs FALLBACK y chunking estilo MeshEmu v10
// Testeable de forma aislada por tests/cpp (test_hito3_logic.cpp).
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace mh::emu {

// ---------------------------------------------------------------------------
// Clave de dispatch O(1) (sin leer memoria GPU)
// ---------------------------------------------------------------------------
struct DispatchArgPattern {
    enum Kind : uint32_t { kCbv = 1, kSrv = 2, kUav = 3, kTable = 4, kConsts = 5 };
    uint32_t index = 0;
    uint32_t kind = 0;
    uint64_t value = 0;     // VA (Cbv/Srv/Uav) o GPU descriptor handle (Table)
    uint32_t size = 0;      // dwords de root constants (Consts); 0 en el resto
    uint64_t constHash = 0; // hash FNV-1a de los valores de root constants (M8)
};

struct DispatchVbPattern {
    uint32_t slot = 0;
    uint64_t location = 0;
    uint32_t size = 0;
    uint32_t stride = 0;
};

struct DispatchPattern {
    std::vector<DispatchArgPattern> args;
    bool hasIb = false;
    uint64_t ibLocation = 0;
    uint32_t ibSize = 0;
    uint32_t ibFormat = 0;
    std::vector<DispatchVbPattern> vbs;
};

// hash64 estable del patron (orden canonico: args por indice, VBs por slot).
uint64_t HashDispatchPattern(const DispatchPattern& p) noexcept;

// mix64(root_sig_hash ^ pso_ms_hash ^ hash64(patron)) (contrato Hito 3).
uint64_t MakeDispatchKey(uint64_t root_sig_hash, uint64_t pso_ms_hash, const DispatchPattern& p) noexcept;

// ---------------------------------------------------------------------------
// Validacion de la variante FAST (STATIC_FAST_PATH)
// Nota B3: el contrato §4.3 NO exige que la entrada lleve el bit
// INDEX_ONLY_FASTPATH (analyze_meshes puede no emitirlo); el bit obligatorio
// es el de VariantMeta.fast (AVAILABLE|INDEX_ONLY). La entrada solo debe pasar
// flags conocidos y sin kFallbackRequiredMask/PSO_CREATE_FAILED.
// ---------------------------------------------------------------------------
enum class FastReject : uint32_t {
    kNone = 0,
    kResolveNotFound,
    kResolveNotFastPath,
    kResolveRejected,
    kClassificationNotFast,
    kMeshGroupIdZero,
    kAsPresent,
    kConvertAbiMismatch,
    kEntryConvertAbiMismatch,
    kOutputTopologyNotTriangle,
    kArtifactMissing,
    kArtifactCrcMismatch,
    kConvertNotOk,
    kMetaAbiMismatch,
    kMetaLayoutHashMismatch,
    kFastNotAvailable,
    kFastNotIndexOnly,
    kMetaVertsMismatch,
    kMetaPrimsMismatch,
    kMetaVertexBytesMismatch,
    kMetaNumThreadsMismatch,
    kMetaOutputTopologyMismatch,
    kEntryVertsMismatch,
    kEntryPrimsMismatch,
    kEntryNumThreadsMismatch,
    kEntryOutputTopologyMismatch,
    kEntryVertexStrideNotZero,
    kHashesMismatch,
    kParsedMetaMismatch,
    kVariantSizeMismatch,
    kFlagsFallbackRequired,
    // Hito 5B (ABI 11): layout FAST compacted / indices R16.
    kFastIndexSizeInvalid,
    kFastIndexR16Mismatch,
    kFastCompactedInvalid,
    kFastLayoutMismatch,
    kMetaOffsetsMismatch,
    kFallbackIndexSizeInvalid,
    kFallbackFlagsInvalid,
    // Hito 6 (Objetivo 2): auto-FAST y defensa NanFreeFast.
    kNanFreeFastNotTrusted,
    kAutoFastNanSanitizedMissing,
};

const char* FastRejectName(FastReject r) noexcept;

// Campos independientes de dxil_converter.h / D3D12 para poder testear con
// fixtures sinteticos. emu.cpp los rellena desde Resolution/MetaFile/MsMeta.
struct FastCheckInput {
    // Resolucion del registro
    bool resolveFound = false;
    bool resolveUseFastPath = false;
    bool resolveRejected = false;
    uint32_t resolveEffectiveClassification = 0;
    bool entryPresent = false;

    // Entrada del registro
    uint32_t entryClassification = 0;
    uint32_t entryFlags = 0;
    uint32_t entryConvertAbi = 0;
    uint64_t entryMeshGroupId = 0;
    uint64_t entryLayoutHash = 0;
    uint64_t entryMsHash = 0;
    uint64_t entryPsHash = 0;
    uint64_t entryAsHash = 0;
    uint64_t entryRootSigHash = 0;
    uint32_t entryVertexStride = 0;
    uint32_t entryArtifactCrc32 = 0;
    uint16_t entryMaxVerts = 0;
    uint16_t entryMaxPrims = 0;
    uint16_t entryNumThreadsX = 0;
    uint16_t entryNumThreadsY = 0;
    uint16_t entryNumThreadsZ = 0;
    uint16_t entryOutputTopology = 0;

    // Datos calculados en runtime
    bool convertOk = false;
    bool streamHasAs = false;
    uint32_t convertAbiCurrent = 0;
    uint32_t convertAbi = 0;
    uint64_t computedLayoutHash = 0;
    uint64_t computedMsHash = 0;
    uint64_t computedPsHash = 0;
    uint64_t computedAsHash = 0;
    uint64_t computedRootSigHash = 0;
    bool metaParsed = false;
    uint32_t parsedNumThreadsX = 0;
    uint32_t parsedNumThreadsY = 0;
    uint32_t parsedNumThreadsZ = 0;
    uint32_t parsedMaxVerts = 0;
    uint32_t parsedMaxPrims = 0;
    uint32_t parsedOutputTopology = 0;

    // MetaFile / VariantMeta fast del ConvertResult
    uint32_t metaMagic = 0;
    uint16_t metaVersion = 0;
    uint16_t metaHeaderSize = 0;
    uint32_t metaConvertAbi = 0;
    uint64_t metaLayoutHash = 0;
    uint32_t metaBundleCrc32 = 0;
    uint32_t artifactCrc32 = 0;
    bool fastAvailable = false;
    bool fastIndexOnly = false;
    uint32_t fastMaxVerts = 0;
    uint32_t fastMaxPrims = 0;
    uint32_t fastVertexBytes = 0;
    uint32_t fastMaxGroups = 0;
    uint32_t fastIdxRegion = 0;
    uint16_t fastNumThreadsX = 0;
    uint16_t fastNumThreadsY = 0;
    uint16_t fastNumThreadsZ = 0;
    uint32_t fastCsSize = 0;
    uint32_t fastVsSize = 0;
    uint32_t actualCsSize = 0;
    uint32_t actualVsSize = 0;
    // Hito 5B (ABI 11): VariantMeta.fast.index_size (tamano del indice de SALIDA
    // en scratch: 2=R16, 4=R32), flags INDEX_R16/COMPACTED y offsets de meta.
    uint16_t fastIndexSize = 4;
    bool fastIndexR16 = false;
    bool fastCompacted = false;
    uint32_t fastDrawArgsOffset = 48u << 20;
    uint32_t fastTrashOffset = (48u << 20) + (64u * 1024u);
    // Hito 6 (Objetivo 2): flags crudos de VariantMeta.fast y politica NaN.
    // fastFlags == 0 en fixtures legacy significa "no informado" (se usan los
    // booleanos fastCompacted/fastIndexR16/fastAvailable/fastIndexOnly).
    uint32_t fastFlags = 0;
    bool fastNanFreeFast = false;
    bool fastNanSanitized = false;
    // Solo true para entradas de registro validas STATIC_FAST_PATH|ASSET_VERIFIED
    // (Hito 5A). El auto-FAST de grupos no verificados nunca lo activa.
    bool trustAssetFinite = false;
};

FastReject ValidateFastVariant(const FastCheckInput& in) noexcept;

// Hito 6 (Objetivo 2): validacion pura de la variante FAST promocionada sin
// entrada de registro (grupo ausente => inspeccion estatica DXIL/PSO). No usa
// ningun campo entry*/resolve* de FastCheckInput. Exige ademas saneamiento NaN
// obligatorio y rechaza kVariantFlagNanFreeFast como defensa en profundidad.
FastReject ValidateAutoFastVariant(const FastCheckInput& in) noexcept;

// Hito 6 (Objetivo 2): politica de MESH_HYBRID_AUTO_FAST (default ON; "0" OFF,
// "1"/vacio/ausente ON). Funcion pura testeable.
bool AutoFastPolicyFromEnv(const char* value, bool present) noexcept;

// Validacion de la variante FALLBACK (ruta segura obligatoria).
struct FallbackCheckInput {
    bool convertOk = false;
    uint32_t metaMagic = 0;
    uint16_t metaVersion = 0;
    uint16_t metaHeaderSize = 0;
    uint32_t metaConvertAbi = 0;
    uint32_t convertAbiCurrent = 0;
    uint64_t metaLayoutHash = 0;
    uint64_t computedLayoutHash = 0;
    bool fallbackAvailable = false;
    uint32_t fallbackMaxVerts = 0;
    uint32_t fallbackMaxPrims = 0;
    uint32_t fallbackVertexBytes = 0;
    uint32_t fallbackMaxGroups = 0;
    uint32_t fallbackIdxRegion = 0;
    uint16_t fallbackNumThreadsX = 0;
    uint16_t fallbackNumThreadsY = 0;
    uint16_t fallbackNumThreadsZ = 0;
    uint32_t fallbackCsSize = 0;
    uint32_t fallbackVsSize = 0;
    uint32_t actualCsSize = 0;
    uint32_t actualVsSize = 0;
    bool metaParsed = false;
    uint32_t parsedMaxVerts = 0;
    uint32_t parsedMaxPrims = 0;
    uint32_t parsedNumThreadsX = 0;
    uint32_t parsedNumThreadsY = 0;
    uint32_t parsedNumThreadsZ = 0;
    uint32_t parsedOutputTopology = 0;
    bool entryPresent = false;
    // entry.geometry.vertex_stride (mesh_registry.bin): stride empaquetado del
    // fallback. 0 es legitimo (registro provisional / VS mode); si es no nulo
    // debe coincidir con fallbackVertexBytes (meta.bin).
    uint32_t entryVertexStride = 0;
    uint16_t entryMaxVerts = 0;
    uint16_t entryMaxPrims = 0;
    uint16_t entryNumThreadsX = 0;
    uint16_t entryNumThreadsY = 0;
    uint16_t entryNumThreadsZ = 0;
    uint16_t entryOutputTopology = 0;
    uint32_t scratchCap = 0;
    // Hito 5B (ABI 11): el FALLBACK siempre es R32 sin compactar.
    uint16_t fallbackIndexSize = 4;
    bool fallbackIndexR16 = false;
    bool fallbackCompacted = false;
    // Hito 6 (B4): flags crudos de VariantMeta.fallback (ABI 11).
    // Contrato ABI 11: AVAILABLE=0x1, NAN_SANITIZED=0x4, NAN_FREE_FAST=0x40
    // (ademas INDEX_ONLY=0x2, INDEX_R16=0x80, COMPACTED=0x100, solo FAST).
    // Default 0x5 (AVAILABLE|NAN_SANITIZED) para no romper fixtures legacy.
    uint32_t fallbackFlags = 0x5u;
    uint32_t fallbackDrawArgsOffset = 48u << 20;
    uint32_t fallbackTrashOffset = (48u << 20) + (64u * 1024u);
};

FastReject ValidateFallbackVariant(const FallbackCheckInput& in) noexcept;

// ---------------------------------------------------------------------------
// Seleccion en DispatchMesh: FAST validado vs FALLBACK
// ---------------------------------------------------------------------------
enum class VariantChoice : uint32_t { kNone = 0, kFast = 1, kFallback = 2 };

// validGroupMatch: la clave de dispatch resolvio a un MeshGroupID valido del
// PSO (o se resolvio desde la entrada del PSO y se inserto en la tabla O(1)).
VariantChoice ChooseVariant(bool validGroupMatch, bool fastValidatedAndReady, bool fallbackReady) noexcept;

// Hito 6 (Objetivo 2): seleccion con politica auto-FAST. Para PSOs auto-FAST
// basta validGroupMatch y ausencia de discrepancia de evidencia index_size (la
// evidencia b1[0] no es obligatoria: el conversor no la usa para elegir
// variante y compacted/R16 ya acota). Para entradas de registro se mantiene la
// exigencia actual de evidencia b1[0]. Cualquier fastValidatedAndReady==false
// (auto-FAST desactivado, entrada explicita FULL_COMPUTE_FALLBACK/REJECTED/
// UNKNOWN o validacion rechazada) degrada a FALLBACK.
VariantChoice ChooseVariantForPso(bool validGroupMatch, bool indexEvidence, bool indexMismatch,
                                  bool autoFast, bool fastValidatedAndReady, bool fallbackReady) noexcept;

// ---------------------------------------------------------------------------
// Chunking MeshEmu v10 (slices Z -> filas Y -> runs X)
// ---------------------------------------------------------------------------
void ComputeChunkDims(uint32_t x, uint32_t y, uint32_t z, uint32_t maxGroups, uint32_t& cx, uint32_t& cy,
                      uint32_t& cz) noexcept;

// M1: presupuesto de chunks segun slots libres del upload ring. Nunca se
// procesan/allocan mas chunks que slots libres hay (si se excede se trunca y
// se registra warning en el proxy, sin pisar slots pendientes de la GPU).
struct UploadChunkBudget {
    uint32_t accepted = 0;
    bool truncated = false;
};

UploadChunkBudget LimitChunksToUploadSlots(uint64_t requestedChunks, uint32_t freeSlots) noexcept;

// M2: limite duro de bytecode de shader (0 < len <= 64 MiB).
bool ValidBytecodeLength(uint64_t len) noexcept;

// ---------------------------------------------------------------------------
// Hito 4 (residual Medio Hito 3): token de reserva/ownerGen por slot del
// upload ring. Cada reserva incrementa un contador monotono y guarda su id
// junto al slot; OnClReset solo libera el slot si sigue reservado (UINT64_MAX)
// y el id coincide (evita liberar un slot re-reservado por otra CL tras wrap).
// ---------------------------------------------------------------------------
inline constexpr uint64_t kUploadSlotReserved = UINT64_MAX;

struct UploadSlotRef {
    uint32_t slot = 0;
    uint64_t reservaId = 0;
};

// Siguiente id de reserva (nunca 0; 0 = sin propietario).
uint64_t NextUploadReservationId(uint64_t& counter) noexcept;

// Un slot esta libre si no tiene fence pendiente (0) o si su fence ya
// completo (!= UINT64_MAX && <= completed).
bool UploadSlotFreeForReserve(uint64_t pending, uint64_t completed) noexcept;

// Marca el slot como reservado por reservaId (pending=UINT64_MAX).
void ReserveUploadSlot(uint32_t slot, uint64_t reservaId, std::vector<uint64_t>& pending,
                       std::vector<uint64_t>& ownerReservaId) noexcept;

// Asocia el fence de una ejecucion al slot SOLO si sigue reservado por la
// misma reserva (pending==UINT64_MAX && owner==reservaId). Devuelve true si
// actualizo el slot.
bool AssignUploadSlotExecution(uint32_t slot, uint64_t reservaId, uint64_t signalValue,
                               std::vector<uint64_t>& pending,
                               std::vector<uint64_t>& ownerReservaId) noexcept;

// Libera el slot SOLO si pending==UINT64_MAX y ownerReservaId==reservaId.
// Devuelve true si lo libero (slot nunca enviado a ExecuteCommandLists).
bool ReleaseReservedUploadSlot(uint32_t slot, uint64_t reservaId, std::vector<uint64_t>& pending,
                               std::vector<uint64_t>& ownerReservaId) noexcept;

// ---------------------------------------------------------------------------
// Hotfix v0.10.8 (paridad Rust v0.10.8 logic.rs): upload ring multi-bloque.
// Bloques de 4096 slots x 256 B (1 MiB) creados bajo demanda hasta 32 bloques
// (32 MiB / 131072 slots). Logica pura/testeable (sin GPU).
// ---------------------------------------------------------------------------
inline constexpr uint32_t kUploadSlotsPerBlock = 4096u;
inline constexpr uint32_t kUploadMaxBlocks = 32u;
inline constexpr uint32_t kUploadMaxSlots = kUploadSlotsPerBlock * kUploadMaxBlocks;

struct UploadBlockIndex {
    uint32_t block = 0;
    uint32_t local = 0;
};

// Convierte un slot global en (bloque, slot local) para bloques fijos.
UploadBlockIndex UploadSlotBlockLocal(uint32_t slot, uint32_t slotsPerBlock) noexcept;

// Escaneo circular sobre los slots existentes del anillo (posible multi-bloque)
// reservando hasta `want` slots libres/reciclables por fence. Actualiza cursor
// al slot siguiente al ultimo examinado. `acceptedRefs` recibe las reservas.
uint64_t ReserveUploadRingExisting(std::vector<uint64_t>& slotPending, std::vector<uint64_t>& slotReservaId,
                                   uint32_t& cursor, uint64_t& reservaCounter, uint64_t want,
                                   uint64_t completed, std::vector<UploadSlotRef>& acceptedRefs) noexcept;

struct UploadGrowthPlan {
    size_t newBlocks = 0;
    uint64_t accepted = 0;
};

// Planifica cuantos bloques nuevos crear para satisfacer `want` reservas con
// `alreadyAccepted` ya disponibles, con tope `maxBlocks`.
UploadGrowthPlan PlanUploadGrowth(size_t currentBlocks, uint32_t slotsPerBlock, size_t maxBlocks,
                                  uint64_t alreadyAccepted, uint64_t want) noexcept;

// ---------------------------------------------------------------------------
// Hotfix v0.10.8 (Bloque 2 causa raiz 2): coordenadas de chunk por indice
// lineal (slices Z -> filas Y -> runs X). Lo comparten la fusion y la ruta
// inmediata para reanudar desde el chunk no emitido sin reiniciar en 0.
// ---------------------------------------------------------------------------
struct ChunkCoord {
    uint32_t ox = 0;
    uint32_t oy = 0;
    uint32_t oz = 0;
    uint32_t nx = 0;
    uint32_t ny = 0;
    uint32_t nz = 0;
};

bool ChunkCoordsAt(size_t k, uint32_t x, uint32_t y, uint32_t z, uint32_t cx, uint32_t cy, uint32_t cz,
                   ChunkCoord* out) noexcept;

// Cache negativa de fallos PSO: solo E_INVALIDARG (0x80070057) es determinista
// y cacheable; DEVICE_REMOVED/HUNG/E_OUTOFMEMORY/transitorios nunca.
inline constexpr bool IsCacheablePsoFailureHr(int32_t hr) noexcept {
    return static_cast<uint32_t>(hr) == 0x80070057u;
}

// Hotfix v0.10.9 (paridad Rust engine.rs SANITIZED_PS_AUX_MIX): mix aplicado a
// gfx_aux_hash / claves de pipeline cuando la PS fue sanitizada por
// barycentrics. Solo se aplica si sanitized==true.
inline constexpr uint64_t kSanitizedPsAuxMix = 0x9E3779B97F4A7C15ull;
inline constexpr uint64_t MixGfxAuxHash(uint64_t base, bool sanitized) noexcept {
    return sanitized ? (base ^ kSanitizedPsAuxMix) : base;
}

// ---------------------------------------------------------------------------
// Hito 6 (Objetivo 1): parseo puro de D3D12_COMMAND_SIGNATURE_DESC con
// DISPATCH_MESH, offsets de argumentos, validacion contra la root signature,
// rangos del argument/count buffer y chunking del pre-pass GPU de count.
// No depende de D3D12 ni de Windows (testeable en tests/cpp).
// ---------------------------------------------------------------------------
// Espejo de D3D12_INDIRECT_ARGUMENT_TYPE (mismos valores numericos).
enum class IndirectArgType : uint32_t {
    kDraw = 0,
    kDrawIndexed = 1,
    kDispatch = 2,
    kVertexBufferView = 3,
    kIndexBufferView = 4,
    kRootConstant = 5,  // D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT
    kConstantBufferView = 6,
    kShaderResourceView = 7,
    kUnorderedAccessView = 8,
    kDispatchRays = 9,
    kDispatchMesh = 10,
    kIncrementingConstant = 11,
};

// Espejo de D3D12_ROOT_PARAMETER_TYPE (mismos valores numericos).
enum class RootParamType : uint32_t {
    kDescriptorTable = 0,
    k32BitConstants = 1,
    kConstantBufferView = 2,
    kShaderResourceView = 3,
    kUnorderedAccessView = 4,
};

const char* IndirectArgTypeName(uint32_t type) noexcept;

struct IndirectArgDescInput {
    uint32_t type = 0;
    uint32_t rootParamIndex = 0;
    uint32_t destOffsetDwords = 0;
    uint32_t numDwords = 0;
};

struct IndirectPrefixArg {
    uint32_t type = 0;              // IndirectArgType
    uint32_t offset = 0;            // offset en bytes dentro del record
    uint32_t size = 0;              // bytes que ocupa en el record
    uint32_t rootParamIndex = 0;
    uint32_t destOffsetDwords = 0;  // solo ROOT_CONSTANT
    uint32_t numDwords = 0;         // solo ROOT_CONSTANT
};

// Resultado del analisis de una command signature con DISPATCH_MESH.
// Soporta: prefijos ROOT_CONSTANT/CBV/SRV/UAV (antes de DISPATCH_MESH) y
// DISPATCH_MESH como ultimo argumento. Rechaza de forma explicita: ausencia o
// multiplicidad de DISPATCH_MESH, argumentos posteriores al mesh, tipos no
// soportados (VBV/IBV/DRAW/DISPATCH_RAYS/desconocidos) y stride invalido.
struct CommandSignatureLayout {
    bool supported = false;
    const char* reason = "ok";
    uint32_t byteStride = 0;
    uint32_t numArgs = 0;
    uint32_t meshArgIndex = 0;
    uint32_t meshOffset = 0;
    uint32_t prefixBytes = 0;
    uint32_t totalArgBytes = 0;
    bool simple = false;       // 1 arg DISPATCH_MESH, offset 0, stride 12
    bool hasPrefixArgs = false;
    std::vector<IndirectPrefixArg> prefixArgs;
};

CommandSignatureLayout AnalyzeCommandSignature(const IndirectArgDescInput* args, uint32_t numArgs,
                                               uint32_t byteStride) noexcept;

struct RootParamSigInfo {
    uint32_t type = 0;       // RootParamType
    uint32_t numDwords = 0;  // solo k32BitConstants
};

// Valida que cada argumento prefijo referencia un root parameter existente y
// del tipo compatible (root constants dentro de rango, CBV/SRV/UAV exactos).
// Devuelve "ok" o un motivo estatico.
const char* ValidatePrefixArgsAgainstRootParams(const CommandSignatureLayout& layout,
                                                 const RootParamSigInfo* params,
                                                 uint32_t numParams) noexcept;

// Rango total [argsOffset, argsOffset + maxCount*byteStride) con validacion de
// overflow uint64 y limites del buffer (bufferBytes).
struct IndirectBatchRange {
    bool ok = false;
    const char* reason = "ok";
    uint64_t totalBytes = 0;
};

IndirectBatchRange ComputeIndirectBatchRange(uint64_t argsOffset, uint32_t maxCommandCount, uint32_t byteStride,
                                             uint64_t bufferBytes) noexcept;

// Numero de grupos de compute para el pre-pass de normalizacion por count
// (ceil(remaining/threads), acotado a maxGroupsPerDispatch para chunking).
uint32_t CountPrepChunkGroups(uint32_t remainingCommands, uint32_t threadsPerGroup,
                              uint32_t maxGroupsPerDispatch) noexcept;

// Bytes necesarios en el buffer normalizado de registros (maxCount * stride).
// Devuelve false si hay overflow o si excede capacity.
bool IndirectNormRange(uint32_t maxCommandCount, uint32_t byteStride, uint64_t capacity,
                       uint64_t* outBytes) noexcept;

// ---------------------------------------------------------------------------
// Hotfix v0.10.5 (paridad Rust v0.10.6): validacion pura previa al driver de
// ExecuteIndirect(DISPATCH_MESH), PSO emulado e firmas internas con prefijos.
// ---------------------------------------------------------------------------
// Valida layout soportado, stride 4..=512 multiplo de 4, maxCount <= 4096 y
// mesh_offset + 12 dentro del record. Devuelve nullptr si es valido o el
// motivo estatico de rechazo.
const char* ValidateIndirectLayout(const CommandSignatureLayout& layout, uint32_t maxCount) noexcept;

// Valida que el PSO emulado no este rechazado/degradado, que su root signature
// coincida con la activa de la CL y que exista al menos una variante emulada.
bool IndirectPsoReady(bool rejected, const void* clGfxRs, const void* psoGameRs, const void* computeRs,
                      const void* gfxRs, const int32_t emuIndices[6], bool hasFast, bool hasFallback) noexcept;

// Valida la forma de una command signature interna con prefijos + tail
// (DISPATCH=12, DRAW_INDEXED=20), stride prefixBytes + tailBytes en 1..=512
// multiplo de 4. Si es valida escribe el stride en outStride (si no es nulo).
bool ValidateInternalSignatureLayout(const CommandSignatureLayout& layout, uint32_t tailType,
                                     uint32_t tailBytes, uint32_t* outStride) noexcept;

// Fingerprint FNV-1a 64 del layout (stride/prefix/tail y cada prefix arg) usado
// en la clave del mapa de firmas internas cacheadas.
uint64_t InternalSigLayoutFingerprint(const CommandSignatureLayout& layout, uint32_t tailType,
                                      uint32_t tailBytes) noexcept;

// ---------------------------------------------------------------------------
// Hito 8A: Barrier Fusion y anillo scratch multi-slot
// (paridad exacta con refs/mesh-hybrid-rs/crates/mh-emu/src/logic.rs).
// ---------------------------------------------------------------------------
bool BarrierFusionEnabledFromEnv(const char* value, bool present) noexcept;

struct ScratchSlotAlloc {
    uint32_t slot = 0;
    uint64_t baseOffset = 0;
    uint64_t idxLo = 0;
    uint64_t idxHi = 0;
    uint64_t vtxLo = 0;
    uint64_t vtxHi = 0;
    // Draw-args region written by this item relative to its base.
    uint64_t extraLo = 0;
    uint64_t extraHi = 0;
    // Write-only degenerate sandbox footprint [base+K_TRASH_OFFSET, +len).
    uint64_t trashLo = 0;
    uint64_t trashHi = 0;
};

bool TryAllocScratchSlot(const ScratchSlotAlloc* existing, size_t existingCount, uint32_t maxSlots,
                         uint64_t slotStride, uint64_t totalScratchBytes, uint64_t scratchLayoutTotal,
                         uint64_t usedIdxBytes, uint64_t idxRegion, uint64_t usedVtxBytes,
                         bool indexOnly, bool compacted, uint64_t vertexBytes,
                         ScratchSlotAlloc& out) noexcept;
inline bool TryAllocScratchSlot(const ScratchSlotAlloc* existing, size_t existingCount, uint32_t maxSlots,
                                uint64_t slotStride, uint64_t totalScratchBytes, uint64_t scratchLayoutTotal,
                                uint64_t usedIdxBytes, uint64_t idxRegion, uint64_t usedVtxBytes,
                                bool indexOnly, ScratchSlotAlloc& out) noexcept {
    return TryAllocScratchSlot(existing, existingCount, maxSlots, slotStride, totalScratchBytes,
                               scratchLayoutTotal, usedIdxBytes, idxRegion, usedVtxBytes, indexOnly, false,
                               16ull, out);
}

// ---------------------------------------------------------------------------
// Hotfix v0.10.9 (Bloque 2, paridad Rust v0.10.9 logic.rs): scratch por CL con
// owners por generacion, reciclado por fence y allocator por intervalos.
// ---------------------------------------------------------------------------
// v0.10.12+: layout compacto de 48 MiB (paridad mh::dxil y Rust v0.10.16).
inline constexpr uint64_t kScratchCapBytes = 48ull << 20;
inline constexpr uint64_t kScratchDrawArgsOffset = 48ull << 20;
inline constexpr uint64_t kScratchDrawArgsRegionBytes = 64ull * 1024ull;
inline constexpr uint64_t kScratchIndirectCountOffset =
    kScratchDrawArgsOffset + kScratchDrawArgsRegionBytes - 16ull;
inline constexpr uint64_t kScratchTrashOffset = kScratchDrawArgsOffset + kScratchDrawArgsRegionBytes;
inline constexpr uint64_t kScratchTrashRegionBytes = 1ull << 20;
inline constexpr uint64_t kScratchEmuVsParamsOffset = kScratchDrawArgsOffset + 3264ull * 20ull;
inline constexpr uint64_t kScratchEmuVsParamsBytes = 32ull;
inline constexpr uint64_t kScratchItemMaxRel = kScratchTrashOffset + kScratchTrashRegionBytes;
inline constexpr uint64_t kScratchTrashWriteBytes = 16ull;
// Compact FAST slot stride: K_DRAW_ARGS_REGION_BYTES + 256 guard = 65792 B.
inline constexpr uint64_t kScratchFastSlotStride = kScratchDrawArgsRegionBytes + 256ull;
inline constexpr uint32_t kScratchFastSlots = 765u;  // floor(48 MiB / 65792)
inline constexpr uint32_t kScratchFastMaxSlots = kScratchFastSlots;
inline constexpr uint32_t kScratchFastBitmapWords = 12u;
inline constexpr uint64_t kScratchFastZoneBytes = kScratchFastSlotStride * kScratchFastSlots;
inline constexpr uint32_t kScratchFusionBatchCap = 32u;
inline constexpr uint32_t kScratchNoSlot = 0xFFFFFFFFu;

inline constexpr uint64_t ScratchTrashWriteLen(uint64_t vertexBytes) noexcept {
    const uint64_t need = vertexBytes > kScratchTrashWriteBytes ? vertexBytes : kScratchTrashWriteBytes;
    const uint64_t add = need > (~0ull - 15ull) ? ~0ull : (need + 15ull);
    return add & ~15ull;
}
bool ScratchSlotConflictsWith(const ScratchSlotAlloc& a, const ScratchSlotAlloc& b) noexcept;

struct ScratchSlotRun {
    uint32_t start = 0;
    uint32_t len = 0;
};
inline bool operator==(const ScratchSlotRun& a, const ScratchSlotRun& b) noexcept {
    return a.start == b.start && a.len == b.len;
}
struct ScratchAllocDiag {
    uint64_t neededBytes = 0;
    uint32_t freeSlots = 0;
    uint32_t maxRun = 0;
};
uint32_t ScratchSlotRunLen(uint64_t usedIdxBytes) noexcept;
bool ScratchFastBitmapFindRun(const uint64_t* words, size_t wordsLen, uint32_t slotCount,
                              uint32_t startHint, uint32_t need, uint32_t& outStart) noexcept;
void ScratchFastBitmapMark(uint64_t* words, size_t wordsLen, uint32_t start, uint32_t len) noexcept;
void ScratchFastBitmapClear(uint64_t* words, size_t wordsLen, uint32_t start, uint32_t len) noexcept;
bool ScratchFastBitmapIsSet(const uint64_t* words, size_t wordsLen, uint32_t slot) noexcept;
void ScratchFastBitmapFreeStats(const uint64_t* words, size_t wordsLen, uint32_t slotCount,
                                uint32_t& outFreeSlots, uint32_t& outMaxRun) noexcept;
bool ScratchFastBitmapRangeIsFree(const uint64_t* words, size_t wordsLen, uint32_t slotCount,
                                  uint32_t start, uint32_t len) noexcept;
int ScratchFastReuseRunIndex(const ScratchSlotRun* runs, size_t runCount, size_t cursor, uint32_t need,
                             uint32_t slotCount, const uint64_t* words, size_t wordsLen) noexcept;
bool ScratchFastGrowRunLen(const uint64_t* words, size_t wordsLen, uint32_t slotCount, uint32_t start,
                           uint32_t len, uint32_t need, uint32_t& outLen) noexcept;

// Pool scratch compacto (MESH_HYBRID_SCRATCH_MB): 96/128 MiB por VRAM, 72..512.
inline constexpr uint32_t kScratchPoolMbDefaultLowVram = 96u;
inline constexpr uint32_t kScratchPoolMbDefaultHighVram = 128u;
inline constexpr uint32_t kScratchPoolMbMin = 72u;
inline constexpr uint32_t kScratchPoolMbMax = 512u;
inline constexpr uint64_t kScratchVramHighThresholdBytes = 6ull << 30;
uint32_t DefaultScratchPoolMb(bool hasDedicatedVram, uint64_t dedicatedVramBytes) noexcept;
uint32_t ScratchPoolMbFromEnv(const char* value, bool present, bool hasDedicatedVram,
                              uint64_t dedicatedVramBytes) noexcept;
void SetScratchPoolMbOverrideForTest(int valueMb) noexcept;  // <0 limpia
uint32_t EffectiveScratchPoolMb(bool hasDedicatedVram, uint64_t dedicatedVramBytes) noexcept;
uint64_t ScratchPoolTotalBytes(uint32_t poolMb) noexcept;
std::vector<uint32_t> ScratchPoolCandidatesMb(uint32_t requestedMb);
uint64_t ScratchPoolBaseMax(uint64_t totalScratchBytes) noexcept;
uint32_t ScratchPoolFastSlotCount(uint64_t totalScratchBytes) noexcept;

// Pacing de sumisiones en vuelo (MESH_HYBRID_MAX_INFLIGHT).
inline constexpr uint32_t kDefaultMaxInflightSubmissions = 12u;
inline constexpr uint32_t kMaxMaxInflightSubmissions = 256u;
uint32_t MaxInflightFromEnv(const char* value, bool present) noexcept;
void SetMaxInflightOverrideForTest(int value) noexcept;  // <0 limpia
uint32_t MaxInflightSubmissions() noexcept;
std::optional<uint64_t> InflightWaitTarget(uint64_t fenceNext, uint64_t completed,
                                           uint32_t maxInflight) noexcept;
bool MinInflightUploadFence(const uint64_t* slotPending, size_t count, uint64_t completed,
                            uint64_t& outFence) noexcept;
bool UploadRingHasReserved(const uint64_t* slotPending, size_t count) noexcept;

enum class ScratchOwnerKind : uint8_t {
    kFast = 0,
    kFallback = 1,
    kAs = 2,
};

struct ScratchByteRange {
    uint64_t lo = 0;
    uint64_t hi = 0;
};

bool ScratchRangesOverlap(uint64_t aLo, uint64_t aHi, uint64_t bLo, uint64_t bHi) noexcept;
bool ScratchAllocsOverlap(const ScratchSlotAlloc& a, const ScratchSlotAlloc& b) noexcept;
bool ScratchRangesConflictOtherCl(uint64_t aCl, const ScratchByteRange* aRanges, size_t aCount,
                                  uint64_t bCl, const ScratchByteRange* bRanges,
                                  size_t bCount) noexcept;

// Valida un item en `base` absoluto contra el layout real de scratch
// (indices, vertices, draw-args y trash) y limites de `totalScratchBytes`.
bool MakeScratchAlloc(uint32_t slot, uint64_t base, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                      uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly,
                      ScratchSlotAlloc& out) noexcept;
bool MakeScratchAlloc(uint32_t slot, uint64_t base, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                      uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly, bool compacted,
                      uint64_t vertexBytes, ScratchSlotAlloc& out) noexcept;

// Aritmetica Rust v0.10.12+ (allocs secuenciales O(1) y base dedicada).
bool TryAllocScratchFastSeq(const ScratchSlotAlloc* existing, size_t existingCount, uint32_t slot,
                            uint64_t windowBase, uint64_t windowSize, uint64_t totalScratchBytes,
                            uint64_t usedIdxBytes, uint64_t idxRegion, uint64_t usedVtxBytes,
                            bool indexOnly, bool compacted, uint64_t vertexBytes,
                            ScratchSlotAlloc& out) noexcept;
bool TryAllocScratchFallbackSeq(const ScratchSlotAlloc* existing, size_t existingCount, uint32_t slot,
                                uint64_t startBase, uint64_t maxBase, uint64_t totalScratchBytes,
                                uint64_t usedIdxBytes, uint64_t idxRegion, uint64_t usedVtxBytes,
                                bool indexOnly, bool compacted, uint64_t vertexBytes,
                                ScratchSlotAlloc& out) noexcept;
bool FindFreeScratchBase(const ScratchByteRange* obstaclesLive, size_t obstacleLiveCount,
                         const ScratchByteRange* obstaclesTrash, size_t obstacleTrashCount,
                         const uint64_t* forbiddenExactBases, size_t forbiddenCount, uint64_t start,
                         uint64_t maxBase, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                         uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly, bool compacted,
                         uint64_t vertexBytes, uint64_t& outBase) noexcept;

// Alloc dentro de una ventana del CL (FAST tight-packing / FALLBACK stride).
bool TryAllocScratchWindowed(const ScratchSlotAlloc* existing, size_t existingCount,
                             const ScratchSlotAlloc* foreign, size_t foreignCount, uint32_t slot,
                             uint64_t windowBase, uint64_t windowSize, uint64_t slotStride,
                             uint64_t totalScratchBytes, uint64_t usedIdxBytes, uint64_t idxRegion,
                             uint64_t usedVtxBytes, bool indexOnly, bool compacted, uint64_t vertexBytes,
                             ScratchSlotAlloc& out) noexcept;
inline bool TryAllocScratchWindowed(const ScratchSlotAlloc* existing, size_t existingCount,
                                    const ScratchSlotAlloc* foreign, size_t foreignCount, uint32_t slot,
                                    uint64_t windowBase, uint64_t windowSize, uint64_t slotStride,
                                    uint64_t totalScratchBytes, uint64_t usedIdxBytes, uint64_t idxRegion,
                                    uint64_t usedVtxBytes, bool indexOnly, ScratchSlotAlloc& out) noexcept {
    return TryAllocScratchWindowed(existing, existingCount, foreign, foreignCount, slot, windowBase,
                                   windowSize, slotStride, totalScratchBytes, usedIdxBytes, idxRegion,
                                   usedVtxBytes, indexOnly, false, 16ull, out);
}

// Valida un item en una base absoluta contra `existing` y `foreign`.
bool TryAllocScratchAtBase(const ScratchSlotAlloc* existing, size_t existingCount,
                           const ScratchSlotAlloc* foreign, size_t foreignCount, uint32_t slot,
                           uint64_t baseOffset, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                           uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly,
                           ScratchSlotAlloc& out) noexcept;
bool TryAllocScratchAtBase(const ScratchSlotAlloc* existing, size_t existingCount,
                           const ScratchSlotAlloc* foreign, size_t foreignCount, uint32_t slot,
                           uint64_t baseOffset, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                           uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly, bool compacted,
                           uint64_t vertexBytes, ScratchSlotAlloc& out) noexcept;

// Rangos fisicos reales [idx, vtx, draw-args] de un item en `base` (legacy).
void ScratchItemRanges(uint64_t base, uint64_t usedIdx, uint64_t idxRegion, uint64_t usedVtx,
                       bool indexOnly, ScratchByteRange out[3]) noexcept;

// Predicados de identidad/generacion/fence de owners scratch.
bool ScratchOwnerActive(uint64_t ownerCl, uint64_t ownerGen, uint64_t cl, uint64_t gen) noexcept;
bool ScratchOwnerShouldSeal(uint64_t ownerCl, uint64_t ownerGen, uint64_t fence, uint64_t cl,
                            uint64_t gen) noexcept;
bool ScratchOwnerShouldDrain(uint64_t fence, uint64_t completed) noexcept;
bool ScratchOwnerShouldReleaseUnsubmitted(uint64_t ownerCl, uint64_t fence, uint64_t cl) noexcept;

// Tope de batch de fusion (ring_slots; degenerado 0 => 1).
bool ScratchBatchFull(size_t pendingLen, uint32_t ringSlots) noexcept;

// v0.10.12/13: binding plan por comando ExecuteIndirect DISPATCH_MESH.
struct IndirectVariantBinding {
    uint32_t off[6] = {0, 0, 0, 0, 0, 0};
    uint64_t offVa = 0;
    uint64_t gfxArgsVa = 0;
};
IndirectVariantBinding IndirectFastBinding(bool eiIsFast, uint64_t zeroVa, uint64_t markerVa,
                                           uint64_t scratchItemVa, uint64_t meshVa) noexcept;

// Busqueda O(M log M) de la primera base 256-aligned en [start, maxBase] sin
// solape con `obstacles` (rangos absolutos half-open) ni `forbiddenExactBases`.
bool FindFreeScratchBase(const ScratchByteRange* obstacles, size_t obstacleCount,
                         const uint64_t* forbiddenExactBases, size_t forbiddenCount, uint64_t start,
                         uint64_t maxBase, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                         uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly,
                         uint64_t& outBase) noexcept;

std::vector<size_t> PlanCsEmissionOrder(const std::vector<std::pair<uint64_t, uintptr_t>>& keys,
                                        bool hasGameUav);

// Hito 9 (Hito 6 Rust): magia exacta de division unsigned 32 bits para el
// `VS FAST` sobre dims en el upload ring: devuelve `(s << 20) | m` con
// `sh = floor(log2(d))`, `s = 16 + sh`, `m = ceil(2^s / d)`, exacta para
// `0 <= g <= 32767` y `1 <= d <= 65535`. Devuelve 0 si `d == 0 || d > 65535`.
uint32_t PackFastUdivMagic(uint32_t d) noexcept;

// ---------------------------------------------------------------------------
// Hito 8B: politicas Tier-0 (MESH_HYBRID_TIER0) y Tier-1 (MESH_HYBRID_PACKED_ATTR).
// Paridad exacta con refs/mesh-hybrid-rs/crates/mh-emu/src/logic.rs.
// ---------------------------------------------------------------------------
enum class Tier0Mode : uint32_t {
    kAuto = 0,
    kOff = 1,
    kForce = 2,
};

Tier0Mode Tier0ModeFromEnv(const char* value) noexcept;
bool PackedAttrEnabledFromEnv(const char* value) noexcept;

// ---------------------------------------------------------------------------
// Hito 10 (v0.10.2, paridad Rust `v0.10.2`): compatibilidad real-world.
// ---------------------------------------------------------------------------
// Parser estricto de `MESH_HYBRID_SYNTHETIC_STANDIN` (opt-in; default OFF).
// Acepta solo "1"/"true"/"yes"/"on" (case-insensitive, con trim).
bool ParseSyntheticStandin(const char* value) noexcept;

// Politica de tipos de command list en CreateCommandList/CreateCommandList1:
// todos los tipos se ofrecen a HookCommandList (que decide capacidades
// graficas por QueryInterface).
bool ShouldHookCommandListType(uint32_t type) noexcept;

// ---------------------------------------------------------------------------
// Hotfix v0.10.3 (paridad Rust c3687d4): filtros de QueryInterface por GUID.
// Estructura pura de 16 bytes con el layout exacto de COM `GUID`.
// ---------------------------------------------------------------------------
struct GuidValue {
    uint32_t data1 = 0;
    uint16_t data2 = 0;
    uint16_t data3 = 0;
    uint8_t data4[8] = {};
};
static_assert(sizeof(GuidValue) == 16, "GuidValue debe tener el layout ABI de GUID");

// Acepta SOLO ID3D12Device (Device0) y ID3D12Device1..17.
bool RiidIsDeviceQi(const GuidValue& iid) noexcept;
// Rechaza IUnknown, ID3D12Object, ID3D12DeviceChild e ID3D12CommandList;
// cualquier otro QI exitoso se considera GraphicsCommandListN.
bool RiidIsHookableClQi(const GuidValue& iid) noexcept;

// Proteccion contra pasar PSOs emulados/stand-in al driver D3D12 real.
void* SanitizeInitialPsoForDriver(void* pso, bool isEmuPso) noexcept;
bool ShouldForwardExecuteBundle(void* bundle, bool isEmuPso) noexcept;
bool ShouldForwardSetPipelineState(bool isEmuPso) noexcept;

// Orden de preferencia para el PSO visible del juego:
// fast.gfx -> fast.cs -> fallback.gfx -> fallback.cs -> as_cs -> tier0.gfx.
enum class StandInCandidate : uint32_t {
    kFastGfx = 0,
    kFastCs,
    kFallbackGfx,
    kFallbackCs,
    kAsCs,
    kTier0Gfx,
};

enum class StandinPolicyChoice : uint32_t {
    kReal = 0,
    kDummy,
    kFallbackStream,
};

struct StandinCandidateEntry {
    StandInCandidate kind = StandInCandidate::kFastGfx;
    uintptr_t addr = 0;
};

struct StandinPolicyResult {
    StandinPolicyChoice choice = StandinPolicyChoice::kDummy;
    StandInCandidate kind = StandInCandidate::kFastGfx;
    uintptr_t addr = 0;
};

using StandinCollisionFn = bool (*)(uintptr_t addr, void* ctx);

StandinPolicyResult ChooseStandinPolicy(const StandinCandidateEntry* candidates, size_t count,
                                        StandinCollisionFn collides, void* ctx) noexcept;
StandinPolicyResult ChooseStandinPolicyExt(const StandinCandidateEntry* candidates, size_t count,
                                           StandinCollisionFn collides, void* ctx, bool riidSupported,
                                           bool dummyAvailable) noexcept;

// Hito 10 (v0.10.2): politica de fallos y validacion de variantes (paridad
// Rust v0.10.2: las validaciones internas y fallos de creacion de variantes
// degradan a FALLBACK/stream fallback sin escribir `pso_failed`).
// Compone flags de contexto de fallo anadiendo MregFlags::PSO_CREATE_FAILED
// (1<<14 = 0x4000) solo cuando el PSO realmente no pudo crearse.
uint32_t BuildPsoFailureFlags(uint32_t entryFlags, bool markCreateFailed) noexcept;

// Auto-FAST solo tiene sentido con PS real (no depth-only), variante FAST
// disponible y saneamiento NaN activo. Si falta cualquiera, no se intenta la
// validacion auto-FAST y se degrada a FALLBACK.
bool ShouldAttemptAutoFast(bool hasPs, bool fastAvailable, bool fastNanSanitized) noexcept;

// Plan puro de validacion FAST/FALLBACK para HandleCreateMeshPipelineState.
// - PS nulo/vacio (depth-only): no valida FAST (fastValid=false, FALLBACK).
// - res.found: valida FAST de registro (resuelve rechazos -> FALLBACK).
// - res.found=false y autoFastEligible: valida auto-FAST solo si FAST esta
//   disponible y NAN_SANITIZED; si no, degrada a FALLBACK sin validacion.
struct VariantValidationPlan {
    bool validateFast = false;
    bool validateAutoFast = false;
};
VariantValidationPlan PlanVariantValidation(bool hasPs, bool resolveFound, bool autoFastEligible,
                                            bool fastAvailable, bool fastNanSanitized) noexcept;

// Hito 10 (v0.10.2): con variantes emuladas se intenta primero el handle real
// de variante/dummy; si no quedo ninguna (fallo de creacion gfx fast/fallback,
// PS rechazado, etc.) se prefiere el fallback real null_vs del stream.
enum class StandinSelectionMode : uint32_t {
    kEmuCandidatesFirst = 0,
    kStreamFallbackFirst,
};
StandinSelectionMode ChooseStandinSelectionMode(bool hasEmuVariant) noexcept;

}  // namespace mh::emu
