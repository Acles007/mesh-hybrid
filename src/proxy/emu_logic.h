// Logica pura (sin D3D12/DXC/Windows) de la emulacion Hito 3:
//  - clave O(1) de dispatch (root_sig_hash / pso_ms_hash / patron de bindings)
//  - validacion exacta de la variante FAST (docs/HITO3_CONTRACT.md 4.3)
//  - seleccion FAST vs FALLBACK y chunking estilo MeshEmu v10
// Testeable de forma aislada por tests/cpp (test_hito3_logic.cpp).
#pragma once

#include <cstdint>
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
    uint32_t fastDrawArgsOffset = 256u << 20;
    uint32_t fastTrashOffset = (256u << 20) + (64u * 1024u);
};

FastReject ValidateFastVariant(const FastCheckInput& in) noexcept;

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
    uint32_t fallbackDrawArgsOffset = 256u << 20;
    uint32_t fallbackTrashOffset = (256u << 20) + (64u * 1024u);
};

FastReject ValidateFallbackVariant(const FallbackCheckInput& in) noexcept;

// ---------------------------------------------------------------------------
// Seleccion en DispatchMesh: FAST validado vs FALLBACK
// ---------------------------------------------------------------------------
enum class VariantChoice : uint32_t { kNone = 0, kFast = 1, kFallback = 2 };

// validGroupMatch: la clave de dispatch resolvio a un MeshGroupID valido del
// PSO (o se resolvio desde la entrada del PSO y se inserto en la tabla O(1)).
VariantChoice ChooseVariant(bool validGroupMatch, bool fastValidatedAndReady, bool fallbackReady) noexcept;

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

}  // namespace mh::emu
