#include "emu_logic.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "mesh_registry.h"

namespace mh::emu {
namespace {

inline uint64_t Fold(uint64_t h, uint64_t v) {
    return registry::Mix64(h ^ registry::Mix64(v + 0x9E3779B97F4A7C15ull));
}

// Hito 5B (ABI 11): constantes de contrato (mismas que mh::dxil; emu_logic es
// pura y no incluye dxil_converter.h para poder testearse aislada).
constexpr uint64_t kFastScratchCap = 48ull << 20;
constexpr uint64_t kFastMaxGroupsCap = 3264ull;
constexpr uint32_t kExpectedDrawArgsOffset = 48u << 20;
constexpr uint32_t kExpectedTrashOffset = (48u << 20) + (64u * 1024u);
// Hito 6 (Objetivo 2): bits de VariantMeta.flags (mismos que mh::dxil).
constexpr uint32_t kVarFlagAvailable = 1u << 0;
constexpr uint32_t kVarFlagIndexOnly = 1u << 1;
constexpr uint32_t kVarFlagNanSanitized = 1u << 2;
constexpr uint32_t kVarFlagAmplification = 1u << 4;
constexpr uint32_t kVarFlagRejected = 1u << 5;
constexpr uint32_t kVarFlagNanFreeFast = 1u << 6;
constexpr uint32_t kVarFlagIndexR16 = 1u << 7;
constexpr uint32_t kVarFlagCompacted = 1u << 8;
constexpr uint32_t kVarFlagPackedAttr = 1u << 9;
constexpr uint32_t kVarKnownFlagsMask = 0x3FFu;

}  // namespace

bool AutoFastPolicyFromEnv(const char* value, bool present) noexcept {
    if (!present || !value || value[0] == '\0') return true;
    return !(value[0] == '0' && value[1] == '\0');
}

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
    case FastReject::kNanFreeFastNotTrusted: return "nan_free_fast_not_trusted";
    case FastReject::kAutoFastNanSanitizedMissing: return "auto_fast_nan_sanitized_missing";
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
    if ((in.fastFlags & kVarFlagPackedAttr) != 0u) return FastReject::kFlagsFallbackRequired;
    // Hito 6 (Objetivo 2): defensa en profundidad. La variante NanFreeFast solo
    // es valida para entradas de registro verificadas (trust_asset_finite).
    if ((in.fastNanFreeFast || (in.fastFlags & kVarFlagNanFreeFast) != 0u) && !in.trustAssetFinite)
        return FastReject::kNanFreeFastNotTrusted;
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
    // Hito 5B/7 (ABI 11): index_size de FAST en {2,4}; INDEX_R16 exige
    // AVAILABLE|INDEX_ONLY e index_size==2 (valido tanto COMPACTED como DIRECT);
    // sin INDEX_R16 exige index_size==4 (R32 legacy non-compacted).
    if (in.fastIndexSize != 2 && in.fastIndexSize != 4) return FastReject::kFastIndexSizeInvalid;
    if (in.fastIndexR16) {
        if (!in.fastAvailable || !in.fastIndexOnly) return FastReject::kFastIndexR16Mismatch;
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
    if (static_cast<uint64_t>(in.fastIdxRegion) > (48ull << 20)) return FastReject::kMetaVertsMismatch;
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
    if (in.fastCompacted || in.fastIndexR16) {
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

FastReject ValidateAutoFastVariant(const FastCheckInput& in) noexcept {
    constexpr uint16_t kTriangleTopo = static_cast<uint16_t>(registry::MregOutputTopology::TRIANGLE);
    // Sin entrada de registro: solo se usan campos calculados en runtime y del
    // bundle/meta FAST. Cualquier duda => rechazo (el llamante degrada a
    // FALLBACK).
    if (in.streamHasAs || in.computedAsHash != 0) return FastReject::kAsPresent;
    if (!in.convertOk) return FastReject::kConvertNotOk;
    if (in.convertAbiCurrent != registry::kConvertAbiCurrent) return FastReject::kConvertAbiMismatch;
    if (in.convertAbi != in.convertAbiCurrent || in.metaConvertAbi != in.convertAbiCurrent)
        return FastReject::kConvertAbiMismatch;
    if (in.metaMagic != 0x544D484Du || in.metaVersion != 1u || in.metaHeaderSize != 208u)
        return FastReject::kMetaAbiMismatch;
    if (in.computedLayoutHash == 0 || in.metaLayoutHash != in.computedLayoutHash)
        return FastReject::kMetaLayoutHashMismatch;
    if (in.computedMsHash == 0 || in.computedRootSigHash == 0) return FastReject::kHashesMismatch;
    if (!in.metaParsed) return FastReject::kParsedMetaMismatch;
    if (in.parsedOutputTopology != kTriangleTopo) return FastReject::kOutputTopologyNotTriangle;
    if (in.artifactCrc32 == 0 || in.metaBundleCrc32 == 0) return FastReject::kArtifactMissing;
    if (in.artifactCrc32 != in.metaBundleCrc32) return FastReject::kArtifactCrcMismatch;

    // Flags: saneamiento NaN obligatorio y NanFreeFast prohibido (grupo no
    // verificado). Se rechazan bits desconocidos y flags de rechazo/amplification.
    if (in.fastNanFreeFast || (in.fastFlags & kVarFlagNanFreeFast) != 0u)
        return FastReject::kNanFreeFastNotTrusted;
    if ((in.fastFlags & ~kVarKnownFlagsMask) != 0u) return FastReject::kFlagsFallbackRequired;
    if ((in.fastFlags & (kVarFlagRejected | kVarFlagAmplification | kVarFlagPackedAttr)) != 0u)
        return FastReject::kFlagsFallbackRequired;
    const bool nanSanitized = in.fastNanSanitized || (in.fastFlags & kVarFlagNanSanitized) != 0u;
    if (!nanSanitized) return FastReject::kAutoFastNanSanitizedMissing;
    if (!in.fastAvailable) return FastReject::kFastNotAvailable;
    if (!in.fastIndexOnly) return FastReject::kFastNotIndexOnly;
    if (in.fastFlags != 0u) {
        if (((in.fastFlags & kVarFlagAvailable) != 0u) != in.fastAvailable)
            return FastReject::kFlagsFallbackRequired;
        if (((in.fastFlags & kVarFlagIndexOnly) != 0u) != in.fastIndexOnly)
            return FastReject::kFlagsFallbackRequired;
        if (((in.fastFlags & kVarFlagCompacted) != 0u) != in.fastCompacted)
            return FastReject::kFastCompactedInvalid;
        if (((in.fastFlags & kVarFlagIndexR16) != 0u) != in.fastIndexR16)
            return FastReject::kFastIndexR16Mismatch;
    }
    if (in.fastVertexBytes != 0) return FastReject::kMetaVertexBytesMismatch;

    // Metadata/numthreads: fast debe coincidir con la metadata parseada del MS.
    if (in.parsedMaxVerts != in.fastMaxVerts || in.parsedMaxPrims != in.fastMaxPrims)
        return FastReject::kParsedMetaMismatch;
    if (in.fastNumThreadsX == 0 || in.fastNumThreadsY == 0 || in.fastNumThreadsZ == 0)
        return FastReject::kMetaNumThreadsMismatch;
    if (in.parsedNumThreadsX != in.fastNumThreadsX || in.parsedNumThreadsY != in.fastNumThreadsY ||
        in.parsedNumThreadsZ != in.fastNumThreadsZ)
        return FastReject::kMetaNumThreadsMismatch;
    if (in.fastMaxVerts == 0 || in.fastMaxVerts > 256 || in.fastMaxPrims == 0 || in.fastMaxPrims > 256)
        return FastReject::kMetaVertsMismatch;

    // Artefactos FAST presentes y coherentes con el tamano declarado.
    if (in.actualCsSize == 0 || in.actualVsSize == 0 || in.actualCsSize != in.fastCsSize ||
        in.actualVsSize != in.fastVsSize)
        return FastReject::kVariantSizeMismatch;

    // index_size / INDEX_R16 / COMPACTED coherentes (Hito 7: R16 valido tanto
    // COMPACTED como DIRECT).
    if (in.fastIndexSize != 2 && in.fastIndexSize != 4) return FastReject::kFastIndexSizeInvalid;
    if (in.fastIndexR16) {
        if (in.fastIndexSize != 2) return FastReject::kFastIndexR16Mismatch;
    } else if (in.fastIndexSize != 4) {
        return FastReject::kFastIndexR16Mismatch;
    }
    if (in.fastCompacted && (!in.fastAvailable || !in.fastIndexOnly)) return FastReject::kFastCompactedInvalid;

    // Offsets ABI 11.
    if (in.fastDrawArgsOffset != kExpectedDrawArgsOffset || in.fastTrashOffset != kExpectedTrashOffset)
        return FastReject::kMetaOffsetsMismatch;

    // Layout/limites de scratch.
    if (in.fastMaxGroups == 0) return FastReject::kFastLayoutMismatch;
    const uint64_t maxVerts = static_cast<uint64_t>(in.fastMaxVerts);
    const uint64_t maxPrims = static_cast<uint64_t>(in.fastMaxPrims);
    const uint64_t indexSize = static_cast<uint64_t>(in.fastIndexSize);
    const uint64_t idxBytes =
        (in.fastCompacted || in.fastIndexR16) ? (maxPrims * 3ull * indexSize) : (maxPrims * 12ull);
    if (idxBytes == 0ull) return FastReject::kFastLayoutMismatch;
    const uint64_t groups = static_cast<uint64_t>(in.fastMaxGroups);
    if (groups > kFastScratchCap / idxBytes) return FastReject::kFastLayoutMismatch;
    if (in.fastCompacted || in.fastIndexR16) {
        uint64_t limit = kFastMaxGroupsCap;
        if (in.fastIndexSize == 2) {
            if (in.fastMaxVerts == 0) return FastReject::kFastLayoutMismatch;
            const uint64_t r16Limit = 65536ull / maxVerts;
            if (r16Limit < limit) limit = r16Limit;
        }
        uint64_t expectedGroups = kFastScratchCap / idxBytes;
        if (expectedGroups > limit) expectedGroups = limit;
        if (expectedGroups == 0ull) return FastReject::kFastLayoutMismatch;
        const uint64_t expectedRegion = (expectedGroups * idxBytes + 255ull) & ~255ull;
        if (expectedRegion > kFastScratchCap) return FastReject::kFastLayoutMismatch;
        if (groups != expectedGroups) return FastReject::kFastLayoutMismatch;
        if (static_cast<uint64_t>(in.fastIdxRegion) != expectedRegion)
            return FastReject::kFastLayoutMismatch;
    } else {
        const uint64_t rawBytes = groups * idxBytes;
        if (rawBytes > kFastScratchCap || static_cast<uint64_t>(in.fastIdxRegion) < rawBytes ||
            static_cast<uint64_t>(in.fastIdxRegion) > kFastScratchCap)
            return FastReject::kFastLayoutMismatch;
    }
    return FastReject::kNone;
}

FastReject ValidateFallbackVariant(const FallbackCheckInput& in) noexcept {
    constexpr uint16_t kLineTopo = 2u;  // Hito 7 Fase 3: topologia LINE (DXIL raw 1)
    constexpr uint16_t kTriangleTopo = static_cast<uint16_t>(registry::MregOutputTopology::TRIANGLE);
    if (!in.convertOk) return FastReject::kConvertNotOk;
    if (in.metaMagic != 0x544D484Du || in.metaVersion != 1u || in.metaHeaderSize != 208u)
        return FastReject::kMetaAbiMismatch;
    if (in.metaConvertAbi != in.convertAbiCurrent) return FastReject::kConvertAbiMismatch;
    if (in.metaLayoutHash != in.computedLayoutHash) return FastReject::kMetaLayoutHashMismatch;
    if (!in.fallbackAvailable) return FastReject::kFastNotAvailable;
    // B4 + Hito 7 Fase 3 + Hito 8B: FALLBACK exige AVAILABLE|NAN_SANITIZED y
    // no puede llevar flags exclusivos de FAST (NAN_FREE_FAST 0x40, INDEX_R16
    // 0x80, COMPACTED 0x100, INDEX_ONLY 0x2) ni bits desconocidos;
    // NEEDS_LOWER16 (0x8), AMPLIFICATION (0x10) y PACKED_ATTR (0x200) si son
    // legitimos.
    if ((in.fallbackFlags & 0x5u) != 0x5u) return FastReject::kFallbackFlagsInvalid;
    if ((in.fallbackFlags & ~0x21Du) != 0u) return FastReject::kFallbackFlagsInvalid;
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
    const uint64_t idxPerPrim = (in.metaParsed && in.parsedOutputTopology == kLineTopo) ? 8ull : 12ull;
    const uint64_t idxPerGroup = static_cast<uint64_t>(in.fallbackMaxPrims) * idxPerPrim;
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
        if (in.parsedOutputTopology != kTriangleTopo && in.parsedOutputTopology != kLineTopo)
            return FastReject::kParsedMetaMismatch;
    }
    return FastReject::kNone;
}

VariantChoice ChooseVariant(bool validGroupMatch, bool fastValidatedAndReady, bool fallbackReady) noexcept {
    if (validGroupMatch && fastValidatedAndReady) return VariantChoice::kFast;
    if (fallbackReady) return VariantChoice::kFallback;
    return VariantChoice::kNone;
}

VariantChoice ChooseVariantForPso(bool validGroupMatch, bool indexEvidence, bool indexMismatch,
                                  bool autoFast, bool fastValidatedAndReady, bool fallbackReady) noexcept {
    const bool evidenceOk = autoFast ? !indexMismatch : (indexEvidence && !indexMismatch);
    return ChooseVariant(validGroupMatch && evidenceOk, fastValidatedAndReady, fallbackReady);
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

UploadBlockIndex UploadSlotBlockLocal(uint32_t slot, uint32_t slotsPerBlock) noexcept {
    if (slotsPerBlock == 0u) return UploadBlockIndex{};
    return UploadBlockIndex{slot / slotsPerBlock, slot % slotsPerBlock};
}

uint64_t ReserveUploadRingExisting(std::vector<uint64_t>& slotPending, std::vector<uint64_t>& slotReservaId,
                                   uint32_t& cursor, uint64_t& reservaCounter, uint64_t want,
                                   uint64_t completed, std::vector<UploadSlotRef>& acceptedRefs) noexcept {
    const uint32_t total = static_cast<uint32_t>(slotPending.size());
    if (total == 0u || want == 0ull) return 0ull;
    const uint32_t start = cursor % total;
    uint32_t idx = start;
    uint64_t accepted = 0ull;
    for (uint32_t examined = 0; examined < total; ++examined) {
        if (accepted >= want) break;
        const uint32_t slotIdx = idx;
        idx = (slotIdx + 1u) % total;
        const uint64_t pending = slotPending[slotIdx];
        if (pending != 0ull && !UploadSlotFreeForReserve(pending, completed)) continue;
        const uint64_t rid = NextUploadReservationId(reservaCounter);
        ReserveUploadSlot(slotIdx, rid, slotPending, slotReservaId);
        try {
            acceptedRefs.push_back(UploadSlotRef{slotIdx, rid});
        } catch (...) {
            (void)ReleaseReservedUploadSlot(slotIdx, rid, slotPending, slotReservaId);
            break;
        }
        cursor = (slotIdx + 1u) % total;
        ++accepted;
    }
    return accepted;
}

UploadGrowthPlan PlanUploadGrowth(size_t currentBlocks, uint32_t slotsPerBlock, size_t maxBlocks,
                                  uint64_t alreadyAccepted, uint64_t want) noexcept {
    UploadGrowthPlan plan{};
    plan.accepted = alreadyAccepted;
    if (alreadyAccepted >= want || slotsPerBlock == 0u) return plan;
    if (currentBlocks >= maxBlocks) return plan;
    const uint64_t remaining = want - alreadyAccepted;
    const size_t capBlocks = maxBlocks - currentBlocks;
    const uint64_t slotsU64 = static_cast<uint64_t>(slotsPerBlock);
    uint64_t needed = remaining / slotsU64 + ((remaining % slotsU64) != 0 ? 1ull : 0ull);
    const size_t newBlocks = needed > static_cast<uint64_t>(capBlocks) ? capBlocks : static_cast<size_t>(needed);
    const uint64_t addedSlots =
        static_cast<uint64_t>(newBlocks) > (~0ull) / slotsU64 ? ~0ull : static_cast<uint64_t>(newBlocks) * slotsU64;
    const uint64_t extra = remaining < addedSlots ? remaining : addedSlots;
    plan.accepted = alreadyAccepted > ~0ull - extra ? ~0ull : alreadyAccepted + extra;
    plan.newBlocks = newBlocks;
    return plan;
}

bool ChunkCoordsAt(size_t k, uint32_t x, uint32_t y, uint32_t z, uint32_t cx, uint32_t cy, uint32_t cz,
                   ChunkCoord* out) noexcept {
    if (!out || x == 0u || y == 0u || z == 0u || cx == 0u || cy == 0u || cz == 0u) return false;
    const uint32_t gridX = (x + cx - 1u) / cx;
    const uint32_t gridY = (y + cy - 1u) / cy;
    const uint32_t gridZ = (z + cz - 1u) / cz;
    if (gridX == 0u || gridY == 0u || gridZ == 0u) return false;
    const uint64_t perZ = static_cast<uint64_t>(gridX) * static_cast<uint64_t>(gridY);
    const uint64_t total = perZ * static_cast<uint64_t>(gridZ);
    if (static_cast<uint64_t>(k) >= total) return false;
    const uint64_t kk = static_cast<uint64_t>(k);
    const uint32_t iz = static_cast<uint32_t>(kk / perZ);
    const uint64_t rem = kk % perZ;
    const uint32_t iy = static_cast<uint32_t>(rem / gridX);
    const uint32_t ix = static_cast<uint32_t>(rem % gridX);
    ChunkCoord c{};
    c.ox = ix * cx;
    c.oy = iy * cy;
    c.oz = iz * cz;
    c.nx = (std::min)(cx, x - c.ox);
    c.ny = (std::min)(cy, y - c.oy);
    c.nz = (std::min)(cz, z - c.oz);
    *out = c;
    return true;
}

const char* IndirectArgTypeName(uint32_t type) noexcept {
    switch (static_cast<IndirectArgType>(type)) {
    case IndirectArgType::kDraw: return "draw";
    case IndirectArgType::kDrawIndexed: return "draw_indexed";
    case IndirectArgType::kDispatch: return "dispatch";
    case IndirectArgType::kVertexBufferView: return "vertex_buffer_view";
    case IndirectArgType::kIndexBufferView: return "index_buffer_view";
    case IndirectArgType::kRootConstant: return "root_constant";
    case IndirectArgType::kConstantBufferView: return "constant_buffer_view";
    case IndirectArgType::kShaderResourceView: return "shader_resource_view";
    case IndirectArgType::kUnorderedAccessView: return "unordered_access_view";
    case IndirectArgType::kDispatchRays: return "dispatch_rays";
    case IndirectArgType::kDispatchMesh: return "dispatch_mesh";
    case IndirectArgType::kIncrementingConstant: return "incrementing_constant";
    }
    return "unknown";
}

namespace {

CommandSignatureLayout RejectSig(uint32_t byteStride, uint32_t numArgs, const char* reason) noexcept {
    CommandSignatureLayout out;
    out.supported = false;
    out.reason = reason;
    out.byteStride = byteStride;
    out.numArgs = numArgs;
    return out;
}

}  // namespace

CommandSignatureLayout AnalyzeCommandSignature(const IndirectArgDescInput* args, uint32_t numArgs,
                                               uint32_t byteStride) noexcept {
    if (!args || numArgs == 0) return RejectSig(byteStride, numArgs, "no_arguments");
    if (byteStride == 0) return RejectSig(byteStride, numArgs, "stride_zero");
    if ((byteStride & 3u) != 0) return RejectSig(byteStride, numArgs, "stride_not_multiple_of_4");
    if (numArgs > 64) return RejectSig(byteStride, numArgs, "too_many_arguments");

    uint32_t meshCount = 0;
    uint32_t meshIndex = 0;
    for (uint32_t i = 0; i < numArgs; ++i) {
        if (args[i].type == static_cast<uint32_t>(IndirectArgType::kDispatchMesh)) {
            ++meshCount;
            meshIndex = i;
        }
    }
    if (meshCount == 0) return RejectSig(byteStride, numArgs, "no_dispatch_mesh");
    if (meshCount > 1) return RejectSig(byteStride, numArgs, "multiple_dispatch_mesh");
    if (meshIndex + 1 != numArgs) return RejectSig(byteStride, numArgs, "args_after_dispatch_mesh");

    try {
        CommandSignatureLayout out;
        out.byteStride = byteStride;
        out.numArgs = numArgs;
        out.meshArgIndex = meshIndex;
        out.prefixArgs.reserve(meshIndex);
        uint32_t offset = 0;
        for (uint32_t i = 0; i < meshIndex; ++i) {
            const IndirectArgDescInput& a = args[i];
            IndirectPrefixArg p;
            p.type = a.type;
            p.offset = offset;
            p.rootParamIndex = a.rootParamIndex;
            switch (static_cast<IndirectArgType>(a.type)) {
            case IndirectArgType::kRootConstant:
                if (a.numDwords == 0 || a.numDwords > 64)
                    return RejectSig(byteStride, numArgs, "root_constant_invalid");
                if (a.destOffsetDwords >= 64 || a.destOffsetDwords > 64u - a.numDwords)
                    return RejectSig(byteStride, numArgs, "root_constant_range");
                p.destOffsetDwords = a.destOffsetDwords;
                p.numDwords = a.numDwords;
                p.size = a.numDwords * 4u;
                break;
            case IndirectArgType::kConstantBufferView:
            case IndirectArgType::kShaderResourceView:
            case IndirectArgType::kUnorderedAccessView:
                p.size = 8u;
                break;
            case IndirectArgType::kVertexBufferView:
                return RejectSig(byteStride, numArgs, "vertex_buffer_view_unsupported");
            case IndirectArgType::kIndexBufferView:
                return RejectSig(byteStride, numArgs, "index_buffer_view_unsupported");
            case IndirectArgType::kDraw:
                return RejectSig(byteStride, numArgs, "draw_prefix_unsupported");
            case IndirectArgType::kDrawIndexed:
                return RejectSig(byteStride, numArgs, "draw_indexed_prefix_unsupported");
            case IndirectArgType::kDispatch:
                return RejectSig(byteStride, numArgs, "dispatch_prefix_unsupported");
            case IndirectArgType::kDispatchRays:
                return RejectSig(byteStride, numArgs, "dispatch_rays_unsupported");
            case IndirectArgType::kIncrementingConstant:
                return RejectSig(byteStride, numArgs, "incrementing_constant_unsupported");
            case IndirectArgType::kDispatchMesh:
                // Imposible: meshIndex es el unico DISPATCH_MESH y va al final.
                return RejectSig(byteStride, numArgs, "multiple_dispatch_mesh");
            default:
                // Incluye tipos futuros/desconocidos (p.ej. RENDER_TARGET_VIEW si
                // el runtime anadiera alguno) -> fail-safe explicito.
                return RejectSig(byteStride, numArgs, "unknown_arg_type_unsupported");
            }
            if (offset > 0xFFFFFFFFu - p.size)
                return RejectSig(byteStride, numArgs, "offsets_overflow");
            offset += p.size;
            if (offset > byteStride)
                return RejectSig(byteStride, numArgs, "stride_too_small");
            out.prefixArgs.push_back(p);
        }
        if (offset > 0xFFFFFFFFu - 12u) return RejectSig(byteStride, numArgs, "offsets_overflow");
        out.meshOffset = offset;
        out.totalArgBytes = offset + 12u;
        if (out.totalArgBytes > byteStride)
            return RejectSig(byteStride, numArgs, "stride_too_small");
        out.prefixBytes = out.meshOffset;
        out.hasPrefixArgs = !out.prefixArgs.empty();
        out.simple = (out.meshArgIndex == 0 && out.prefixBytes == 0 && out.totalArgBytes == 12u &&
                      out.byteStride == 12u);
        out.supported = true;
        out.reason = "ok";
        return out;
    } catch (...) {
        return RejectSig(byteStride, numArgs, "analysis_exception");
    }
}

const char* ValidatePrefixArgsAgainstRootParams(const CommandSignatureLayout& layout,
                                                 const RootParamSigInfo* params,
                                                 uint32_t numParams) noexcept {
    for (const IndirectPrefixArg& p : layout.prefixArgs) {
        if (p.rootParamIndex >= numParams || !params) return "root_param_out_of_range";
        const RootParamSigInfo& rp = params[p.rootParamIndex];
        const RootParamType rt = static_cast<RootParamType>(rp.type);
        switch (static_cast<IndirectArgType>(p.type)) {
        case IndirectArgType::kRootConstant:
            if (rt != RootParamType::k32BitConstants) return "root_constant_param_mismatch";
            if (p.destOffsetDwords > rp.numDwords || p.numDwords > rp.numDwords - p.destOffsetDwords)
                return "root_constant_range";
            break;
        case IndirectArgType::kConstantBufferView:
            if (rt != RootParamType::kConstantBufferView) return "cbv_param_mismatch";
            break;
        case IndirectArgType::kShaderResourceView:
            if (rt != RootParamType::kShaderResourceView) return "srv_param_mismatch";
            break;
        case IndirectArgType::kUnorderedAccessView:
            if (rt != RootParamType::kUnorderedAccessView) return "uav_param_mismatch";
            break;
        default:
            return "unsupported_prefix_kind";
        }
    }
    return "ok";
}

IndirectBatchRange ComputeIndirectBatchRange(uint64_t argsOffset, uint32_t maxCommandCount, uint32_t byteStride,
                                             uint64_t bufferBytes) noexcept {
    IndirectBatchRange out;
    if (maxCommandCount == 0) {
        out.ok = true;
        out.totalBytes = 0;
        return out;
    }
    if (byteStride == 0) {
        out.reason = "stride_zero";
        return out;
    }
    const uint64_t stride = static_cast<uint64_t>(byteStride);
    const uint64_t count = static_cast<uint64_t>(maxCommandCount);
    if (count > UINT64_MAX / stride) {
        out.reason = "args_range_overflow";
        return out;
    }
    const uint64_t span = count * stride;
    if (argsOffset > UINT64_MAX - span) {
        out.reason = "args_range_overflow";
        return out;
    }
    if (argsOffset + span > bufferBytes) {
        out.reason = "args_out_of_range";
        return out;
    }
    out.ok = true;
    out.totalBytes = span;
    return out;
}

uint32_t CountPrepChunkGroups(uint32_t remainingCommands, uint32_t threadsPerGroup,
                              uint32_t maxGroupsPerDispatch) noexcept {
    if (remainingCommands == 0 || threadsPerGroup == 0 || maxGroupsPerDispatch == 0) return 0;
    uint64_t groups = (static_cast<uint64_t>(remainingCommands) + threadsPerGroup - 1ull) / threadsPerGroup;
    if (groups > maxGroupsPerDispatch) groups = maxGroupsPerDispatch;
    return static_cast<uint32_t>(groups);
}

bool IndirectNormRange(uint32_t maxCommandCount, uint32_t byteStride, uint64_t capacity,
                       uint64_t* outBytes) noexcept {
    if (outBytes) *outBytes = 0;
    if (byteStride == 0) return false;
    if (maxCommandCount == 0) return true;
    const uint64_t count = static_cast<uint64_t>(maxCommandCount);
    const uint64_t stride = static_cast<uint64_t>(byteStride);
    if (count > UINT64_MAX / stride) return false;
    const uint64_t bytes = count * stride;
    if (bytes > capacity) return false;
    if (outBytes) *outBytes = bytes;
    return true;
}

namespace {

constexpr uint32_t kV0105MaxIndirectCommands = 4096u;
constexpr uint32_t kV0105MaxIndirectRecordStride = 512u;
constexpr uint32_t kV0105MeshArgBytes = 12u;
constexpr uint32_t kV0105DrawIndexedBytes = 20u;
constexpr uint64_t kFnv1a64Offset = 0xCBF29CE484222325ull;
constexpr uint64_t kFnv1a64Prime = 0x100000001B3ull;

inline void FeedU32Le(uint64_t& h, uint32_t v) noexcept {
    for (int i = 0; i < 4; ++i) {
        h ^= static_cast<uint64_t>((v >> (8 * i)) & 0xFFu);
        h *= kFnv1a64Prime;
    }
}

}  // namespace

const char* ValidateIndirectLayout(const CommandSignatureLayout& layout, uint32_t maxCount) noexcept {
    if (!layout.supported) return "firma no soportada";
    if (layout.byteStride < 4u || layout.byteStride > kV0105MaxIndirectRecordStride ||
        (layout.byteStride & 3u) != 0u)
        return "stride de firma fuera de limite/alineacion";
    if (maxCount > kV0105MaxIndirectCommands) return "maxCount excede limite practico 4096";
    const uint64_t meshEnd = static_cast<uint64_t>(layout.meshOffset) + kV0105MeshArgBytes;
    if (meshEnd > static_cast<uint64_t>(layout.byteStride)) return "mesh_offset fuera del record";
    return nullptr;
}

bool IndirectPsoReady(bool rejected, const void* clGfxRs, const void* psoGameRs, const void* computeRs,
                      const void* gfxRs, const int32_t emuIndices[6], bool hasFast, bool hasFallback) noexcept {
    if (rejected || psoGameRs == nullptr || clGfxRs != psoGameRs) return false;
    if (computeRs == nullptr || gfxRs == nullptr) return false;
    if (!emuIndices) return false;
    for (int i = 0; i < 6; ++i) {
        if (emuIndices[i] < 0) return false;
    }
    if (!hasFast && !hasFallback) return false;
    return true;
}

bool ValidateInternalSignatureLayout(const CommandSignatureLayout& layout, uint32_t tailType,
                                     uint32_t tailBytes, uint32_t* outStride) noexcept {
    if (!layout.supported) return false;
    const uint32_t kDispatch = static_cast<uint32_t>(IndirectArgType::kDispatch);
    const uint32_t kDrawIndexed = static_cast<uint32_t>(IndirectArgType::kDrawIndexed);
    const bool tailOk = (tailType == kDispatch && tailBytes == kV0105MeshArgBytes) ||
                        (tailType == kDrawIndexed && tailBytes == kV0105DrawIndexedBytes);
    if (!tailOk) return false;
    if (layout.numArgs == 0u || layout.numArgs > 64u || layout.prefixBytes == 0u) return false;
    if (layout.prefixArgs.size() + 1u != static_cast<size_t>(layout.numArgs)) return false;
    const uint64_t stride64 = static_cast<uint64_t>(layout.prefixBytes) + static_cast<uint64_t>(tailBytes);
    if (stride64 == 0ull || stride64 > static_cast<uint64_t>(kV0105MaxIndirectRecordStride) ||
        (stride64 & 3ull) != 0ull)
        return false;
    if (outStride) *outStride = static_cast<uint32_t>(stride64);
    return true;
}

uint64_t InternalSigLayoutFingerprint(const CommandSignatureLayout& layout, uint32_t tailType,
                                      uint32_t tailBytes) noexcept {
    uint64_t h = kFnv1a64Offset;
    FeedU32Le(h, layout.byteStride);
    FeedU32Le(h, layout.prefixBytes);
    FeedU32Le(h, tailType);
    FeedU32Le(h, tailBytes);
    FeedU32Le(h, static_cast<uint32_t>(layout.prefixArgs.size()));
    for (const IndirectPrefixArg& p : layout.prefixArgs) {
        FeedU32Le(h, p.type);
        FeedU32Le(h, p.offset);
        FeedU32Le(h, p.size);
        FeedU32Le(h, p.rootParamIndex);
        FeedU32Le(h, p.destOffsetDwords);
        FeedU32Le(h, p.numDwords);
    }
    return h;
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

namespace {

bool EqualsIgnoreCaseAscii(const char* a, const char* b) noexcept {
    while (*a && *b) {
        if (std::tolower(static_cast<unsigned char>(*a)) != std::tolower(static_cast<unsigned char>(*b))) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool RangesOverlap(uint64_t aLo, uint64_t aHi, uint64_t bLo, uint64_t bHi) noexcept {
    return aLo < aHi && bLo < bHi && aLo < bHi && bLo < aHi;
}

}  // namespace

bool BarrierFusionEnabledFromEnv(const char* value, bool present) noexcept {
    if (!present || !value) return true;
    while (*value && std::isspace(static_cast<unsigned char>(*value))) ++value;
    if (*value == '\0') return true;
    size_t len = std::strlen(value);
    while (len > 0 && std::isspace(static_cast<unsigned char>(value[len - 1]))) --len;
    if (len == 0) return true;
    char buf[16]{};
    if (len >= sizeof(buf)) return true;
    std::memcpy(buf, value, len);
    buf[len] = '\0';
    return !(EqualsIgnoreCaseAscii(buf, "off") || std::strcmp(buf, "0") == 0 ||
             EqualsIgnoreCaseAscii(buf, "false"));
}

namespace {

bool CollectScratchObstacles(const ScratchSlotAlloc* allocs, size_t count,
                             std::vector<ScratchByteRange>& live,
                             std::vector<ScratchByteRange>& trash,
                             std::vector<uint64_t>& bases) noexcept {
    try {
        live.reserve(count * 3u);
        trash.reserve(count);
        bases.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const ScratchSlotAlloc& a = allocs[i];
            if (a.idxLo < a.idxHi) live.push_back(ScratchByteRange{a.idxLo, a.idxHi});
            if (a.vtxLo < a.vtxHi) live.push_back(ScratchByteRange{a.vtxLo, a.vtxHi});
            if (a.extraLo < a.extraHi) live.push_back(ScratchByteRange{a.extraLo, a.extraHi});
            if (a.trashLo < a.trashHi) trash.push_back(ScratchByteRange{a.trashLo, a.trashHi});
            bases.push_back(a.baseOffset);
        }
        return true;
    } catch (...) {
        return false;
    }
}

uint64_t AlignUp256Saturating(uint64_t x) noexcept {
    if (x > (std::numeric_limits<uint64_t>::max)() - 255ull) {
        return (std::numeric_limits<uint64_t>::max)() & ~255ull;
    }
    return (x + 255ull) & ~255ull;
}

}  // namespace

bool TryAllocScratchSlot(const ScratchSlotAlloc* existing, size_t existingCount, uint32_t maxSlots,
                         uint64_t slotStride, uint64_t totalScratchBytes, uint64_t scratchLayoutTotal,
                         uint64_t usedIdxBytes, uint64_t idxRegion, uint64_t usedVtxBytes,
                         bool indexOnly, bool compacted, uint64_t vertexBytes,
                         ScratchSlotAlloc& out) noexcept {
    out = ScratchSlotAlloc{};
    const uint32_t slot = static_cast<uint32_t>(existingCount);
    if (slot >= maxSlots || usedIdxBytes == 0u) return false;
    if (existingCount > 0u && !existing) return false;

    std::vector<ScratchByteRange> live;
    std::vector<ScratchByteRange> trash;
    std::vector<uint64_t> bases;
    if (!CollectScratchObstacles(existing, existingCount, live, trash, bases)) return false;

    uint64_t base = 0u;
    if (indexOnly) {
        // Hito 9/v0.10.16: empaquetado tight de slots FAST (index-only) con
        // tope L2 de 2 MiB y separacion real de extra/trash via intervalos.
        constexpr uint64_t kBarrierFusionFastL2Budget = 2ull << 20;
        uint64_t start = 0u;
        if (existingCount > 0u) {
            start = AlignUp256Saturating(existing[existingCount - 1u].idxHi);
        }
        const uint64_t maxB =
            kBarrierFusionFastL2Budget > usedIdxBytes ? kBarrierFusionFastL2Budget - usedIdxBytes : 0ull;
        if (!FindFreeScratchBase(live.data(), live.size(), trash.data(), trash.size(), bases.data(),
                                 bases.size(), start, maxB, totalScratchBytes, usedIdxBytes, idxRegion,
                                 usedVtxBytes, indexOnly, compacted, vertexBytes, base)) {
            return false;
        }
    } else {
        if (usedIdxBytes > slotStride) return false;
        if (slotStride != 0u &&
            static_cast<uint64_t>(slot) > (std::numeric_limits<uint64_t>::max)() / slotStride) {
            return false;
        }
        base = static_cast<uint64_t>(slot) * slotStride;
        if (base > (std::numeric_limits<uint64_t>::max)() - scratchLayoutTotal) return false;
        if (base + scratchLayoutTotal > totalScratchBytes) return false;
    }

    if (!MakeScratchAlloc(slot, base, totalScratchBytes, usedIdxBytes, idxRegion, usedVtxBytes,
                          indexOnly, compacted, vertexBytes, out)) {
        return false;
    }
    for (size_t i = 0; i < existingCount; ++i) {
        if (ScratchSlotConflictsWith(out, existing[i])) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Hotfix v0.10.9 (Bloque 2, paridad Rust v0.10.9 logic.rs): scratch por CL.
// ---------------------------------------------------------------------------
namespace {

inline uint64_t SatAddU64(uint64_t a, uint64_t b) noexcept {
    return (a > (std::numeric_limits<uint64_t>::max)() - b) ? (std::numeric_limits<uint64_t>::max)()
                                                             : a + b;
}

inline bool AlignUp256(uint64_t x, uint64_t& out) noexcept {
    if (x > (std::numeric_limits<uint64_t>::max)() - 255ull) return false;
    out = (x + 255ull) & ~255ull;
    return true;
}

}  // namespace

bool ScratchRangesOverlap(uint64_t aLo, uint64_t aHi, uint64_t bLo, uint64_t bHi) noexcept {
    return aLo < aHi && bLo < bHi && aLo < bHi && bLo < aHi;
}

bool ScratchSlotConflictsWith(const ScratchSlotAlloc& a, const ScratchSlotAlloc& b) noexcept {
    const uint64_t aLive[3][2] = {{a.idxLo, a.idxHi}, {a.vtxLo, a.vtxHi}, {a.extraLo, a.extraHi}};
    const uint64_t bLive[3][2] = {{b.idxLo, b.idxHi}, {b.vtxLo, b.vtxHi}, {b.extraLo, b.extraHi}};
    for (int i = 0; i < 3; ++i) {
        if (aLive[i][0] >= aLive[i][1]) continue;
        for (int j = 0; j < 3; ++j) {
            if (ScratchRangesOverlap(aLive[i][0], aLive[i][1], bLive[j][0], bLive[j][1])) return true;
        }
        if (ScratchRangesOverlap(aLive[i][0], aLive[i][1], b.trashLo, b.trashHi)) return true;
    }
    if (a.trashLo < a.trashHi) {
        for (int j = 0; j < 3; ++j) {
            if (ScratchRangesOverlap(a.trashLo, a.trashHi, bLive[j][0], bLive[j][1])) return true;
        }
    }
    return false;
}

bool ScratchRangesConflictOtherCl(uint64_t aCl, const ScratchByteRange* aRanges, size_t aCount,
                                  uint64_t bCl, const ScratchByteRange* bRanges,
                                  size_t bCount) noexcept {
    // Misma CL: el reuso de scratch queda ordenado por sus transiciones
    // K_SCRATCH_READ -> UAV -> K_SCRATCH_READ (incluido AS + no-AS).
    if (aCl == bCl) return false;
    if ((aCount > 0u && !aRanges) || (bCount > 0u && !bRanges)) return false;
    for (size_t i = 0; i < aCount; ++i) {
        for (size_t j = 0; j < bCount; ++j) {
            if (ScratchRangesOverlap(aRanges[i].lo, aRanges[i].hi, bRanges[j].lo, bRanges[j].hi)) {
                return true;
            }
        }
    }
    return false;
}

bool ScratchAllocsOverlap(const ScratchSlotAlloc& a, const ScratchSlotAlloc& b) noexcept {
    return ScratchSlotConflictsWith(a, b);
}

namespace {
inline uint64_t ScratchExtraBytes(bool compacted, bool indexOnly) noexcept {
    return (compacted || indexOnly) ? kScratchDrawArgsRegionBytes : 20ull;
}
}  // namespace

bool MakeScratchAlloc(uint32_t slot, uint64_t base, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                      uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly, bool compacted,
                      uint64_t vertexBytes, ScratchSlotAlloc& out) noexcept {
    out = ScratchSlotAlloc{};
    if (usedIdxBytes == 0u || (base & 255ull) != 0ull) return false;
    if (usedIdxBytes > kScratchCapBytes) return false;
    if (base > (std::numeric_limits<uint64_t>::max)() - kScratchItemMaxRel) return false;
    if (base + kScratchItemMaxRel > totalScratchBytes) return false;
    if (base > (std::numeric_limits<uint64_t>::max)() - usedIdxBytes) return false;
    if (indexOnly) {
        if (base + usedIdxBytes > kScratchCapBytes) return false;
    } else {
        if (usedIdxBytes > idxRegion) return false;
        if (idxRegion > (std::numeric_limits<uint64_t>::max)() - usedVtxBytes) return false;
        if (idxRegion + usedVtxBytes > kScratchCapBytes) return false;
        uint64_t end = 0;
        if (SatAddU64(base, idxRegion) > (std::numeric_limits<uint64_t>::max)() - usedVtxBytes) return false;
        end = base + idxRegion + usedVtxBytes;
        if (end > kScratchCapBytes) return false;
    }
    const uint64_t idxLo = base;
    const uint64_t idxHi = base + usedIdxBytes;

    uint64_t vtxLo = 0u;
    uint64_t vtxHi = 0u;
    if (!indexOnly && usedVtxBytes > 0u) {
        vtxLo = base + idxRegion;
        vtxHi = vtxLo + usedVtxBytes;
        if (vtxHi > kScratchCapBytes) return false;
    }
    const uint64_t extraLen = ScratchExtraBytes(compacted, indexOnly);
    if (extraLen > kScratchDrawArgsRegionBytes) return false;
    const uint64_t extraLo = base + kScratchDrawArgsOffset;
    const uint64_t extraHi = extraLo + extraLen;
    const uint64_t trashLen = ScratchTrashWriteLen(vertexBytes);
    if (trashLen > kScratchTrashRegionBytes) return false;
    const uint64_t trashLo = base + kScratchTrashOffset;
    const uint64_t trashHi = trashLo + trashLen;

    out.slot = slot;
    out.baseOffset = base;
    out.idxLo = idxLo;
    out.idxHi = idxHi;
    out.vtxLo = vtxLo;
    out.vtxHi = vtxHi;
    out.extraLo = extraLo;
    out.extraHi = extraHi;
    out.trashLo = trashLo;
    out.trashHi = trashHi;
    return true;
}

bool MakeScratchAlloc(uint32_t slot, uint64_t base, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                      uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly,
                      ScratchSlotAlloc& out) noexcept {
    return MakeScratchAlloc(slot, base, totalScratchBytes, usedIdxBytes, idxRegion, usedVtxBytes,
                            indexOnly, false, 16ull, out);
}

bool TryAllocScratchWindowed(const ScratchSlotAlloc* existing, size_t existingCount,
                             const ScratchSlotAlloc* foreign, size_t foreignCount, uint32_t slot,
                             uint64_t windowBase, uint64_t windowSize, uint64_t slotStride,
                             uint64_t totalScratchBytes, uint64_t usedIdxBytes, uint64_t idxRegion,
                             uint64_t usedVtxBytes, bool indexOnly, bool compacted, uint64_t vertexBytes,
                             ScratchSlotAlloc& out) noexcept {
    out = ScratchSlotAlloc{};
    if (usedIdxBytes == 0u || windowSize == 0u || (windowBase & 255ull) != 0ull) return false;
    if (existingCount > 0u && !existing) return false;
    if (foreignCount > 0u && !foreign) return false;

    uint64_t base = 0u;
    if (indexOnly) {
        if (usedIdxBytes > windowSize) return false;
        std::vector<ScratchByteRange> live;
        std::vector<ScratchByteRange> trash;
        std::vector<uint64_t> bases;
        if (!CollectScratchObstacles(existing, existingCount, live, trash, bases)) return false;
        uint64_t start = windowBase;
        if (existingCount > 0u) {
            const uint64_t aligned = AlignUp256Saturating(existing[existingCount - 1u].idxHi);
            if (aligned > start) start = aligned;
        }
        if (windowBase > (std::numeric_limits<uint64_t>::max)() - windowSize) return false;
        const uint64_t winEnd = windowBase + windowSize;
        if (winEnd < usedIdxBytes) return false;
        const uint64_t maxBase = winEnd - usedIdxBytes;
        if (!FindFreeScratchBase(live.data(), live.size(), trash.data(), trash.size(), bases.data(),
                                 bases.size(), start, maxBase, totalScratchBytes, usedIdxBytes, idxRegion,
                                 usedVtxBytes, indexOnly, compacted, vertexBytes, base)) {
            return false;
        }
    } else {
        const uint64_t len = static_cast<uint64_t>(existingCount);
        if (len != 0u && slotStride > (std::numeric_limits<uint64_t>::max)() / len) return false;
        const uint64_t rel = len * slotStride;
        if (rel >= windowSize || usedIdxBytes > windowSize - rel) return false;
        if (windowBase > (std::numeric_limits<uint64_t>::max)() - rel) return false;
        base = windowBase + rel;
    }
    if (!MakeScratchAlloc(slot, base, totalScratchBytes, usedIdxBytes, idxRegion, usedVtxBytes,
                          indexOnly, compacted, vertexBytes, out)) {
        return false;
    }
    for (size_t i = 0; i < existingCount; ++i) {
        if (ScratchSlotConflictsWith(out, existing[i])) return false;
    }
    for (size_t i = 0; i < foreignCount; ++i) {
        if (ScratchSlotConflictsWith(out, foreign[i])) return false;
    }
    return true;
}

bool TryAllocScratchAtBase(const ScratchSlotAlloc* existing, size_t existingCount,
                           const ScratchSlotAlloc* foreign, size_t foreignCount, uint32_t slot,
                           uint64_t baseOffset, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                           uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly, bool compacted,
                           uint64_t vertexBytes, ScratchSlotAlloc& out) noexcept {
    out = ScratchSlotAlloc{};
    if (existingCount > 0u && !existing) return false;
    if (foreignCount > 0u && !foreign) return false;
    if (!MakeScratchAlloc(slot, baseOffset, totalScratchBytes, usedIdxBytes, idxRegion, usedVtxBytes,
                          indexOnly, compacted, vertexBytes, out)) {
        return false;
    }
    for (size_t i = 0; i < existingCount; ++i) {
        if (ScratchSlotConflictsWith(out, existing[i])) return false;
    }
    for (size_t i = 0; i < foreignCount; ++i) {
        if (ScratchSlotConflictsWith(out, foreign[i])) return false;
    }
    return true;
}

bool TryAllocScratchAtBase(const ScratchSlotAlloc* existing, size_t existingCount,
                           const ScratchSlotAlloc* foreign, size_t foreignCount, uint32_t slot,
                           uint64_t baseOffset, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                           uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly,
                           ScratchSlotAlloc& out) noexcept {
    return TryAllocScratchAtBase(existing, existingCount, foreign, foreignCount, slot, baseOffset,
                                 totalScratchBytes, usedIdxBytes, idxRegion, usedVtxBytes, indexOnly,
                                 false, 16ull, out);
}

void ScratchItemRanges(uint64_t base, uint64_t usedIdx, uint64_t idxRegion, uint64_t usedVtx,
                       bool indexOnly, ScratchByteRange out[3]) noexcept {
    if (!out) return;
    out[0].lo = base;
    out[0].hi = SatAddU64(base, usedIdx);
    out[1].lo = 0u;
    out[1].hi = 0u;
    if (!indexOnly && usedVtx > 0u) {
        const uint64_t lo = SatAddU64(base, idxRegion);
        out[1].lo = lo;
        out[1].hi = SatAddU64(lo, usedVtx);
    }
    const uint64_t extraLo = SatAddU64(base, kScratchDrawArgsOffset);
    const uint64_t extraLen =
        usedIdx < kScratchDrawArgsRegionBytes ? usedIdx : kScratchDrawArgsRegionBytes;
    out[2].lo = extraLo;
    out[2].hi = SatAddU64(extraLo, extraLen);
}

bool ScratchOwnerActive(uint64_t ownerCl, uint64_t ownerGen, uint64_t cl, uint64_t gen) noexcept {
    return ownerCl == cl && ownerGen == gen;
}

bool ScratchOwnerShouldSeal(uint64_t ownerCl, uint64_t ownerGen, uint64_t fence, uint64_t cl,
                            uint64_t gen) noexcept {
    return ownerCl == cl && ownerGen == gen && fence == 0u;
}

bool ScratchOwnerShouldDrain(uint64_t fence, uint64_t completed) noexcept {
    return fence != 0u && fence <= completed;
}

bool ScratchOwnerShouldReleaseUnsubmitted(uint64_t ownerCl, uint64_t fence, uint64_t cl) noexcept {
    return ownerCl == cl && fence == 0u;
}

bool ScratchBatchFull(size_t pendingLen, uint32_t ringSlots) noexcept {
    const size_t cap = ringSlots == 0u ? 1u : static_cast<size_t>(ringSlots);
    return pendingLen >= cap;
}

IndirectVariantBinding IndirectFastBinding(bool eiIsFast, uint64_t zeroVa, uint64_t markerVa,
                                           uint64_t scratchItemVa, uint64_t meshVa) noexcept {
    IndirectVariantBinding b{};
    if (eiIsFast) {
        b.off[0] = 0u;
        b.off[1] = 0u;
        b.off[2] = 0u;
        b.off[3] = 1u;
        b.off[4] = 0u;
        b.off[5] = 0u;
        b.offVa = markerVa;
        b.gfxArgsVa = scratchItemVa + kScratchEmuVsParamsOffset;
    } else {
        b.offVa = zeroVa;
        b.gfxArgsVa = meshVa;
    }
    return b;
}

bool FindFreeScratchBase(const ScratchByteRange* obstaclesLive, size_t obstacleLiveCount,
                         const ScratchByteRange* obstaclesTrash, size_t obstacleTrashCount,
                         const uint64_t* forbiddenExactBases, size_t forbiddenCount, uint64_t start,
                         uint64_t maxBase, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                         uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly, bool compacted,
                         uint64_t vertexBytes, uint64_t& outBase) noexcept {
    if (usedIdxBytes == 0u || usedIdxBytes > kScratchCapBytes) return false;
    if (obstacleLiveCount > 0u && !obstaclesLive) return false;
    if (obstacleTrashCount > 0u && !obstaclesTrash) return false;
    if (forbiddenCount > 0u && !forbiddenExactBases) return false;
    if (!indexOnly && usedIdxBytes > idxRegion) return false;
    uint64_t dataRel = usedIdxBytes;
    if (!indexOnly) {
        if (idxRegion > (std::numeric_limits<uint64_t>::max)() - usedVtxBytes) return false;
        dataRel = idxRegion + usedVtxBytes;
    }
    if (dataRel > kScratchCapBytes) return false;
    const uint64_t arenaMax = kScratchCapBytes - dataRel;
    const uint64_t totalCap = totalScratchBytes > kScratchItemMaxRel
                                  ? totalScratchBytes - kScratchItemMaxRel
                                  : 0ull;
    uint64_t effMaxBase = maxBase < totalCap ? maxBase : totalCap;
    if (arenaMax < effMaxBase) effMaxBase = arenaMax;
    if (start > effMaxBase) return false;
    const uint64_t trashLen = ScratchTrashWriteLen(vertexBytes);
    if (trashLen > kScratchTrashRegionBytes) return false;

    struct Comp {
        uint64_t off;
        uint64_t len;
    };
    const Comp liveComps[3] = {{0ull, usedIdxBytes},
                               {idxRegion, indexOnly ? 0ull : usedVtxBytes},
                               {kScratchDrawArgsOffset, ScratchExtraBytes(compacted, indexOnly)}};
    const Comp trashComp{kScratchTrashOffset, trashLen};

    std::vector<ScratchByteRange> intervals;
    intervals.reserve((obstacleLiveCount + obstacleTrashCount) * 4u + forbiddenCount);
    auto pushForbidden = [&](const ScratchByteRange& obs, const Comp* comps, size_t n) {
        const uint64_t lo = obs.lo;
        const uint64_t hi = obs.hi;
        if (lo >= hi) return;
        for (size_t k = 0; k < n; ++k) {
            const Comp& c = comps[k];
            if (c.len == 0u) continue;
            if (c.off > (std::numeric_limits<uint64_t>::max)() - c.len) continue;
            const uint64_t compEnd = c.off + c.len;
            if (hi <= c.off) continue;
            const uint64_t loB = (lo >= compEnd) ? (lo - compEnd + 1ull) : 0ull;
            if (loB > effMaxBase) continue;
            const uint64_t upper = hi - c.off - 1ull;
            const uint64_t hiB = upper > effMaxBase ? effMaxBase : upper;
            if (loB > hiB) continue;
            const uint64_t hiExcl = hiB == (std::numeric_limits<uint64_t>::max)() ? hiB : hiB + 1ull;
            if (hiExcl > loB) intervals.push_back(ScratchByteRange{loB, hiExcl});
        }
    };
    for (size_t i = 0; i < obstacleLiveCount; ++i) {
        pushForbidden(obstaclesLive[i], liveComps, 3u);
        pushForbidden(obstaclesLive[i], &trashComp, 1u);
    }
    for (size_t i = 0; i < obstacleTrashCount; ++i) {
        pushForbidden(obstaclesTrash[i], liveComps, 3u);
    }
    for (size_t i = 0; i < forbiddenCount; ++i) {
        const uint64_t b = forbiddenExactBases[i];
        if (b <= effMaxBase) {
            const uint64_t end = b == (std::numeric_limits<uint64_t>::max)() ? b : b + 1ull;
            intervals.push_back(ScratchByteRange{b, end});
        }
    }
    std::sort(intervals.begin(), intervals.end(),
              [](const ScratchByteRange& a, const ScratchByteRange& b) noexcept { return a.lo < b.lo; });
    std::vector<ScratchByteRange> merged;
    merged.reserve(intervals.size());
    for (const ScratchByteRange& iv : intervals) {
        if (!merged.empty() && iv.lo <= merged.back().hi) {
            if (iv.hi > merged.back().hi) merged.back().hi = iv.hi;
            continue;
        }
        merged.push_back(iv);
    }
    uint64_t candidate = 0u;
    if (!AlignUp256(start, candidate)) return false;
    for (const ScratchByteRange& iv : merged) {
        if (candidate < iv.lo) break;
        if (candidate < iv.hi) {
            if (!AlignUp256(iv.hi, candidate)) return false;
            if (candidate > effMaxBase) return false;
        }
    }
    if (candidate <= effMaxBase) {
        outBase = candidate;
        return true;
    }
    return false;
}

bool FindFreeScratchBase(const ScratchByteRange* obstacles, size_t obstacleCount,
                         const uint64_t* forbiddenExactBases, size_t forbiddenCount, uint64_t start,
                         uint64_t maxBase, uint64_t totalScratchBytes, uint64_t usedIdxBytes,
                         uint64_t idxRegion, uint64_t usedVtxBytes, bool indexOnly,
                         uint64_t& outBase) noexcept {
    return FindFreeScratchBase(obstacles, obstacleCount, nullptr, 0u, forbiddenExactBases, forbiddenCount,
                               start, maxBase, totalScratchBytes, usedIdxBytes, idxRegion, usedVtxBytes,
                               indexOnly, false, 16ull, outBase);
}

bool TryAllocScratchFastSeq(const ScratchSlotAlloc* existing, size_t existingCount, uint32_t slot,
                            uint64_t windowBase, uint64_t windowSize, uint64_t totalScratchBytes,
                            uint64_t usedIdxBytes, uint64_t idxRegion, uint64_t usedVtxBytes,
                            bool indexOnly, bool compacted, uint64_t vertexBytes,
                            ScratchSlotAlloc& out) noexcept {
    out = ScratchSlotAlloc{};
    if (!indexOnly || usedIdxBytes == 0u || windowSize == 0u || (windowBase & 255ull) != 0u) return false;
    if (existingCount > 0u && !existing) return false;
    if (windowBase > (std::numeric_limits<uint64_t>::max)() - windowSize) return false;
    const uint64_t winEnd = windowBase + windowSize;
    const uint64_t trashLen = ScratchTrashWriteLen(vertexBytes);
    const ScratchSlotAlloc* prev = nullptr;
    for (size_t i = existingCount; i > 0; --i) {
        const ScratchSlotAlloc& a = existing[i - 1];
        if (a.baseOffset >= windowBase && a.baseOffset < winEnd) {
            prev = &a;
            break;
        }
    }
    uint64_t candidate = windowBase;
    if (prev) {
        if (prev->baseOffset > (std::numeric_limits<uint64_t>::max)() - kScratchDrawArgsRegionBytes)
            return false;
        const uint64_t sepBase = prev->baseOffset + kScratchDrawArgsRegionBytes;
        if (sepBase > (std::numeric_limits<uint64_t>::max)() - trashLen) return false;
        const uint64_t sep = sepBase + trashLen;
        uint64_t raw = prev->idxHi;
        if (sep > raw) raw = sep;
        if (windowBase > raw) raw = windowBase;
        if (!AlignUp256(raw, candidate)) return false;
    }
    if (candidate > (std::numeric_limits<uint64_t>::max)() - usedIdxBytes) return false;
    const uint64_t dataEnd = candidate + usedIdxBytes;
    if (dataEnd > winEnd || dataEnd > kScratchCapBytes) return false;
    if (!MakeScratchAlloc(slot, candidate, totalScratchBytes, usedIdxBytes, idxRegion, usedVtxBytes,
                          indexOnly, compacted, vertexBytes, out)) {
        return false;
    }
    if (prev && ScratchSlotConflictsWith(out, *prev)) return false;
    return true;
}

bool TryAllocScratchFallbackSeq(const ScratchSlotAlloc* existing, size_t existingCount, uint32_t slot,
                                uint64_t startBase, uint64_t maxBase, uint64_t totalScratchBytes,
                                uint64_t usedIdxBytes, uint64_t idxRegion, uint64_t usedVtxBytes,
                                bool indexOnly, bool compacted, uint64_t vertexBytes,
                                ScratchSlotAlloc& out) noexcept {
    out = ScratchSlotAlloc{};
    if (usedIdxBytes == 0u) return false;
    if (existingCount > 0u && !existing) return false;
    const uint64_t drawArgsOff = kScratchDrawArgsOffset;
    uint64_t need = startBase;
    for (size_t i = 0; i < existingCount; ++i) {
        const ScratchSlotAlloc& a = existing[i];
        if (a.idxHi > need) need = a.idxHi;
        if (a.vtxHi > need) need = a.vtxHi;
        const uint64_t ex = a.extraHi > drawArgsOff ? a.extraHi - drawArgsOff : 0ull;
        if (ex > need) need = ex;
        const uint64_t tr = a.trashHi > drawArgsOff ? a.trashHi - drawArgsOff : 0ull;
        if (tr > need) need = tr;
    }
    uint64_t candidate = 0u;
    if (!AlignUp256(need, candidate)) return false;
    if (candidate > maxBase) return false;
    return MakeScratchAlloc(slot, candidate, totalScratchBytes, usedIdxBytes, idxRegion, usedVtxBytes,
                            indexOnly, compacted, vertexBytes, out);
}

uint32_t ScratchSlotRunLen(uint64_t usedIdxBytes) noexcept {
    const uint64_t eff = usedIdxBytes > 256ull ? usedIdxBytes : 256ull;
    if (kScratchFastSlotStride == 0u) return 1u;
    const uint64_t blocks = (eff + kScratchFastSlotStride - 1ull) / kScratchFastSlotStride;
    const uint64_t n = blocks == 0u ? 1ull : blocks;
    return n > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(n);
}

bool ScratchFastBitmapFindRun(const uint64_t* words, size_t wordsLen, uint32_t slotCount,
                              uint32_t startHint, uint32_t need, uint32_t& outStart) noexcept {
    if (!words || need == 0u || slotCount == 0u || need > slotCount) return false;
    const size_t limit = std::min<size_t>(slotCount, wordsLen * 64u);
    const size_t start = startHint;
    if (start >= limit) return false;
    if (need == 1u) {
        size_t bit = start;
        while (bit < limit) {
            const size_t wi = bit / 64u;
            const unsigned off = static_cast<unsigned>(bit % 64u);
            uint64_t freeBits = (~words[wi]) >> off;
            const size_t remaining = limit - bit;
            if (remaining < 64u) freeBits &= ((1ull << remaining) - 1ull);
            if (freeBits != 0ull) {
                const unsigned tz = static_cast<unsigned>(std::countr_zero(freeBits));
                outStart = static_cast<uint32_t>(bit + tz);
                return true;
            }
            bit = (wi + 1u) * 64u;
        }
        return false;
    }
    size_t runStart = 0;
    uint32_t runLen = 0;
    for (size_t bit = start; bit < limit; ++bit) {
        const bool used = ((words[bit / 64u] >> (bit % 64u)) & 1ull) != 0ull;
        if (!used) {
            if (runLen == 0u) runStart = bit;
            ++runLen;
            if (runLen >= need) {
                outStart = static_cast<uint32_t>(runStart);
                return true;
            }
        } else {
            runLen = 0u;
        }
    }
    return false;
}

void ScratchFastBitmapMark(uint64_t* words, size_t wordsLen, uint32_t start, uint32_t len) noexcept {
    if (!words) return;
    const uint64_t end = static_cast<uint64_t>(start) + len;
    for (uint64_t bit = start; bit < end; ++bit) {
        const size_t wi = static_cast<size_t>(bit / 64u);
        if (wi < wordsLen) words[wi] |= (1ull << (bit % 64u));
    }
}

void ScratchFastBitmapClear(uint64_t* words, size_t wordsLen, uint32_t start, uint32_t len) noexcept {
    if (!words) return;
    const uint64_t end = static_cast<uint64_t>(start) + len;
    for (uint64_t bit = start; bit < end; ++bit) {
        const size_t wi = static_cast<size_t>(bit / 64u);
        if (wi < wordsLen) words[wi] &= ~(1ull << (bit % 64u));
    }
}

bool ScratchFastBitmapIsSet(const uint64_t* words, size_t wordsLen, uint32_t slot) noexcept {
    if (!words) return false;
    const size_t wi = slot / 64u;
    if (wi >= wordsLen) return false;
    return ((words[wi] >> (slot % 64u)) & 1ull) != 0ull;
}

void ScratchFastBitmapFreeStats(const uint64_t* words, size_t wordsLen, uint32_t slotCount,
                                uint32_t& outFreeSlots, uint32_t& outMaxRun) noexcept {
    outFreeSlots = 0u;
    outMaxRun = 0u;
    if (!words) return;
    const size_t limit = std::min<size_t>(slotCount, wordsLen * 64u);
    uint32_t run = 0u;
    for (size_t bit = 0; bit < limit; ++bit) {
        const bool used = ((words[bit / 64u] >> (bit % 64u)) & 1ull) != 0ull;
        if (used) {
            run = 0u;
        } else {
            ++outFreeSlots;
            ++run;
            if (run > outMaxRun) outMaxRun = run;
        }
    }
}

bool ScratchFastBitmapRangeIsFree(const uint64_t* words, size_t wordsLen, uint32_t slotCount,
                                  uint32_t start, uint32_t len) noexcept {
    const uint64_t end = static_cast<uint64_t>(start) + len;
    if (end > slotCount || end > wordsLen * 64u) return false;
    for (uint64_t bit = start; bit < end; ++bit) {
        if (ScratchFastBitmapIsSet(words, wordsLen, static_cast<uint32_t>(bit))) return false;
    }
    return true;
}

int ScratchFastReuseRunIndex(const ScratchSlotRun* runs, size_t runCount, size_t cursor, uint32_t need,
                             uint32_t slotCount, const uint64_t* words, size_t wordsLen) noexcept {
    if (!runs || need == 0u) return -1;
    for (size_t idx = cursor; idx < runCount; ++idx) {
        const ScratchSlotRun& r = runs[idx];
        if (r.len < need) continue;
        const uint64_t endNeed = static_cast<uint64_t>(r.start) + need;
        const uint64_t endLen = static_cast<uint64_t>(r.start) + r.len;
        if (endNeed > slotCount || endLen > slotCount) continue;
        if (!ScratchFastBitmapIsSet(words, wordsLen, r.start)) continue;
        return static_cast<int>(idx);
    }
    return -1;
}

bool ScratchFastGrowRunLen(const uint64_t* words, size_t wordsLen, uint32_t slotCount, uint32_t start,
                           uint32_t len, uint32_t need, uint32_t& outLen) noexcept {
    if (need <= len || len == 0u) return false;
    const uint64_t oldEnd = static_cast<uint64_t>(start) + len;
    const uint64_t newEnd = static_cast<uint64_t>(start) + need;
    if (newEnd > slotCount) return false;
    if (!ScratchFastBitmapIsSet(words, wordsLen, start)) return false;
    if (!ScratchFastBitmapRangeIsFree(words, wordsLen, slotCount, static_cast<uint32_t>(oldEnd),
                                      need - len)) {
        return false;
    }
    outLen = need;
    return true;
}

uint32_t DefaultScratchPoolMb(bool hasDedicatedVram, uint64_t dedicatedVramBytes) noexcept {
    return (hasDedicatedVram && dedicatedVramBytes > kScratchVramHighThresholdBytes)
               ? kScratchPoolMbDefaultHighVram
               : kScratchPoolMbDefaultLowVram;
}

uint32_t ScratchPoolMbFromEnv(const char* value, bool present, bool hasDedicatedVram,
                              uint64_t dedicatedVramBytes) noexcept {
    const uint32_t def = DefaultScratchPoolMb(hasDedicatedVram, dedicatedVramBytes);
    if (!present || !value) return def;
    while (*value && std::isspace(static_cast<unsigned char>(*value))) ++value;
    if (*value == '\0') return def;
    size_t len = std::strlen(value);
    while (len > 0 && std::isspace(static_cast<unsigned char>(value[len - 1]))) --len;
    if (len == 0 || len >= 32) return def;
    char buf[32]{};
    std::memcpy(buf, value, len);
    if (std::strcmp(buf, "0") == 0 || EqualsIgnoreCaseAscii(buf, "off") ||
        EqualsIgnoreCaseAscii(buf, "false") || EqualsIgnoreCaseAscii(buf, "auto")) {
        return def;
    }
    uint64_t n = 0;
    for (size_t i = 0; i < len; ++i) {
        if (buf[i] < '0' || buf[i] > '9') return def;
        n = n * 10ull + static_cast<uint64_t>(buf[i] - '0');
        if (n > 1000000ull) return def;
    }
    if (n < kScratchPoolMbMin) n = kScratchPoolMbMin;
    if (n > kScratchPoolMbMax) n = kScratchPoolMbMax;
    return static_cast<uint32_t>(n);
}

namespace {
std::atomic<int> g_scratchPoolMbOverride{-1};
}

void SetScratchPoolMbOverrideForTest(int valueMb) noexcept {
    if (valueMb < 0) {
        g_scratchPoolMbOverride.store(-1, std::memory_order_release);
        return;
    }
    uint32_t m = static_cast<uint32_t>(valueMb);
    if (m < kScratchPoolMbMin) m = kScratchPoolMbMin;
    if (m > kScratchPoolMbMax) m = kScratchPoolMbMax;
    g_scratchPoolMbOverride.store(static_cast<int>(m), std::memory_order_release);
}

uint32_t EffectiveScratchPoolMb(bool hasDedicatedVram, uint64_t dedicatedVramBytes) noexcept {
    const int ov = g_scratchPoolMbOverride.load(std::memory_order_acquire);
    if (ov > 0) return static_cast<uint32_t>(ov);
    const char* raw = std::getenv("MESH_HYBRID_SCRATCH_MB");
    return ScratchPoolMbFromEnv(raw, raw != nullptr, hasDedicatedVram, dedicatedVramBytes);
}

uint64_t ScratchPoolTotalBytes(uint32_t poolMb) noexcept { return static_cast<uint64_t>(poolMb) << 20; }

std::vector<uint32_t> ScratchPoolCandidatesMb(uint32_t requestedMb) {
    uint32_t req = requestedMb;
    if (req < kScratchPoolMbMin) req = kScratchPoolMbMin;
    if (req > kScratchPoolMbMax) req = kScratchPoolMbMax;
    std::vector<uint32_t> out;
    out.push_back(req);
    for (uint32_t mb : {128u, 96u, 72u}) {
        if (mb < req && mb >= kScratchPoolMbMin) out.push_back(mb);
    }
    return out;
}

uint64_t ScratchPoolBaseMax(uint64_t totalScratchBytes) noexcept {
    return totalScratchBytes > kScratchItemMaxRel ? totalScratchBytes - kScratchItemMaxRel : 0ull;
}

uint32_t ScratchPoolFastSlotCount(uint64_t totalScratchBytes) noexcept {
    if (totalScratchBytes < kScratchItemMaxRel || kScratchFastSlotStride == 0u) return 0u;
    const uint64_t baseMax = ScratchPoolBaseMax(totalScratchBytes);
    const uint64_t byBaseMax = baseMax / kScratchFastSlotStride + 1ull;
    const uint64_t byArena = kScratchCapBytes / kScratchFastSlotStride;
    uint64_t n = byBaseMax < byArena ? byBaseMax : byArena;
    if (n > kScratchFastMaxSlots) n = kScratchFastMaxSlots;
    return static_cast<uint32_t>(n);
}

uint32_t MaxInflightFromEnv(const char* value, bool present) noexcept {
    if (!present || !value) return kDefaultMaxInflightSubmissions;
    while (*value && std::isspace(static_cast<unsigned char>(*value))) ++value;
    if (*value == '\0') return kDefaultMaxInflightSubmissions;
    size_t len = std::strlen(value);
    while (len > 0 && std::isspace(static_cast<unsigned char>(value[len - 1]))) --len;
    if (len == 0 || len >= 24) return kDefaultMaxInflightSubmissions;
    char buf[24]{};
    std::memcpy(buf, value, len);
    if (std::strcmp(buf, "0") == 0 || EqualsIgnoreCaseAscii(buf, "off") ||
        EqualsIgnoreCaseAscii(buf, "false")) {
        return 0u;
    }
    for (size_t i = 0; i < len; ++i) {
        if (buf[i] < '0' || buf[i] > '9') return kDefaultMaxInflightSubmissions;
    }
    const uint64_t n = std::strtoull(buf, nullptr, 10);
    if (n >= 1ull && n <= kMaxMaxInflightSubmissions) return static_cast<uint32_t>(n);
    return kDefaultMaxInflightSubmissions;
}

namespace {
std::atomic<int> g_maxInflightOverride{-1};
}

void SetMaxInflightOverrideForTest(int value) noexcept {
    if (value < 0) {
        g_maxInflightOverride.store(-1, std::memory_order_release);
        return;
    }
    uint32_t v = static_cast<uint32_t>(value);
    if (v > kMaxMaxInflightSubmissions) v = kMaxMaxInflightSubmissions;
    g_maxInflightOverride.store(static_cast<int>(v), std::memory_order_release);
}

uint32_t MaxInflightSubmissions() noexcept {
    const int ov = g_maxInflightOverride.load(std::memory_order_acquire);
    if (ov >= 0) return static_cast<uint32_t>(ov);
    static const uint32_t env = []() noexcept -> uint32_t {
        const char* raw = std::getenv("MESH_HYBRID_MAX_INFLIGHT");
        return MaxInflightFromEnv(raw, raw != nullptr);
    }();
    return env;
}

std::optional<uint64_t> InflightWaitTarget(uint64_t fenceNext, uint64_t completed,
                                           uint32_t maxInflight) noexcept {
    if (maxInflight == 0u || fenceNext == 0ull || completed >= fenceNext) return std::nullopt;
    const uint64_t cap = static_cast<uint64_t>(maxInflight);
    const uint64_t inflight = fenceNext > completed ? fenceNext - completed : 0ull;
    if (inflight < cap) return std::nullopt;
    const uint64_t base = fenceNext > cap ? fenceNext - cap : 0ull;
    return base == ~0ull ? ~0ull : base + 1ull;
}

bool MinInflightUploadFence(const uint64_t* slotPending, size_t count, uint64_t completed,
                            uint64_t& outFence) noexcept {
    if (!slotPending) return false;
    bool found = false;
    uint64_t best = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint64_t p = slotPending[i];
        if (p == 0ull || p == kUploadSlotReserved || p <= completed) continue;
        if (!found || p < best) {
            best = p;
            found = true;
        }
    }
    if (found) outFence = best;
    return found;
}

bool UploadRingHasReserved(const uint64_t* slotPending, size_t count) noexcept {
    if (!slotPending) return false;
    for (size_t i = 0; i < count; ++i) {
        if (slotPending[i] == kUploadSlotReserved) return true;
    }
    return false;
}

std::vector<size_t> PlanCsEmissionOrder(const std::vector<std::pair<uint64_t, uintptr_t>>& keys,
                                        bool hasGameUav) {
    std::vector<size_t> order(keys.size());
    for (size_t i = 0; i < keys.size(); ++i) order[i] = i;
    if (hasGameUav || keys.size() <= 1u) return order;
    const auto first = keys[0];
    bool allSame = true;
    for (size_t i = 1; i < keys.size(); ++i) {
        if (keys[i] != first) {
            allSame = false;
            break;
        }
    }
    if (allSame) return order;
    std::stable_sort(order.begin(), order.end(),
                     [&keys](size_t a, size_t b) { return keys[a] < keys[b]; });
    return order;
}

uint32_t PackFastUdivMagic(uint32_t d) noexcept {
    if (d == 0u || d > 65535u) return 0u;
    const uint32_t sh = static_cast<uint32_t>(std::bit_width(d)) - 1u;
    const uint32_t s = 16u + sh;
    const uint64_t pow2 = 1ull << s;
    const uint64_t m = (pow2 + static_cast<uint64_t>(d) - 1ull) / static_cast<uint64_t>(d);
    return (s << 20) | static_cast<uint32_t>(m);
}

Tier0Mode Tier0ModeFromEnv(const char* value) noexcept {
    if (!value) return Tier0Mode::kAuto;
    while (*value && std::isspace(static_cast<unsigned char>(*value))) ++value;
    if (*value == '\0') return Tier0Mode::kAuto;
    size_t len = std::strlen(value);
    while (len > 0 && std::isspace(static_cast<unsigned char>(value[len - 1]))) --len;
    if (len == 0 || len >= 16) return Tier0Mode::kAuto;
    char buf[16]{};
    std::memcpy(buf, value, len);
    buf[len] = '\0';
    if (EqualsIgnoreCaseAscii(buf, "auto")) return Tier0Mode::kAuto;
    if (EqualsIgnoreCaseAscii(buf, "off") || std::strcmp(buf, "0") == 0 ||
        EqualsIgnoreCaseAscii(buf, "false"))
        return Tier0Mode::kOff;
    if (EqualsIgnoreCaseAscii(buf, "force") || EqualsIgnoreCaseAscii(buf, "on") ||
        std::strcmp(buf, "1") == 0)
        return Tier0Mode::kForce;
    return Tier0Mode::kAuto;
}

bool PackedAttrEnabledFromEnv(const char* value) noexcept {
    if (!value) return true;
    while (*value && std::isspace(static_cast<unsigned char>(*value))) ++value;
    if (*value == '\0') return true;
    size_t len = std::strlen(value);
    while (len > 0 && std::isspace(static_cast<unsigned char>(value[len - 1]))) --len;
    if (len == 0 || len >= 16) return true;
    char buf[16]{};
    std::memcpy(buf, value, len);
    buf[len] = '\0';
    return !(EqualsIgnoreCaseAscii(buf, "off") || std::strcmp(buf, "0") == 0 ||
             EqualsIgnoreCaseAscii(buf, "false"));
}

bool ParseSyntheticStandin(const char* value) noexcept {
    if (!value) return false;
    while (*value && std::isspace(static_cast<unsigned char>(*value))) ++value;
    if (*value == '\0') return false;
    size_t len = std::strlen(value);
    while (len > 0 && std::isspace(static_cast<unsigned char>(value[len - 1]))) --len;
    if (len == 0 || len >= 16) return false;
    char buf[16]{};
    std::memcpy(buf, value, len);
    buf[len] = '\0';
    if (std::strcmp(buf, "1") == 0) return true;
    return EqualsIgnoreCaseAscii(buf, "true") || EqualsIgnoreCaseAscii(buf, "yes") ||
           EqualsIgnoreCaseAscii(buf, "on");
}

bool ShouldHookCommandListType(uint32_t) noexcept {
    // Todo D3D12_COMMAND_LIST_TYPE (DIRECT/COMPUTE/BUNDLE/COPY/VIDEO_*/futuros)
    // se ofrece a HookCommandList, que decide capacidades graficas por QI.
    return true;
}

namespace {

inline bool GuidEquals(const GuidValue& a, const GuidValue& b) noexcept {
    return a.data1 == b.data1 && a.data2 == b.data2 && a.data3 == b.data3 &&
           std::memcmp(a.data4, b.data4, sizeof(a.data4)) == 0;
}

constexpr GuidValue kIidIUnknown{0x00000000u, 0x0000u, 0x0000u, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GuidValue kIidId3d12Object{0xc4fec28fu, 0x7966u, 0x4e95u,
                                     {0x9f, 0x94, 0xf4, 0x31, 0xcb, 0x56, 0xc3, 0xb8}};
constexpr GuidValue kIidId3d12DeviceChild{0x905db94bu, 0xa00cu, 0x4140u,
                                          {0x9d, 0xf5, 0x2b, 0x64, 0xca, 0x9e, 0xa3, 0x57}};
constexpr GuidValue kIidId3d12CommandList{0x7116d91cu, 0xe7e4u, 0x47ceu,
                                          {0xb8, 0xc6, 0xec, 0x81, 0x68, 0xf4, 0x37, 0xe5}};

constexpr GuidValue kIidId3d12Device{0x189819f1u, 0x1db6u, 0x4b57u,
                                     {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}};
constexpr GuidValue kIidId3d12Device1{0x77acce80u, 0x638eu, 0x4e65u,
                                      {0x88, 0x95, 0xc1, 0xf2, 0x33, 0x86, 0x86, 0x3e}};
constexpr GuidValue kIidId3d12Device2{0x30baa41eu, 0xb15bu, 0x475cu,
                                      {0xa0, 0xbb, 0x1a, 0xf5, 0xc5, 0xb6, 0x43, 0x28}};
constexpr GuidValue kIidId3d12Device3{0x81dadc15u, 0x2badu, 0x4392u,
                                      {0x93, 0xc5, 0x10, 0x13, 0x45, 0xc4, 0xaa, 0x98}};
constexpr GuidValue kIidId3d12Device4{0xe865df17u, 0xa9eeu, 0x46f9u,
                                      {0xa4, 0x63, 0x30, 0x98, 0x31, 0x5a, 0xa2, 0xe5}};
constexpr GuidValue kIidId3d12Device5{0x8b4f173bu, 0x2feau, 0x4b80u,
                                      {0x8f, 0x58, 0x43, 0x07, 0x19, 0x1a, 0xb9, 0x5d}};
constexpr GuidValue kIidId3d12Device6{0xc70b221bu, 0x40e4u, 0x4a17u,
                                      {0x89, 0xaf, 0x02, 0x5a, 0x07, 0x27, 0xa6, 0xdc}};
constexpr GuidValue kIidId3d12Device7{0x5c014b53u, 0x68a1u, 0x4b9bu,
                                      {0x8b, 0xd1, 0xdd, 0x60, 0x46, 0xb9, 0x35, 0x8b}};
constexpr GuidValue kIidId3d12Device8{0x9218e6bbu, 0xf944u, 0x4f7eu,
                                      {0xa7, 0x5c, 0xb1, 0xb2, 0xc7, 0xb7, 0x01, 0xf3}};
constexpr GuidValue kIidId3d12Device9{0x4c80e962u, 0xf032u, 0x4f60u,
                                      {0xbc, 0x9e, 0xeb, 0xc2, 0xcf, 0xa1, 0xd8, 0x3c}};
constexpr GuidValue kIidId3d12Device10{0x517f8718u, 0xaa66u, 0x49f9u,
                                       {0xb0, 0x2b, 0xa7, 0xab, 0x89, 0xc0, 0x60, 0x31}};
constexpr GuidValue kIidId3d12Device11{0x5405c344u, 0xd457u, 0x444eu,
                                       {0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39}};
constexpr GuidValue kIidId3d12Device12{0x5af5c532u, 0x4c91u, 0x4cd0u,
                                       {0xb5, 0x41, 0x15, 0xa4, 0x05, 0x39, 0x5f, 0xc5}};
constexpr GuidValue kIidId3d12Device13{0x14eecffcu, 0x4df8u, 0x40f7u,
                                       {0xa1, 0x18, 0x5c, 0x81, 0x6f, 0x45, 0x69, 0x5e}};
constexpr GuidValue kIidId3d12Device14{0x5f6e592du, 0xd895u, 0x44c2u,
                                       {0x8e, 0x4a, 0x88, 0xad, 0x49, 0x26, 0xd3, 0x23}};
constexpr GuidValue kIidId3d12Device15{0x76cff76fu, 0x1e9bu, 0x4450u,
                                       {0x8c, 0xdc, 0x34, 0xf1, 0xaf, 0x78, 0x8e, 0x5b}};
constexpr GuidValue kIidId3d12Device16{0xb34a50ddu, 0xe102u, 0x428fu,
                                       {0x82, 0xa0, 0x82, 0x29, 0x4a, 0x27, 0xbb, 0xe6}};
constexpr GuidValue kIidId3d12Device17{0x42f64b44u, 0x6264u, 0x4a04u,
                                       {0xb6, 0x44, 0x34, 0xff, 0x8d, 0x28, 0x0c, 0x1a}};

}  // namespace

bool RiidIsDeviceQi(const GuidValue& iid) noexcept {
    return GuidEquals(iid, kIidId3d12Device) || GuidEquals(iid, kIidId3d12Device1) ||
           GuidEquals(iid, kIidId3d12Device2) || GuidEquals(iid, kIidId3d12Device3) ||
           GuidEquals(iid, kIidId3d12Device4) || GuidEquals(iid, kIidId3d12Device5) ||
           GuidEquals(iid, kIidId3d12Device6) || GuidEquals(iid, kIidId3d12Device7) ||
           GuidEquals(iid, kIidId3d12Device8) || GuidEquals(iid, kIidId3d12Device9) ||
           GuidEquals(iid, kIidId3d12Device10) || GuidEquals(iid, kIidId3d12Device11) ||
           GuidEquals(iid, kIidId3d12Device12) || GuidEquals(iid, kIidId3d12Device13) ||
           GuidEquals(iid, kIidId3d12Device14) || GuidEquals(iid, kIidId3d12Device15) ||
           GuidEquals(iid, kIidId3d12Device16) || GuidEquals(iid, kIidId3d12Device17);
}

bool RiidIsHookableClQi(const GuidValue& iid) noexcept {
    return !(GuidEquals(iid, kIidIUnknown) || GuidEquals(iid, kIidId3d12Object) ||
             GuidEquals(iid, kIidId3d12DeviceChild) || GuidEquals(iid, kIidId3d12CommandList));
}

void* SanitizeInitialPsoForDriver(void* pso, bool isEmuPso) noexcept {
    return (pso != nullptr && !isEmuPso) ? pso : nullptr;
}

bool ShouldForwardExecuteBundle(void* bundle, bool isEmuPso) noexcept {
    return bundle != nullptr && !isEmuPso;
}

bool ShouldForwardSetPipelineState(bool isEmuPso) noexcept {
    return !isEmuPso;
}

namespace {

StandinPolicyResult MakePolicyResult(StandinPolicyChoice choice, StandInCandidate kind = StandInCandidate::kFastGfx,
                                     uintptr_t addr = 0) noexcept {
    StandinPolicyResult r;
    r.choice = choice;
    r.kind = kind;
    r.addr = addr;
    return r;
}

}  // namespace

StandinPolicyResult ChooseStandinPolicy(const StandinCandidateEntry* candidates, size_t count,
                                        StandinCollisionFn collides, void* ctx) noexcept {
    constexpr StandInCandidate kPref[6] = {
        StandInCandidate::kFastGfx,     StandInCandidate::kFastCs, StandInCandidate::kFallbackGfx,
        StandInCandidate::kFallbackCs,  StandInCandidate::kAsCs,   StandInCandidate::kTier0Gfx,
    };
    for (StandInCandidate kind : kPref) {
        const StandinCandidateEntry* hit = nullptr;
        for (size_t i = 0; i < count && candidates; ++i) {
            if (candidates[i].kind == kind) {
                hit = &candidates[i];
                break;
            }
        }
        if (!hit) continue;
        const uintptr_t addr = hit->addr;
        if (addr == 0) continue;
        const bool collision = collides ? collides(addr, ctx) : false;
        if (!collision) return MakePolicyResult(StandinPolicyChoice::kReal, kind, addr);
    }
    return MakePolicyResult(StandinPolicyChoice::kDummy);
}

StandinPolicyResult ChooseStandinPolicyExt(const StandinCandidateEntry* candidates, size_t count,
                                           StandinCollisionFn collides, void* ctx, bool riidSupported,
                                           bool dummyAvailable) noexcept {
    if (!riidSupported) return MakePolicyResult(StandinPolicyChoice::kFallbackStream);
    StandinPolicyResult base = ChooseStandinPolicy(candidates, count, collides, ctx);
    if (base.choice == StandinPolicyChoice::kReal) return base;
    if (dummyAvailable) return MakePolicyResult(StandinPolicyChoice::kDummy);
    return MakePolicyResult(StandinPolicyChoice::kFallbackStream);
}

uint32_t BuildPsoFailureFlags(uint32_t entryFlags, bool markCreateFailed) noexcept {
    if (!markCreateFailed) return entryFlags;
    return entryFlags | static_cast<uint32_t>(registry::MregFlags::PSO_CREATE_FAILED);
}

bool ShouldAttemptAutoFast(bool hasPs, bool fastAvailable, bool fastNanSanitized) noexcept {
    return hasPs && fastAvailable && fastNanSanitized;
}

VariantValidationPlan PlanVariantValidation(bool hasPs, bool resolveFound, bool autoFastEligible,
                                            bool fastAvailable, bool fastNanSanitized) noexcept {
    VariantValidationPlan out;
    // PS nulo/vacio (depth-only): FAST no se valida; FALLBACK queda como unica
    // variante valida (fastValid=false, autoFast=false).
    if (!hasPs) return out;
    if (resolveFound) {
        out.validateFast = true;
        return out;
    }
    if (autoFastEligible && ShouldAttemptAutoFast(hasPs, fastAvailable, fastNanSanitized)) {
        out.validateAutoFast = true;
    }
    return out;
}

StandinSelectionMode ChooseStandinSelectionMode(bool hasEmuVariant) noexcept {
    return hasEmuVariant ? StandinSelectionMode::kEmuCandidatesFirst : StandinSelectionMode::kStreamFallbackFirst;
}

}  // namespace mh::emu
