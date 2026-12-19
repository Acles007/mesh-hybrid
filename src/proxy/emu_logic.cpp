#include "emu_logic.h"

#include "mesh_registry.h"

namespace mh::emu {
namespace {

inline uint64_t Fold(uint64_t h, uint64_t v) {
    return registry::Mix64(h ^ registry::Mix64(v + 0x9E3779B97F4A7C15ull));
}

// Hito 5B (ABI 11): constantes de contrato (mismas que mh::dxil; emu_logic es
// pura y no incluye dxil_converter.h para poder testearse aislada).
constexpr uint64_t kFastScratchCap = 256ull << 20;
constexpr uint64_t kFastMaxGroupsCap = 3264ull;
constexpr uint32_t kExpectedDrawArgsOffset = 256u << 20;
constexpr uint32_t kExpectedTrashOffset = (256u << 20) + (64u * 1024u);

}  // namespace

uint64_t HashDispatchPattern(const DispatchPattern& p) noexcept {
    // Orden canonico requerido: args por root param ascendente y vbs por slot
    // ascendente (emu.cpp los construye asi; sin allocaciones en el hot path).
    uint64_t h = 0x4D48503155450000ull;  // "MHP1UE" + version
    h = Fold(h, static_cast<uint64_t>(p.args.size()));
    for (const DispatchArgPattern& a : p.args) {
        h = Fold(h, static_cast<uint64_t>(a.index));
        h = Fold(h, static_cast<uint64_t>(a.kind));
        h = Fold(h, a.value);
        h = Fold(h, static_cast<uint64_t>(a.size));
        h = Fold(h, a.constHash);
    }
    h = Fold(h, p.hasIb ? 1ull : 0ull);
    h = Fold(h, p.ibLocation);
    h = Fold(h, static_cast<uint64_t>(p.ibSize));
    h = Fold(h, static_cast<uint64_t>(p.ibFormat));
    h = Fold(h, static_cast<uint64_t>(p.vbs.size()));
    for (const DispatchVbPattern& v : p.vbs) {
        h = Fold(h, static_cast<uint64_t>(v.slot));
        h = Fold(h, v.location);
        h = Fold(h, static_cast<uint64_t>(v.size));
        h = Fold(h, static_cast<uint64_t>(v.stride));
    }
    return h;
}

uint64_t MakeDispatchKey(uint64_t root_sig_hash, uint64_t pso_ms_hash, const DispatchPattern& p) noexcept {
    return registry::Mix64(root_sig_hash ^ pso_ms_hash ^ HashDispatchPattern(p));
}

const char* FastRejectName(FastReject r) noexcept {
    switch (r) {
    case FastReject::kNone: return "ok";
    case FastReject::kResolveNotFound: return "resolve_not_found";
    case FastReject::kResolveNotFastPath: return "resolve_not_fast_path";
    case FastReject::kResolveRejected: return "resolve_rejected";
    case FastReject::kClassificationNotFast: return "classification_not_fast";
    case FastReject::kMeshGroupIdZero: return "mesh_group_id_zero";
    case FastReject::kAsPresent: return "as_present";
    case FastReject::kConvertAbiMismatch: return "convert_abi_mismatch";
    case FastReject::kEntryConvertAbiMismatch: return "entry_convert_abi_mismatch";
    case FastReject::kOutputTopologyNotTriangle: return "output_topology";
    case FastReject::kArtifactMissing: return "artifact_missing";
    case FastReject::kArtifactCrcMismatch: return "artifact_crc_mismatch";
    case FastReject::kConvertNotOk: return "convert_not_ok";
    case FastReject::kMetaAbiMismatch: return "meta_abi_mismatch";
    case FastReject::kMetaLayoutHashMismatch: return "meta_layout_hash_mismatch";
    case FastReject::kFastNotAvailable: return "fast_not_available";
    case FastReject::kFastNotIndexOnly: return "fast_not_index_only";
    case FastReject::kMetaVertsMismatch: return "meta_verts_mismatch";
    case FastReject::kMetaPrimsMismatch: return "meta_prims_mismatch";
    case FastReject::kMetaVertexBytesMismatch: return "meta_vertex_bytes_mismatch";
    case FastReject::kMetaNumThreadsMismatch: return "meta_numthreads_mismatch";
    case FastReject::kMetaOutputTopologyMismatch: return "meta_output_topology_mismatch";
    case FastReject::kEntryVertsMismatch: return "entry_verts_mismatch";
    case FastReject::kEntryPrimsMismatch: return "entry_prims_mismatch";
    case FastReject::kEntryNumThreadsMismatch: return "entry_numthreads_mismatch";
    case FastReject::kEntryOutputTopologyMismatch: return "entry_output_topology_mismatch";
    case FastReject::kEntryVertexStrideNotZero: return "entry_vertex_stride_nonzero";
    case FastReject::kHashesMismatch: return "hashes_mismatch";
    case FastReject::kParsedMetaMismatch: return "parsed_meta_mismatch";
    case FastReject::kVariantSizeMismatch: return "variant_size_mismatch";
    case FastReject::kFlagsFallbackRequired: return "flags_fallback_required";
    case FastReject::kFastIndexSizeInvalid: return "fast_index_size_invalid";
    case FastReject::kFastIndexR16Mismatch: return "fast_index_r16_mismatch";
    case FastReject::kFastCompactedInvalid: return "fast_compacted_invalid";
    case FastReject::kFastLayoutMismatch: return "fast_layout_mismatch";
    case FastReject::kMetaOffsetsMismatch: return "meta_offsets_mismatch";
    case FastReject::kFallbackIndexSizeInvalid: return "fallback_index_size_invalid";
    case FastReject::kFallbackFlagsInvalid: return "fallback_flags_invalid";
    }
    return "unknown";
}

FastReject ValidateFastVariant(const FastCheckInput& in) noexcept {
    constexpr uint32_t kFastClass = static_cast<uint32_t>(registry::MregClassification::STATIC_FAST_PATH);
    constexpr uint32_t kRejectedClass = static_cast<uint32_t>(registry::MregClassification::REJECTED);
    constexpr uint16_t kTriangleTopo = static_cast<uint16_t>(registry::MregOutputTopology::TRIANGLE);

    if (!in.resolveFound || !in.entryPresent) return FastReject::kResolveNotFound;
    if (in.resolveRejected) return FastReject::kResolveRejected;
    if (!in.resolveUseFastPath) return FastReject::kResolveNotFastPath;
    if (in.resolveEffectiveClassification != kFastClass) return FastReject::kResolveNotFastPath;
    if (in.entryClassification != kFastClass) return FastReject::kClassificationNotFast;
    if (in.entryClassification == kRejectedClass) return FastReject::kResolveRejected;
    if (in.entryMeshGroupId == 0) return FastReject::kResolveNotFastPath;
    if (in.entryFlags & ~registry::kKnownFlagsMask) return FastReject::kFlagsFallbackRequired;
    if (registry::IsFallbackRequired(in.entryFlags)) return FastReject::kFlagsFallbackRequired;
    if (in.streamHasAs || in.entryAsHash != 0 || in.computedAsHash != 0) return FastReject::kAsPresent;
    if (in.entryConvertAbi != in.convertAbiCurrent) return FastReject::kEntryConvertAbiMismatch;
    if (in.convertAbi != in.convertAbiCurrent || in.metaConvertAbi != in.convertAbiCurrent)
        return FastReject::kConvertAbiMismatch;
    if (in.entryOutputTopology != kTriangleTopo) return FastReject::kOutputTopologyNotTriangle;
    if (in.entryArtifactCrc32 == 0) return FastReject::kArtifactMissing;
    if (!in.convertOk) return FastReject::kConvertNotOk;
    if (in.artifactCrc32 == 0 || in.metaBundleCrc32 == 0 || in.artifactCrc32 != in.entryArtifactCrc32 ||
        in.metaBundleCrc32 != in.entryArtifactCrc32 || in.artifactCrc32 != in.metaBundleCrc32)
        return FastReject::kArtifactCrcMismatch;
    if (in.metaMagic != 0x544D484Du || in.metaVersion != 1u || in.metaHeaderSize != 208u)
        return FastReject::kMetaAbiMismatch;
    if (in.metaLayoutHash != in.computedLayoutHash || in.entryLayoutHash != in.computedLayoutHash)
        return FastReject::kMetaLayoutHashMismatch;
    if (!in.fastAvailable) return FastReject::kFastNotAvailable;
    if (!in.fastIndexOnly) return FastReject::kFastNotIndexOnly;
    // Hito 5B (ABI 11): index_size de FAST en {2,4}; INDEX_R16 exige
    // AVAILABLE|INDEX_ONLY, COMPACTED e index_size==2; sin INDEX_R16 exige
    // index_size==4 (R32 legacy non-compacted).
    if (in.fastIndexSize != 2 && in.fastIndexSize != 4) return FastReject::kFastIndexSizeInvalid;
    if (in.fastIndexR16) {
        if (!in.fastAvailable || !in.fastIndexOnly) return FastReject::kFastIndexR16Mismatch;
        if (!in.fastCompacted) return FastReject::kFastIndexR16Mismatch;
        if (in.fastIndexSize != 2) return FastReject::kFastIndexR16Mismatch;
    } else if (in.fastIndexSize != 4) {
        return FastReject::kFastIndexR16Mismatch;
    }
    if (in.actualCsSize == 0 || in.actualVsSize == 0 || in.actualCsSize != in.fastCsSize ||
        in.actualVsSize != in.fastVsSize)
        return FastReject::kVariantSizeMismatch;
    if (in.fastMaxVerts != in.entryMaxVerts) return FastReject::kEntryVertsMismatch;
    if (in.fastMaxPrims != in.entryMaxPrims) return FastReject::kEntryPrimsMismatch;
    if (in.fastVertexBytes != 0 || in.entryVertexStride != 0) return FastReject::kMetaVertexBytesMismatch;
    if (in.entryOutputTopology != kTriangleTopo) return FastReject::kEntryOutputTopologyMismatch;
    if (in.entryMsHash != in.computedMsHash || in.entryPsHash != in.computedPsHash ||
        in.entryAsHash != in.computedAsHash || in.entryRootSigHash != in.computedRootSigHash)
        return FastReject::kHashesMismatch;
    if (in.metaParsed) {
        if (in.parsedMaxVerts != in.fastMaxVerts || in.parsedMaxPrims != in.fastMaxPrims)
            return FastReject::kParsedMetaMismatch;
        if (in.parsedNumThreadsX != in.fastNumThreadsX || in.parsedNumThreadsY != in.fastNumThreadsY ||
            in.parsedNumThreadsZ != in.fastNumThreadsZ)
            return FastReject::kParsedMetaMismatch;
        if (in.parsedOutputTopology != kTriangleTopo) return FastReject::kParsedMetaMismatch;
        if (in.entryNumThreadsX != in.parsedNumThreadsX || in.entryNumThreadsY != in.parsedNumThreadsY ||
            in.entryNumThreadsZ != in.parsedNumThreadsZ)
            return FastReject::kEntryNumThreadsMismatch;
        if (in.entryMaxVerts != in.parsedMaxVerts || in.entryMaxPrims != in.parsedMaxPrims)
            return FastReject::kParsedMetaMismatch;
        if (in.entryOutputTopology != in.parsedOutputTopology) return FastReject::kEntryOutputTopologyMismatch;
        if (in.fastMaxVerts != in.parsedMaxVerts || in.fastMaxPrims != in.parsedMaxPrims)
            return FastReject::kMetaVertsMismatch;
        if (in.fastNumThreadsX != in.parsedNumThreadsX || in.fastNumThreadsY != in.parsedNumThreadsY ||
            in.fastNumThreadsZ != in.parsedNumThreadsZ)
            return FastReject::kMetaNumThreadsMismatch;
    }
    if (in.fastMaxVerts == 0 || in.fastMaxVerts > 256 || in.fastMaxPrims == 0 || in.fastMaxPrims > 256)
        return FastReject::kMetaVertsMismatch;
    if (in.fastMaxGroups == 0) return FastReject::kMetaVertsMismatch;
    // idx_region (alineado) debe caber en el scratch de indices.
    if (static_cast<uint64_t>(in.fastIdxRegion) > (256ull << 20)) return FastReject::kMetaVertsMismatch;
    // Hito 5B (ABI 11): offsets de la region de argumentos indirectos/trash.
    if (in.fastDrawArgsOffset != kExpectedDrawArgsOffset || in.fastTrashOffset != kExpectedTrashOffset)
        return FastReject::kMetaOffsetsMismatch;
    // Layout FAST compacted (AVAILABLE|INDEX_ONLY|COMPACTED|INDEX_R16):
    // idx_bytes_por_grupo = max_prims * 3 * index_size
    // limit = kMaxFastGroups (3264); si index_size==2 (R16) se acota ademas a
    // 65536 / max_verts (los indices de salida R16 son gv+v locales al chunk
    // con gv = g_local*max_verts, deben caber en uint16).
    // max_groups = min(kScratchCap / idx_bytes, limit)
    // idx_region = align256(max_groups * idx_bytes) <= kScratchCap
    if (in.fastCompacted) {
        if (!in.fastAvailable || !in.fastIndexOnly) return FastReject::kFastCompactedInvalid;
        const uint64_t idxBytes = static_cast<uint64_t>(in.fastMaxPrims) * 3ull *
                                  static_cast<uint64_t>(in.fastIndexSize);
        if (idxBytes == 0) return FastReject::kFastLayoutMismatch;
        uint64_t limit = kFastMaxGroupsCap;
        if (in.fastIndexSize == 2) {
            if (in.fastMaxVerts == 0 || in.fastMaxVerts > 65536) return FastReject::kFastLayoutMismatch;
            const uint64_t r16Limit = 65536ull / static_cast<uint64_t>(in.fastMaxVerts);
            if (r16Limit < limit) limit = r16Limit;
        }
        uint64_t expectedGroups = kFastScratchCap / idxBytes;
        if (expectedGroups > limit) expectedGroups = limit;
        if (static_cast<uint64_t>(in.fastMaxGroups) != expectedGroups) return FastReject::kFastLayoutMismatch;
        const uint64_t rawBytes = expectedGroups * idxBytes;
        const uint64_t idxRegion = (rawBytes + 255ull) & ~255ull;
        if (idxRegion > kFastScratchCap) return FastReject::kFastLayoutMismatch;
        if (static_cast<uint64_t>(in.fastIdxRegion) != idxRegion) return FastReject::kFastLayoutMismatch;
    }
    return FastReject::kNone;
}

FastReject ValidateFallbackVariant(const FallbackCheckInput& in) noexcept {
    constexpr uint16_t kTriangleTopo = static_cast<uint16_t>(registry::MregOutputTopology::TRIANGLE);
    if (!in.convertOk) return FastReject::kConvertNotOk;
    if (in.metaMagic != 0x544D484Du || in.metaVersion != 1u || in.metaHeaderSize != 208u)
        return FastReject::kMetaAbiMismatch;
    if (in.metaConvertAbi != in.convertAbiCurrent) return FastReject::kConvertAbiMismatch;
    if (in.metaLayoutHash != in.computedLayoutHash) return FastReject::kMetaLayoutHashMismatch;
    if (!in.fallbackAvailable) return FastReject::kFastNotAvailable;
    if (in.actualCsSize == 0 || in.actualVsSize == 0 || in.actualCsSize != in.fallbackCsSize ||
        in.actualVsSize != in.fallbackVsSize)
        return FastReject::kVariantSizeMismatch;
    if (in.fallbackMaxVerts == 0 || in.fallbackMaxVerts > 256 || in.fallbackMaxPrims == 0 ||
        in.fallbackMaxPrims > 256)
        return FastReject::kMetaVertsMismatch;
    if (in.fallbackMaxGroups == 0) return FastReject::kMetaVertsMismatch;
    if (in.fallbackNumThreadsX == 0 || in.fallbackNumThreadsY == 0 || in.fallbackNumThreadsZ == 0)
        return FastReject::kMetaNumThreadsMismatch;
    // Hito 5B (ABI 11): FALLBACK siempre index_size==4 y sin R16/COMPACTED.
    if (in.fallbackIndexSize != 4) return FastReject::kFallbackIndexSizeInvalid;
    if (in.fallbackIndexR16 || in.fallbackCompacted) return FastReject::kFallbackFlagsInvalid;
    if (in.fallbackDrawArgsOffset != kExpectedDrawArgsOffset ||
        in.fallbackTrashOffset != kExpectedTrashOffset)
        return FastReject::kMetaOffsetsMismatch;
    // M4: acotar vertexBytes y comprobar idx_region + maxGroups*maxVerts*
    // vertexBytes <= scratchCap por division segura (sin overflow uint64).
    if (in.fallbackVertexBytes < 4 || in.fallbackVertexBytes > 4096 ||
        (in.fallbackVertexBytes & 3u) != 0)
        return FastReject::kMetaVertsMismatch;
    // Contrato mesh_registry.bin <-> meta.bin (ARCHITECTURE_MAP 4.3 /
    // HITO3_CONTRACT 1-2): entry.geometry.vertex_stride guarda el stride
    // empaquetado del FALLBACK (VariantMeta.fallback.vertex_bytes). Un 0 es
    // legitimo (entrada provisional o artefacto VS mode / sin buffer de
    // vertices) y se tolera; si la entrada declara un stride no nulo debe
    // coincidir exactamente con fallbackVertexBytes. Cualquier discrepancia
    // invalida FALLBACK (fail-safe: no se dibuja con un artefacto que no
    // corresponde al contrato del registro).
    if (in.entryVertexStride != 0 && in.entryVertexStride != in.fallbackVertexBytes)
        return FastReject::kMetaVertexBytesMismatch;
    const uint64_t scratchCap = in.scratchCap;
    if (static_cast<uint64_t>(in.fallbackIdxRegion) > scratchCap) return FastReject::kMetaVertsMismatch;
    const uint64_t idxPerGroup = static_cast<uint64_t>(in.fallbackMaxPrims) * 12ull;
    if (idxPerGroup == 0 || static_cast<uint64_t>(in.fallbackMaxGroups) >
                                 static_cast<uint64_t>(in.fallbackIdxRegion) / idxPerGroup)
        return FastReject::kMetaVertsMismatch;
    const uint64_t vtxPerGroup =
        static_cast<uint64_t>(in.fallbackMaxVerts) * static_cast<uint64_t>(in.fallbackVertexBytes);
    if (vtxPerGroup == 0) return FastReject::kMetaVertsMismatch;
    const uint64_t remaining = scratchCap - static_cast<uint64_t>(in.fallbackIdxRegion);
    if (static_cast<uint64_t>(in.fallbackMaxGroups) > remaining / vtxPerGroup)
        return FastReject::kMetaVertsMismatch;
    if (in.metaParsed) {
        // La metadata parseada del MS y la del bundle deben coincidir (ambas
        // derivan del mismo bytecode). Una discrepancia con la entrada del
        // registro NO invalida FALLBACK: es precisamente el motivo para usarlo
        // (ya se registro en logs/failed como metadata_mismatch).
        if (in.parsedMaxVerts != in.fallbackMaxVerts || in.parsedMaxPrims != in.fallbackMaxPrims)
            return FastReject::kParsedMetaMismatch;
        if (in.parsedNumThreadsX != in.fallbackNumThreadsX || in.parsedNumThreadsY != in.fallbackNumThreadsY ||
            in.parsedNumThreadsZ != in.fallbackNumThreadsZ)
            return FastReject::kMetaNumThreadsMismatch;
        if (in.parsedOutputTopology != kTriangleTopo) return FastReject::kParsedMetaMismatch;
    }
    return FastReject::kNone;
}

VariantChoice ChooseVariant(bool validGroupMatch, bool fastValidatedAndReady, bool fallbackReady) noexcept {
    if (validGroupMatch && fastValidatedAndReady) return VariantChoice::kFast;
    if (fallbackReady) return VariantChoice::kFallback;
    return VariantChoice::kNone;
}

UploadChunkBudget LimitChunksToUploadSlots(uint64_t requestedChunks, uint32_t freeSlots) noexcept {
    UploadChunkBudget b;
    const uint64_t f = static_cast<uint64_t>(freeSlots);
    if (requestedChunks > f) {
        b.accepted = freeSlots;
        b.truncated = true;
    } else {
        b.accepted = static_cast<uint32_t>(requestedChunks);
        b.truncated = false;
    }
    return b;
}

bool ValidBytecodeLength(uint64_t len) noexcept { return len > 0ull && len <= (64ull << 20); }

uint64_t NextUploadReservationId(uint64_t& counter) noexcept {
    ++counter;
    if (counter == 0ull || counter == kUploadSlotReserved) counter = 1ull;
    return counter;
}

bool UploadSlotFreeForReserve(uint64_t pending, uint64_t completed) noexcept {
    if (pending == 0ull) return true;
    if (pending == kUploadSlotReserved) return false;
    return pending <= completed;
}

void ReserveUploadSlot(uint32_t slot, uint64_t reservaId, std::vector<uint64_t>& pending,
                       std::vector<uint64_t>& ownerReservaId) noexcept {
    if (slot >= pending.size() || reservaId == 0ull) return;
    pending[slot] = kUploadSlotReserved;
    if (slot < ownerReservaId.size()) ownerReservaId[slot] = reservaId;
}

bool AssignUploadSlotExecution(uint32_t slot, uint64_t reservaId, uint64_t signalValue,
                               std::vector<uint64_t>& pending,
                               std::vector<uint64_t>& ownerReservaId) noexcept {
    if (slot >= pending.size() || reservaId == 0ull || signalValue == 0ull ||
        signalValue == kUploadSlotReserved)
        return false;
    if (pending[slot] != kUploadSlotReserved) return false;
    if (slot >= ownerReservaId.size() || ownerReservaId[slot] != reservaId) return false;
    pending[slot] = signalValue;
    return true;
}

bool ReleaseReservedUploadSlot(uint32_t slot, uint64_t reservaId, std::vector<uint64_t>& pending,
                               std::vector<uint64_t>& ownerReservaId) noexcept {
    if (slot >= pending.size() || reservaId == 0ull) return false;
    if (pending[slot] != kUploadSlotReserved) return false;
    if (slot >= ownerReservaId.size() || ownerReservaId[slot] != reservaId) return false;
    pending[slot] = 0ull;
    ownerReservaId[slot] = 0ull;
    return true;
}

void ComputeChunkDims(uint32_t x, uint32_t y, uint32_t z, uint32_t maxGroups, uint32_t& cx, uint32_t& cy,
                      uint32_t& cz) noexcept {
    cx = x;
    cy = y;
    cz = z;
    if (!maxGroups) {
        cx = cy = cz = 0;
        return;
    }
    const uint64_t total = static_cast<uint64_t>(x) * static_cast<uint64_t>(y) * static_cast<uint64_t>(z);
    if (total <= maxGroups) return;
    const uint64_t xy = static_cast<uint64_t>(x) * static_cast<uint64_t>(y);
    if (xy <= maxGroups) {
        cz = static_cast<uint32_t>(maxGroups / xy);
        if (cz == 0) cz = 1;
    } else if (x <= maxGroups) {
        cy = static_cast<uint32_t>(maxGroups / x);
        if (cy == 0) cy = 1;
        cz = 1;
    } else {
        cx = maxGroups;
        cy = 1;
        cz = 1;
    }
}

}  // namespace mh::emu
